/*
 * Android compatibility interposers for soloist (a glibc binary), loaded via
 * the glibc loader's --preload.
 *
 *  - seccomp: Android's app filter answers syscalls bionic never makes with
 *    SIGSYS; turn that into the ENOSYS glibc's fallbacks expect.
 *  - DNS: Android has no /etc/resolv.conf, so glibc cannot resolve names.
 *    getaddrinfo()/gethostbyname() are forwarded to the host app over an
 *    abstract unix socket ($SOLOIST_RESOLVER_SOCK): send "hostname\n", read
 *    one textual IP address per line until EOF. The app answers with Android's
 *    own resolver, so Private DNS / VPN / network switches keep working.
 *  - Paths: $SOLOIST_PATH_MAP="from=to:from=to" rewrites path prefixes, used
 *    to point the CA bundle lookup and /tmp into the app's private storage.
 *  - Crashpad: the handler is spawned by re-executing /proc/self/exe, which is
 *    the glibc loader here; refuse that spawn quietly.
 *  - getifaddrs()/accept(): variants that work under the app's SELinux domain
 *    and seccomp filter.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <ucontext.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

/* The real implementation of an interposed function. dlsym() is idempotent, so
 * racing first calls are harmless. */
#define NEXT(name) ({ static __typeof__(&name) f; if (!f) f = dlsym(RTLD_NEXT, #name); f; })

/* ----------------------------------------------------------------- seccomp */

/*
 * Android apps run under a seccomp filter that traps (SIGSYS) on syscalls bionic
 * itself never makes. glibc probes newer syscalls and falls back when the kernel
 * says ENOSYS, so turn the trap into exactly that answer instead of dying.
 * Everything here must be async-signal-safe: raw syscalls and write() only.
 */
static void put_dec(char **p, long v) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *(*p)++ = t[--n];
}
static void on_sigsys(int sig, siginfo_t *si, void *ctx) {
    (void)sig;
    ucontext_t *uc = ctx;
    static volatile char reported[512];
    int saved = errno;
    int nr = si->si_syscall;
    if (nr == SYS_accept) {
        /* accept(2) is filtered although accept4(2) is not */
        long r = syscall(SYS_accept4, uc->uc_mcontext.regs[0], uc->uc_mcontext.regs[1], uc->uc_mcontext.regs[2], 0);
        uc->uc_mcontext.regs[0] = (unsigned long long)(r < 0 ? -errno : r);
    } else {
        if (nr >= 0 && nr < 512 && !reported[nr]) {
            reported[nr] = 1; /* say so once per syscall number */
            char b[96], *p = b;
            const char *m = "[compat] seccomp blocked syscall ";
            while (*m) *p++ = *m++;
            put_dec(&p, nr);
            m = ", returning ENOSYS\n";
            while (*m) *p++ = *m++;
            ssize_t w = write(2, b, (size_t)(p - b));
            (void)w;
        }
        uc->uc_mcontext.regs[0] = (unsigned long long)-ENOSYS;
    }
    errno = saved;
}

/* ------------------------------------------------------------------- paths */

#define MAX_MAPS 16
static struct { const char *from; size_t flen; const char *to; } maps[MAX_MAPS];
static int nmaps;

/* Parsed once from the constructor, before any other thread exists. */
static void load_maps(void) {
    const char *e = getenv("SOLOIST_PATH_MAP");
    if (!e) return;
    char *s = strdup(e), *save = NULL; /* kept for the life of the process */
    if (!s) return;
    for (char *t = strtok_r(s, ":", &save); t && nmaps < MAX_MAPS; t = strtok_r(NULL, ":", &save)) {
        char *eq = strchr(t, '=');
        if (!eq || eq == t) continue;
        *eq = 0;
        size_t flen = strlen(t);
        while (flen > 1 && t[flen - 1] == '/') t[--flen] = 0; /* "/tmp/" means "/tmp" */
        maps[nmaps].from = t;
        maps[nmaps].flen = flen;
        maps[nmaps].to = eq + 1;
        nmaps++;
    }
}
/* Prefix match on whole path components. A result that does not fit keeps the
 * original path, which then simply fails to exist. */
static const char *remap(const char *p, char *buf, size_t n) {
    if (!p || p[0] != '/') return p;
    for (int i = 0; i < nmaps; i++) {
        size_t fl = maps[i].flen;
        if (strncmp(p, maps[i].from, fl) == 0 && (p[fl] == 0 || p[fl] == '/')) {
            int w = snprintf(buf, n, "%s%s", maps[i].to, p + fl);
            return w >= 0 && (size_t)w < n ? buf : p;
        }
    }
    return p;
}

/* Only what soloist imports (open*, fopen*, access, stat*, opendir, mkdir, unlink). */
#define MODE_ARG(flags) \
    mode_t mode = 0; \
    if ((flags) & (O_CREAT | O_TMPFILE)) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }

EXPORT int open(const char *path, int flags, ...) {
    char b[PATH_MAX];
    MODE_ARG(flags)
    return NEXT(open)(remap(path, b, sizeof b), flags, mode);
}
EXPORT int open64(const char *path, int flags, ...) {
    char b[PATH_MAX];
    MODE_ARG(flags)
    return NEXT(open64)(remap(path, b, sizeof b), flags, mode);
}
EXPORT int __open_2(const char *path, int flags) {
    char b[PATH_MAX];
    return NEXT(open)(remap(path, b, sizeof b), flags);
}
EXPORT int __openat_2(int dirfd, const char *path, int flags) {
    char b[PATH_MAX];
    return NEXT(openat)(dirfd, remap(path, b, sizeof b), flags);
}
EXPORT FILE *fopen(const char *path, const char *mode) {
    char b[PATH_MAX];
    return NEXT(fopen)(remap(path, b, sizeof b), mode);
}
EXPORT FILE *fopen64(const char *path, const char *mode) {
    char b[PATH_MAX];
    return NEXT(fopen64)(remap(path, b, sizeof b), mode);
}
EXPORT int access(const char *path, int mode) {
    char b[PATH_MAX];
    return NEXT(access)(remap(path, b, sizeof b), mode);
}
EXPORT int stat(const char *path, struct stat *st) {
    char b[PATH_MAX];
    return NEXT(stat)(remap(path, b, sizeof b), st);
}
EXPORT int lstat(const char *path, struct stat *st) {
    char b[PATH_MAX];
    return NEXT(lstat)(remap(path, b, sizeof b), st);
}
EXPORT int stat64(const char *path, struct stat64 *st) {
    char b[PATH_MAX];
    return NEXT(stat64)(remap(path, b, sizeof b), st);
}
EXPORT int lstat64(const char *path, struct stat64 *st) {
    char b[PATH_MAX];
    return NEXT(lstat64)(remap(path, b, sizeof b), st);
}
EXPORT DIR *opendir(const char *path) {
    char b[PATH_MAX];
    return NEXT(opendir)(remap(path, b, sizeof b));
}
EXPORT int mkdir(const char *path, mode_t mode) {
    char b[PATH_MAX];
    return NEXT(mkdir)(remap(path, b, sizeof b), mode);
}
EXPORT int unlink(const char *path) {
    char b[PATH_MAX];
    return NEXT(unlink)(remap(path, b, sizeof b));
}

/* ---------------------------------------------------------------- crashpad */

static int is_crashpad(char *const argv[]) {
    for (int i = 0; argv && argv[i] && i < 64; i++)
        if (strstr(argv[i], "crashpad-handler") || strncmp(argv[i], "--database=", 11) == 0) return 1;
    return 0;
}
static pid_t main_pid;
/* crashpad spawns from a short-lived forked child that would abort() on failure */
static int refuse_crashpad(void) {
    if (main_pid && getpid() != main_pid) _exit(0);
    return ENOENT;
}
EXPORT int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *at,
                       char *const argv[], char *const envp[]) {
    if (is_crashpad(argv)) return refuse_crashpad();
    return NEXT(posix_spawn)(pid, path, fa, at, argv, envp);
}
EXPORT int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *at,
                        char *const argv[], char *const envp[]) {
    if (is_crashpad(argv)) return refuse_crashpad();
    return NEXT(posix_spawnp)(pid, file, fa, at, argv, envp);
}

/* ------------------------------------------------------------------ signals */

/* Nobody else (crashpad) gets to replace the SIGSYS handler installed below. */
static int sigsys_installed;
EXPORT int sigaction(int sig, const struct sigaction *act, struct sigaction *old) {
    static int (*real)(int, const struct sigaction *, struct sigaction *);
    if (!real) real = dlsym(RTLD_NEXT, "sigaction");
    if (sig == SIGSYS && act && sigsys_installed) return real(sig, NULL, old);
    return real(sig, act, old);
}
EXPORT sighandler_t signal(int sig, sighandler_t h) {
    if (sig == SIGSYS) return SIG_DFL;
    return NEXT(signal)(sig, h);
}

__attribute__((constructor(101))) static void compat_init(void) {
    main_pid = getpid();
    load_maps();
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSYS, &sa, NULL);
    sigsys_installed = 1;
    /* logs go to a pipe read by the app; keep them flowing line by line */
    setvbuf(stdout, NULL, _IOLBF, 0);
}

/* --------------------------------------------------------------------- DNS */

#define MAX_ADDRS 32
#define MAX_HOST 255
struct raddr { int family; unsigned char a[16]; };

/* returns number of addresses, 0 = not found, -1 = resolver unreachable */
static int app_resolve(const char *host, struct raddr *out, int max) {
    const char *name = getenv("SOLOIST_RESOLVER_SOCK");
    struct sockaddr_un sa;
    if (!name || !*name || strlen(name) > sizeof sa.sun_path - 2) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    /* a hung app must not hang the caller forever */
    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    size_t n = strlen(name);
    memcpy(sa.sun_path + 1, name, n);
    int r;
    do {
        r = connect(fd, (struct sockaddr *)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n));
    } while (r < 0 && errno == EINTR);
    if (r < 0) { close(fd); return -1; }
    char req[MAX_HOST + 2];
    int rl = snprintf(req, sizeof req, "%s\n", host);
    if (rl <= 0 || send(fd, req, (size_t)rl, MSG_NOSIGNAL) != rl) { close(fd); return -1; }
    char buf[4096];
    size_t got = 0;
    for (;;) {
        ssize_t k = recv(fd, buf + got, sizeof buf - 1 - got, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
        if (got >= sizeof buf - 1) break;
    }
    close(fd);
    buf[got] = 0;
    int cnt = 0;
    char *save = NULL;
    for (char *l = strtok_r(buf, "\r\n", &save); l && cnt < max; l = strtok_r(NULL, "\r\n", &save)) {
        if (inet_pton(AF_INET, l, out[cnt].a) == 1) out[cnt++].family = AF_INET;
        else if (inet_pton(AF_INET6, l, out[cnt].a) == 1) out[cnt++].family = AF_INET6;
    }
    return cnt;
}

static int is_numeric(const char *h) {
    unsigned char t[16];
    if (inet_pton(AF_INET, h, t) == 1) return 1;
    char tmp[128];
    const char *pct = strchr(h, '%');
    if (pct && (size_t)(pct - h) < sizeof tmp) { memcpy(tmp, h, (size_t)(pct - h)); tmp[pct - h] = 0; h = tmp; }
    return inet_pton(AF_INET6, h, t) == 1;
}
/* names the app resolver should see; everything else goes to glibc */
static int use_app_resolver(const char *node) {
    return node && !is_numeric(node) && strcmp(node, "localhost") != 0 && getenv("SOLOIST_RESOLVER_SOCK");
}
static int valid_host(const char *h) {
    size_t n = strlen(h);
    return n > 0 && n <= MAX_HOST && !strpbrk(h, "\r\n");
}

EXPORT int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    int flags = hints ? hints->ai_flags : 0;
    if ((flags & AI_NUMERICHOST) || !use_app_resolver(node)) return NEXT(getaddrinfo)(node, service, hints, res);
    if (!valid_host(node)) return EAI_NONAME;

    int port = 0;
    if (service && *service) {
        char *end;
        long p = strtol(service, &end, 10);
        if (*end == 0) {
            if (p < 0 || p > 65535) return EAI_SERVICE;
            port = (int)p;
        } else if (!strcmp(service, "https")) port = 443;
        else if (!strcmp(service, "http")) port = 80;
        else return EAI_SERVICE;
    }
    struct raddr addrs[MAX_ADDRS];
    int n = app_resolve(node, addrs, MAX_ADDRS);
    if (n < 0) return EAI_AGAIN;
    if (n == 0) return EAI_NONAME;

    int want = hints ? hints->ai_family : AF_UNSPEC;
    int socktype = hints ? hints->ai_socktype : 0;
    int proto = hints ? hints->ai_protocol : 0;
    static const int types[2][2] = { { SOCK_STREAM, IPPROTO_TCP }, { SOCK_DGRAM, IPPROTO_UDP } };
    struct addrinfo *head = NULL, **tail = &head;
    for (int i = 0; i < n; i++) {
        if (want != AF_UNSPEC && want != addrs[i].family) continue;
        for (int t = 0; t < 2; t++) {
            if (socktype && socktype != types[t][0]) continue;
            if (proto && proto != types[t][1]) continue;
            size_t alen = addrs[i].family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
            /* one allocation per node, like glibc, so glibc's freeaddrinfo() can free it */
            struct addrinfo *ai = calloc(1, sizeof *ai + alen);
            if (!ai) goto nomem;
            *tail = ai;
            tail = &ai->ai_next;
            ai->ai_family = addrs[i].family;
            ai->ai_socktype = types[t][0];
            ai->ai_protocol = types[t][1];
            ai->ai_addrlen = (socklen_t)alen;
            ai->ai_addr = (struct sockaddr *)(ai + 1);
            if (addrs[i].family == AF_INET) {
                struct sockaddr_in *s4 = (struct sockaddr_in *)ai->ai_addr;
                s4->sin_family = AF_INET;
                s4->sin_port = htons((uint16_t)port);
                memcpy(&s4->sin_addr, addrs[i].a, 4);
            } else {
                struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ai->ai_addr;
                s6->sin6_family = AF_INET6;
                s6->sin6_port = htons((uint16_t)port);
                memcpy(&s6->sin6_addr, addrs[i].a, 16);
            }
            if (ai == head && (flags & AI_CANONNAME) && !(ai->ai_canonname = strdup(node))) goto nomem;
        }
    }
    if (!head) return EAI_NONAME;
    *res = head;
    return 0;
nomem:
    freeaddrinfo(head); /* glibc's: nodes are single allocations plus canonname */
    return EAI_MEMORY;
}

EXPORT struct hostent *gethostbyname(const char *name) {
    static __thread struct hostent he;
    static __thread unsigned char addr[MAX_ADDRS][4];
    static __thread char *list[MAX_ADDRS + 1];
    static __thread char *aliases[1];
    static __thread char hname[MAX_HOST + 1];
    if (!use_app_resolver(name)) return NEXT(gethostbyname)(name);
    if (!valid_host(name)) { h_errno = HOST_NOT_FOUND; return NULL; }
    struct raddr addrs[MAX_ADDRS];
    int n = app_resolve(name, addrs, MAX_ADDRS), k = 0;
    for (int i = 0; i < n; i++)
        if (addrs[i].family == AF_INET) { memcpy(addr[k], addrs[i].a, 4); list[k] = (char *)addr[k]; k++; }
    if (k == 0) { h_errno = n < 0 ? TRY_AGAIN : HOST_NOT_FOUND; return NULL; }
    list[k] = NULL;
    snprintf(hname, sizeof hname, "%s", name);
    he.h_name = hname;
    he.h_aliases = aliases;
    he.h_addrtype = AF_INET;
    he.h_length = 4;
    he.h_addr_list = list;
    return &he;
}

/* ------------------------------------------------------------------ sockets */

/* the seccomp filter allows accept4 but not accept; see on_sigsys for raw calls */
EXPORT int accept(int fd, struct sockaddr *addr, socklen_t *len) { return accept4(fd, addr, len, 0); }

/*
 * glibc's getifaddrs() binds a netlink socket and dumps RTM_GETLINK, both of which
 * SELinux denies to apps. Like bionic, use an unbound socket and RTM_GETADDR only,
 * and fill in names/flags with ioctls.
 */
struct ifnode {
    struct ifaddrs ifa;
    char name[IF_NAMESIZE];
    struct sockaddr_storage addr, mask, broad;
};

static void fill_sockaddr(struct sockaddr_storage *ss, int family, const void *data, size_t len, unsigned ifindex) {
    memset(ss, 0, sizeof *ss);
    if (family == AF_INET && len >= 4) {
        struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
        s4->sin_family = AF_INET;
        memcpy(&s4->sin_addr, data, 4);
    } else if (family == AF_INET6 && len >= 16) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6;
        memcpy(&s6->sin6_addr, data, 16);
        if (IN6_IS_ADDR_LINKLOCAL(&s6->sin6_addr)) s6->sin6_scope_id = ifindex;
    }
}
static void fill_mask(struct sockaddr_storage *ss, int family, unsigned prefix) {
    unsigned char m[16];
    memset(m, 0, sizeof m);
    for (unsigned i = 0; i < prefix && i < 128; i++) m[i / 8] |= (unsigned char)(0x80 >> (i % 8));
    fill_sockaddr(ss, family, m, family == AF_INET ? 4 : 16, 0);
}

EXPORT void freeifaddrs(struct ifaddrs *ifa) {
    while (ifa) {
        struct ifaddrs *n = ifa->ifa_next;
        free(ifa);
        ifa = n;
    }
}

/*
 * Soloist announces itself over mDNS on every interface it is shown and puts their
 * addresses in its records. A phone's mobile data interfaces (rmnet, ccmni, IMS tunnels)
 * cannot carry Spotify Connect discovery, and an address from them sends the Spotify
 * app looking in the wrong place: show only the local network ones (Wi-Fi, the phone's
 * own hotspot, Ethernet) and loopback.
 */
static int local_network_iface(const char *name) {
    static const char *const prefixes[] = { "lo", "wlan", "swlan", "ap", "eth", "softap" };
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++)
        if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0) return 1;
    return 0;
}

EXPORT int getifaddrs(struct ifaddrs **out) {
    *out = NULL;
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return -1;
    struct { struct nlmsghdr h; struct ifaddrmsg m; } req;
    memset(&req, 0, sizeof req);
    req.h.nlmsg_len = NLMSG_LENGTH(sizeof req.m);
    req.h.nlmsg_type = RTM_GETADDR;
    req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.h.nlmsg_seq = 1;
    req.m.ifa_family = AF_UNSPEC;
    if (send(fd, &req, req.h.nlmsg_len, 0) < 0) { close(fd); return -1; }

    int io = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifaddrs *head = NULL, **tail = &head;
    char *buf = malloc(65536);
    if (!buf) { if (io >= 0) close(io); close(fd); errno = ENOMEM; return -1; }
    int done = 0, failed = 0;
    while (!done) {
        ssize_t n = recv(fd, buf, 65536, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > 65536) { failed = 1; break; }
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
            if (h->nlmsg_type != RTM_NEWADDR) continue;
            struct ifaddrmsg *m = NLMSG_DATA(h);
            if (m->ifa_family != AF_INET && m->ifa_family != AF_INET6) continue;
            const void *local = NULL, *address = NULL, *broad = NULL;
            size_t alen = 0;
            const char *label = NULL;
            int rl = (int)IFA_PAYLOAD(h);
            for (struct rtattr *a = IFA_RTA(m); RTA_OK(a, rl); a = RTA_NEXT(a, rl)) {
                switch (a->rta_type) {
                case IFA_LOCAL: local = RTA_DATA(a); alen = RTA_PAYLOAD(a); break;
                case IFA_ADDRESS: address = RTA_DATA(a); if (!alen) alen = RTA_PAYLOAD(a); break;
                case IFA_BROADCAST: broad = RTA_DATA(a); break;
                case IFA_LABEL: label = RTA_DATA(a); break;
                }
            }
            const void *addr = local ? local : address;
            if (!addr) continue;
            struct ifnode *nd = calloc(1, sizeof *nd);
            if (!nd) { failed = 1; done = 1; errno = ENOMEM; break; }
            if (label) snprintf(nd->name, sizeof nd->name, "%s", label);
            else if (!if_indextoname(m->ifa_index, nd->name)) snprintf(nd->name, sizeof nd->name, "if%u", m->ifa_index);
            if (!local_network_iface(nd->name)) { free(nd); continue; }
            nd->ifa.ifa_name = nd->name;
            struct ifreq ifr;
            memset(&ifr, 0, sizeof ifr);
            snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", nd->name);
            if (io >= 0 && ioctl(io, SIOCGIFFLAGS, &ifr) == 0) nd->ifa.ifa_flags = (unsigned short)ifr.ifr_flags;
            else nd->ifa.ifa_flags = IFF_UP | IFF_RUNNING | IFF_MULTICAST | (strcmp(nd->name, "lo") ? IFF_BROADCAST : IFF_LOOPBACK);
            if ((m->ifa_family == AF_INET && *(const unsigned char *)addr == 127) ||
                (m->ifa_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK((const struct in6_addr *)addr)))
                nd->ifa.ifa_flags = (nd->ifa.ifa_flags | IFF_LOOPBACK) & ~IFF_BROADCAST;
            fill_sockaddr(&nd->addr, m->ifa_family, addr, alen, m->ifa_index);
            nd->ifa.ifa_addr = (struct sockaddr *)&nd->addr;
            fill_mask(&nd->mask, m->ifa_family, m->ifa_prefixlen);
            nd->ifa.ifa_netmask = (struct sockaddr *)&nd->mask;
            if (broad && m->ifa_family == AF_INET) {
                fill_sockaddr(&nd->broad, AF_INET, broad, 4, 0);
                nd->ifa.ifa_broadaddr = (struct sockaddr *)&nd->broad;
            }
            *tail = &nd->ifa;
            tail = &nd->ifa.ifa_next;
        }
    }
    int err = errno;
    free(buf);
    if (io >= 0) close(io);
    close(fd);
    if (failed) { freeifaddrs(head); errno = err; return -1; }
    *out = head;
    return 0;
}
