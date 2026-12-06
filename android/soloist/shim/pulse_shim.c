/*
 * Minimal libpulse.so.0 replacement for running Spotify's "soloist" on Android.
 *
 * soloist dlopen()s libpulse.so.0 and drives a playback stream with its own
 * writer thread (pa_stream_writable_size + pa_stream_write). This shim
 * implements just that subset of the API and forwards the PCM over an abstract
 * unix socket (name in $SOLOIST_AUDIO_SOCK) to the Android app, which plays it
 * through AudioTrack.
 *
 * Wire protocol, shim -> app:   [u8 type][u32 len LE][payload]
 *   1 FORMAT  u32 rate, u8 channels, u8 pa_sample_format
 *   2 DATA    pcm bytes
 *   3 CORK    u8 corked
 *   4 FLUSH
 *   5 VOLUME  u32 pa volume (0x10000 = 100%)
 * app -> shim:                  [u8 type][u64 value LE]
 *   1 ACK     cumulative count of DATA bytes the app has accepted or discarded
 *
 * Flow control is credit based: the shim never has more than `window` bytes
 * un-acked, so control messages are never stuck behind a blocked data write.
 *
 * Without $SOLOIST_AUDIO_SOCK, or once the app end goes away, the stream turns
 * into a real-time null sink so soloist keeps running (and keeps its clock)
 * instead of stalling on credit that will never come back. A new stream
 * connects afresh, so an app restart is picked up at the next track.
 *
 * Locking: pa_threaded_mainloop's recursive lock `mu` guards the client-visible
 * state and callbacks, as in real libpulse. Per stream, `bmu` guards the byte
 * queue and counters and `wmu` serialises socket writes. Order: wmu, then bmu.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <pulse/pulseaudio.h>

#define EXPORT __attribute__((visibility("default")))

static void *xcalloc(size_t n) {
    void *p = calloc(1, n);
    if (!p) abort();
    return p;
}

static uint64_t now_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000;
}

/* ---------------------------------------------------------------- mainloop */

/* Callbacks must run on one thread, with the client-visible lock held; this
 * queue is that thread's inbox. */
typedef void (*task_fn)(void *a, void *b, void *c, long d);
struct task {
    struct task *next;
    task_fn fn;
    void *a, *b, *c;
    long d;
};

struct pa_threaded_mainloop {
    pthread_mutex_t mu; /* the client-visible (recursive) lock */
    pthread_cond_t cond;
    pthread_mutex_t qmu;
    pthread_cond_t qcond;
    struct task *head, *tail;
    pthread_t thr;
    int started, quit;
    pa_mainloop_api api;
};

static void ml_post(pa_threaded_mainloop *m, task_fn fn, void *a, void *b, void *c, long d) {
    struct task *t = xcalloc(sizeof *t);
    t->fn = fn; t->a = a; t->b = b; t->c = c; t->d = d;
    pthread_mutex_lock(&m->qmu);
    if (m->tail) m->tail->next = t; else m->head = t;
    m->tail = t;
    pthread_cond_signal(&m->qcond);
    pthread_mutex_unlock(&m->qmu);
}

static void *ml_run(void *arg) {
    pa_threaded_mainloop *m = arg;
    pthread_setname_np(pthread_self(), "pa-shim-loop");
    for (;;) {
        pthread_mutex_lock(&m->qmu);
        while (!m->head && !m->quit) pthread_cond_wait(&m->qcond, &m->qmu);
        if (m->quit) { pthread_mutex_unlock(&m->qmu); break; }
        struct task *t = m->head;
        m->head = t->next;
        if (!m->head) m->tail = NULL;
        pthread_mutex_unlock(&m->qmu);
        pthread_mutex_lock(&m->mu);
        t->fn(t->a, t->b, t->c, t->d);
        pthread_mutex_unlock(&m->mu);
        free(t);
    }
    return NULL;
}

EXPORT pa_threaded_mainloop *pa_threaded_mainloop_new(void) {
    pa_threaded_mainloop *m = xcalloc(sizeof *m);
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->mu, &at);
    pthread_mutexattr_destroy(&at);
    pthread_cond_init(&m->cond, NULL);
    pthread_mutex_init(&m->qmu, NULL);
    pthread_cond_init(&m->qcond, NULL);
    m->api.userdata = m;
    return m;
}
EXPORT int pa_threaded_mainloop_start(pa_threaded_mainloop *m) {
    if (m->started) return 0;
    if (pthread_create(&m->thr, NULL, ml_run, m)) return -1;
    m->started = 1;
    return 0;
}
EXPORT void pa_threaded_mainloop_stop(pa_threaded_mainloop *m) {
    if (!m->started) return;
    pthread_mutex_lock(&m->qmu);
    m->quit = 1;
    pthread_cond_broadcast(&m->qcond);
    pthread_mutex_unlock(&m->qmu);
    pthread_join(m->thr, NULL);
    m->started = 0;
}
EXPORT void pa_threaded_mainloop_free(pa_threaded_mainloop *m) {
    pa_threaded_mainloop_stop(m);
    while (m->head) { struct task *t = m->head; m->head = t->next; free(t); }
    pthread_cond_destroy(&m->cond);
    pthread_cond_destroy(&m->qcond);
    pthread_mutex_destroy(&m->mu);
    pthread_mutex_destroy(&m->qmu);
    free(m);
}
EXPORT void pa_threaded_mainloop_lock(pa_threaded_mainloop *m) { pthread_mutex_lock(&m->mu); }
EXPORT void pa_threaded_mainloop_unlock(pa_threaded_mainloop *m) { pthread_mutex_unlock(&m->mu); }
EXPORT void pa_threaded_mainloop_wait(pa_threaded_mainloop *m) { pthread_cond_wait(&m->cond, &m->mu); }
/* wait_for_accept is not implemented: callers that use it only lose the rendezvous. */
EXPORT void pa_threaded_mainloop_signal(pa_threaded_mainloop *m, int wait_for_accept) {
    (void)wait_for_accept;
    pthread_cond_broadcast(&m->cond);
}
EXPORT void pa_threaded_mainloop_accept(pa_threaded_mainloop *m) { (void)m; }
EXPORT pa_mainloop_api *pa_threaded_mainloop_get_api(pa_threaded_mainloop *m) { return &m->api; }
EXPORT int pa_threaded_mainloop_in_thread(pa_threaded_mainloop *m) {
    return m->started && pthread_equal(pthread_self(), m->thr);
}

/* --------------------------------------------------------------- operation */

struct pa_operation {
    int ref;
    pa_operation_state_t state;
};
static pa_operation *op_new(void) {
    pa_operation *o = xcalloc(sizeof *o);
    o->ref = 2; /* caller + pending task */
    o->state = PA_OPERATION_RUNNING;
    return o;
}
EXPORT void pa_operation_unref(pa_operation *o) {
    if (o && __atomic_sub_fetch(&o->ref, 1, __ATOMIC_ACQ_REL) == 0) free(o);
}
EXPORT pa_operation *pa_operation_ref(pa_operation *o) { __atomic_add_fetch(&o->ref, 1, __ATOMIC_RELAXED); return o; }
EXPORT pa_operation_state_t pa_operation_get_state(const pa_operation *o) { return o->state; }
EXPORT void pa_operation_cancel(pa_operation *o) { o->state = PA_OPERATION_CANCELLED; }

/* ----------------------------------------------------------------- context */

struct pa_stream;
struct pa_context {
    int ref;
    pa_threaded_mainloop *ml;
    pa_context_state_t state;
    pa_context_notify_cb_t state_cb;
    void *state_ud;
    pa_context_subscribe_cb_t sub_cb;
    void *sub_ud;
    struct pa_stream *stream; /* the (single) live playback stream */
    uint32_t volume;          /* remembered across streams */
};

EXPORT pa_context *pa_context_new(pa_mainloop_api *api, const char *name) {
    (void)name;
    pa_context *c = xcalloc(sizeof *c);
    c->ref = 1;
    c->ml = api->userdata;
    c->state = PA_CONTEXT_UNCONNECTED;
    c->volume = PA_VOLUME_NORM;
    return c;
}
EXPORT pa_context *pa_context_new_with_proplist(pa_mainloop_api *api, const char *name, const pa_proplist *p) {
    (void)p;
    return pa_context_new(api, name);
}
EXPORT pa_context *pa_context_ref(pa_context *c) { __atomic_add_fetch(&c->ref, 1, __ATOMIC_RELAXED); return c; }
EXPORT void pa_context_unref(pa_context *c) {
    if (__atomic_sub_fetch(&c->ref, 1, __ATOMIC_ACQ_REL) == 0) free(c);
}
EXPORT void pa_context_set_state_callback(pa_context *c, pa_context_notify_cb_t cb, void *ud) {
    c->state_cb = cb; c->state_ud = ud;
}
static void ctx_state_task(void *a, void *b, void *cc, long d) {
    (void)b; (void)cc;
    pa_context *c = a;
    c->state = (pa_context_state_t)d;
    if (c->state_cb) c->state_cb(c, c->state_ud);
    pa_context_unref(c);
}
static void ctx_set_state(pa_context *c, pa_context_state_t st) {
    pa_context_ref(c);
    ml_post(c->ml, ctx_state_task, c, NULL, NULL, st);
}
/* There is no server to talk to: walk through the states a connect passes. */
EXPORT int pa_context_connect(pa_context *c, const char *server, pa_context_flags_t flags, const pa_spawn_api *api) {
    (void)server; (void)flags; (void)api;
    /* Clients read the state right after connect returns, and UNCONNECTED is not
     * PA_CONTEXT_IS_GOOD: Soloist then gives up on PulseAudio and plays to a dummy. */
    c->state = PA_CONTEXT_CONNECTING;
    ctx_set_state(c, PA_CONTEXT_CONNECTING);
    ctx_set_state(c, PA_CONTEXT_AUTHORIZING);
    ctx_set_state(c, PA_CONTEXT_SETTING_NAME);
    ctx_set_state(c, PA_CONTEXT_READY);
    return 0;
}
EXPORT void pa_context_disconnect(pa_context *c) {
    c->state = PA_CONTEXT_TERMINATED;
    ctx_set_state(c, PA_CONTEXT_TERMINATED);
}
EXPORT pa_context_state_t pa_context_get_state(const pa_context *c) { return c->state; }
EXPORT int pa_context_errno(const pa_context *c) { (void)c; return PA_OK; }
EXPORT void pa_context_set_subscribe_callback(pa_context *c, pa_context_subscribe_cb_t cb, void *ud) {
    c->sub_cb = cb; c->sub_ud = ud;
}

static void success_task(void *a, void *b, void *cc, long d) {
    pa_operation *o = a;
    pa_context *c = cc;
    pa_context_success_cb_t cb = (pa_context_success_cb_t)(uintptr_t)d;
    if (o->state == PA_OPERATION_RUNNING) {
        o->state = PA_OPERATION_DONE;
        if (cb) cb(c, 1, b);
    }
    pa_operation_unref(o);
    pa_context_unref(c);
}
static pa_operation *ctx_success(pa_context *c, pa_context_success_cb_t cb, void *ud) {
    pa_operation *o = op_new();
    pa_context_ref(c);
    ml_post(c->ml, success_task, o, ud, c, (long)(uintptr_t)cb);
    return o;
}
EXPORT pa_operation *pa_context_subscribe(pa_context *c, pa_subscription_mask_t m, pa_context_success_cb_t cb, void *ud) {
    (void)m;
    return ctx_success(c, cb, ud);
}

/* ------------------------------------------------------------------ stream */

struct pa_stream {
    int ref;
    pa_context *ctx;
    pa_sample_spec spec;
    pa_stream_state_t state;
    pa_stream_notify_cb_t underflow_cb, started_cb, state_cb;
    void *underflow_ud, *started_ud, *state_ud;

    pthread_mutex_t bmu; /* guards everything below up to fd */
    pthread_cond_t bcond;
    uint8_t *q;
    size_t qoff, qlen, qcap; /* unsent bytes are q[qoff, qlen) */
    uint32_t tlength, window, frame;
    int corked, closing, running, was_playing, dead;
    uint64_t write_index;
    uint64_t sent;  /* handed to the transport (or the null clock) */
    uint64_t acked; /* confirmed by the app, plus bytes dropped by a flush */
    uint64_t drop;  /* bytes counted into `acked` that the app never saw */
    uint64_t gen;   /* bumped by flush: data taken before it must not go out */
    pa_timing_info ti;

    int fd; /* -1: null sink */
    pthread_mutex_t wmu;
    pthread_t tx, rx;
    int have_rx;
};

static int write_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        ssize_t r = send(fd, b, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        b += r; n -= (size_t)r;
    }
    return 0;
}
/* Caller holds wmu. A failed write leaves the stream framing broken, so the
 * connection is abandoned; the rx thread notices and switches to null sink. */
static void send_locked(pa_stream *s, uint8_t type, const void *payload, uint32_t len) {
    if (s->fd < 0) return;
    uint8_t h[5] = { type, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24) };
    if (write_all(s->fd, h, 5) < 0 || (len && write_all(s->fd, payload, len) < 0)) shutdown(s->fd, SHUT_RDWR);
}
static void send_msg(pa_stream *s, uint8_t type, const void *payload, uint32_t len) {
    pthread_mutex_lock(&s->wmu);
    send_locked(s, type, payload, len);
    pthread_mutex_unlock(&s->wmu);
}
static void send_u32(pa_stream *s, uint8_t type, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    send_msg(s, type, b, 4);
}

static void stream_cb_task(void *a, void *b, void *cc, long d) {
    pa_stream *s = a;
    pa_stream_notify_cb_t cb = (pa_stream_notify_cb_t)(uintptr_t)d;
    (void)cc;
    cb(s, b);
    pa_stream_unref(s);
}
static void post_stream_cb(pa_stream *s, pa_stream_notify_cb_t cb, void *ud) {
    if (!cb) return;
    pa_stream_ref(s);
    ml_post(s->ctx->ml, stream_cb_task, s, ud, NULL, (long)(uintptr_t)cb);
}

/* Sends one chunk unless a flush overtook it. */
static void send_data(pa_stream *s, const uint8_t *chunk, size_t n, uint64_t gen) {
    pthread_mutex_lock(&s->wmu);
    pthread_mutex_lock(&s->bmu);
    int stale = gen != s->gen;
    if (stale) {
        s->acked += n;
        s->drop += n;
        pthread_cond_broadcast(&s->bcond);
    }
    pthread_mutex_unlock(&s->bmu);
    if (!stale) send_locked(s, 2, chunk, (uint32_t)n);
    pthread_mutex_unlock(&s->wmu);
}

static void *tx_thread(void *arg) {
    pa_stream *s = arg;
    uint8_t chunk[8192];
    pthread_setname_np(pthread_self(), "pa-shim-tx");
    uint64_t null_clock = now_usec(), empty_since = 0;
    size_t bps = pa_bytes_per_second(&s->spec);
    pthread_mutex_lock(&s->bmu);
    while (!s->closing) {
        if (s->corked) {
            pthread_cond_wait(&s->bcond, &s->bmu);
            null_clock = now_usec();
            empty_since = 0;
            continue;
        }
        int null = s->fd < 0 || s->dead;
        if (null) {
            /* "play" whatever is in flight in real time */
            uint64_t t = now_usec();
            uint64_t can = (t - null_clock) * bps / 1000000;
            can -= can % s->frame;
            if (can) {
                null_clock += can * 1000000 / bps;
                uint64_t fl = s->sent - s->acked;
                s->acked += can < fl ? can : fl;
            }
        }
        if (s->qlen == s->qoff && s->sent == s->acked) {
            /* Everything was handed to AudioTrack, which still holds its own buffer:
             * only call it an underflow once that has had time to run dry too. */
            uint64_t t = now_usec();
            if (!empty_since) empty_since = t;
            if (s->was_playing && t - empty_since > 300000) {
                s->was_playing = 0;
                post_stream_cb(s, s->underflow_cb, s->underflow_ud);
            }
        } else {
            empty_since = 0;
        }
        uint64_t inflight = s->sent - s->acked;
        size_t room = s->window > inflight ? (size_t)(s->window - inflight) : 0;
        size_t n = s->qlen - s->qoff < room ? s->qlen - s->qoff : room;
        if (n > sizeof chunk) n = sizeof chunk;
        n -= n % s->frame;
        if (n == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += null ? 5000000 : 50000000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&s->bcond, &s->bmu, &ts);
            continue;
        }
        memcpy(chunk, s->q + s->qoff, n);
        s->qoff += n;
        if (s->qoff == s->qlen) s->qoff = s->qlen = 0;
        s->sent += n;
        uint64_t gen = s->gen;
        if (!s->was_playing) {
            s->was_playing = 1;
            post_stream_cb(s, s->started_cb, s->started_ud);
        }
        pthread_mutex_unlock(&s->bmu);
        if (!null) send_data(s, chunk, n, gen);
        pthread_mutex_lock(&s->bmu);
    }
    pthread_mutex_unlock(&s->bmu);
    return NULL;
}

static void *rx_thread(void *arg) {
    pa_stream *s = arg;
    pthread_setname_np(pthread_self(), "pa-shim-rx");
    for (;;) {
        uint8_t m[9];
        size_t got = 0;
        while (got < sizeof m) {
            ssize_t r = recv(s->fd, m + got, sizeof m - got, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) goto out;
            got += (size_t)r;
        }
        if (m[0] != 1) continue; /* unknown message: fixed size, safe to skip */
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)m[1 + i] << (8 * i);
        pthread_mutex_lock(&s->bmu);
        v += s->drop;
        if (v > s->acked && v <= s->sent) s->acked = v;
        pthread_cond_broadcast(&s->bcond);
        pthread_mutex_unlock(&s->bmu);
    }
out:
    pthread_mutex_lock(&s->bmu);
    s->dead = 1; /* the app is gone: keep time as a null sink */
    pthread_cond_broadcast(&s->bcond);
    pthread_mutex_unlock(&s->bmu);
    return NULL;
}

static int audio_connect(void) {
    const char *name = getenv("SOLOIST_AUDIO_SOCK");
    if (!name || !*name) return -1;
    struct sockaddr_un sa;
    size_t n = strlen(name);
    if (n > sizeof sa.sun_path - 2) {
        fprintf(stderr, "[pa-shim] audio socket name too long\n");
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path + 1, name, n); /* abstract namespace */
    int r;
    do {
        r = connect(fd, (struct sockaddr *)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n));
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        fprintf(stderr, "[pa-shim] cannot connect to audio socket @%s: %s\n", name, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int format_supported(const pa_sample_spec *ss) {
    switch (ss->format) {
    case PA_SAMPLE_U8: case PA_SAMPLE_S16LE: case PA_SAMPLE_FLOAT32LE:
    case PA_SAMPLE_S32LE: case PA_SAMPLE_S24LE: case PA_SAMPLE_S24_32LE:
        break;
    default:
        return 0;
    }
    return ss->rate >= 8000 && ss->rate <= 384000 && ss->channels >= 1 && ss->channels <= 2;
}

EXPORT pa_stream *pa_stream_new_with_proplist(pa_context *c, const char *name, const pa_sample_spec *ss,
                                              const pa_channel_map *map, pa_proplist *p) {
    (void)map; (void)p; (void)name;
    if (!ss || !format_supported(ss)) {
        fprintf(stderr, "[pa-shim] unsupported sample spec\n");
        return NULL;
    }
    pa_stream *s = xcalloc(sizeof *s);
    s->ref = 1;
    s->ctx = pa_context_ref(c);
    s->spec = *ss;
    s->state = PA_STREAM_UNCONNECTED;
    s->fd = -1;
    s->frame = (uint32_t)pa_frame_size(ss);
    pthread_mutex_init(&s->bmu, NULL);
    pthread_cond_init(&s->bcond, NULL);
    pthread_mutex_init(&s->wmu, NULL);
    return s;
}
EXPORT pa_stream *pa_stream_new(pa_context *c, const char *name, const pa_sample_spec *ss, const pa_channel_map *map) {
    return pa_stream_new_with_proplist(c, name, ss, map, NULL);
}
EXPORT pa_stream *pa_stream_ref(pa_stream *s) { __atomic_add_fetch(&s->ref, 1, __ATOMIC_RELAXED); return s; }

static void stream_stop(pa_stream *s) {
    pthread_mutex_lock(&s->bmu);
    int was = s->running;
    s->running = 0;
    s->closing = 1;
    pthread_cond_broadcast(&s->bcond);
    pthread_mutex_unlock(&s->bmu);
    if (!was) return;
    if (s->fd >= 0) shutdown(s->fd, SHUT_RDWR); /* wakes a blocked send/recv */
    pthread_join(s->tx, NULL);
    if (s->have_rx) pthread_join(s->rx, NULL);
    pthread_mutex_lock(&s->wmu);
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    pthread_mutex_unlock(&s->wmu);
}
EXPORT void pa_stream_unref(pa_stream *s) {
    if (__atomic_sub_fetch(&s->ref, 1, __ATOMIC_ACQ_REL) != 0) return;
    stream_stop(s);
    if (s->ctx->stream == s) s->ctx->stream = NULL;
    pa_context_unref(s->ctx);
    pthread_mutex_destroy(&s->bmu);
    pthread_cond_destroy(&s->bcond);
    pthread_mutex_destroy(&s->wmu);
    free(s->q);
    free(s);
}
EXPORT void pa_stream_set_state_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud) { s->state_cb = cb; s->state_ud = ud; }
EXPORT void pa_stream_set_started_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud) { s->started_cb = cb; s->started_ud = ud; }
EXPORT void pa_stream_set_underflow_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *ud) { s->underflow_cb = cb; s->underflow_ud = ud; }
EXPORT pa_stream_state_t pa_stream_get_state(const pa_stream *s) { return __atomic_load_n(&s->state, __ATOMIC_ACQUIRE); }
EXPORT uint32_t pa_stream_get_index(const pa_stream *s) { (void)s; return 1; }
EXPORT int pa_stream_is_corked(const pa_stream *s) { return s->corked; }

static void stream_state_task(void *a, void *b, void *cc, long d) {
    (void)b; (void)cc;
    pa_stream *s = a;
    __atomic_store_n(&s->state, (pa_stream_state_t)d, __ATOMIC_RELEASE);
    if (s->state_cb) s->state_cb(s, s->state_ud);
    pa_stream_unref(s);
}
static void stream_set_state(pa_stream *s, pa_stream_state_t st) {
    pa_stream_ref(s);
    ml_post(s->ctx->ml, stream_state_task, s, NULL, NULL, st);
}

EXPORT int pa_stream_connect_playback(pa_stream *s, const char *dev, const pa_buffer_attr *attr, pa_stream_flags_t flags,
                                      const pa_cvolume *volume, pa_stream *sync) {
    (void)dev; (void)sync;
    if (s->running || s->closing) return PA_ERR_BADSTATE;
    size_t bps = pa_bytes_per_second(&s->spec);
    uint32_t tl = attr ? attr->tlength : (uint32_t)-1;
    if (tl == (uint32_t)-1 || tl == 0) tl = (uint32_t)(bps / 2);
    if (tl < bps / 20) tl = (uint32_t)(bps / 20);
    tl -= tl % s->frame;
    s->tlength = tl;
    /* at most ~120 ms in flight towards the app */
    s->window = (uint32_t)(bps * 120 / 1000);
    s->window -= s->window % s->frame;
    s->corked = (flags & PA_STREAM_START_CORKED) ? 1 : 0;
    if (volume) s->ctx->volume = pa_cvolume_avg(volume);

    s->fd = audio_connect();
    if (s->fd >= 0) {
        uint8_t f[6] = { (uint8_t)s->spec.rate, (uint8_t)(s->spec.rate >> 8), (uint8_t)(s->spec.rate >> 16),
                         (uint8_t)(s->spec.rate >> 24), s->spec.channels, (uint8_t)s->spec.format };
        send_msg(s, 1, f, 6);
        send_u32(s, 5, s->ctx->volume);
        uint8_t ck = (uint8_t)s->corked;
        send_msg(s, 3, &ck, 1);
        s->have_rx = pthread_create(&s->rx, NULL, rx_thread, s) == 0;
        if (!s->have_rx) s->dead = 1;
    }
    s->running = 1;
    if (pthread_create(&s->tx, NULL, tx_thread, s)) {
        s->running = 0;
        if (s->have_rx) { shutdown(s->fd, SHUT_RDWR); pthread_join(s->rx, NULL); s->have_rx = 0; }
        if (s->fd >= 0) close(s->fd);
        s->fd = -1;
        return PA_ERR_INTERNAL;
    }
    s->ctx->stream = s;
    s->state = PA_STREAM_CREATING;
    stream_set_state(s, PA_STREAM_CREATING);
    stream_set_state(s, PA_STREAM_READY);
    return 0;
}
EXPORT int pa_stream_disconnect(pa_stream *s) {
    stream_stop(s);
    stream_set_state(s, PA_STREAM_TERMINATED);
    return 0;
}

EXPORT size_t pa_stream_writable_size(const pa_stream *cs) {
    pa_stream *s = (pa_stream *)cs;
    if (pa_stream_get_state(s) != PA_STREAM_READY) return (size_t)-1;
    pthread_mutex_lock(&s->bmu);
    uint64_t buffered = (s->qlen - s->qoff) + (s->sent - s->acked);
    size_t w = buffered < s->tlength ? (size_t)(s->tlength - buffered) : 0;
    pthread_mutex_unlock(&s->bmu);
    return w - w % s->frame;
}
EXPORT int pa_stream_write(pa_stream *s, const void *data, size_t nbytes, pa_free_cb_t free_cb, int64_t offset,
                           pa_seek_mode_t seek) {
    (void)offset; (void)seek;
    int ret = 0;
    pthread_mutex_lock(&s->bmu);
    size_t live = s->qlen - s->qoff;
    if (!data || nbytes > ((size_t)1 << 30) - live) {
        ret = PA_ERR_INVALID;
    } else {
        if (s->qlen + nbytes > s->qcap) {
            if (s->qoff) { /* reclaim the consumed prefix before growing */
                memmove(s->q, s->q + s->qoff, live);
                s->qoff = 0;
                s->qlen = live;
            }
            if (s->qlen + nbytes > s->qcap) {
                size_t cap = (s->qlen + nbytes) * 2;
                uint8_t *p = realloc(s->q, cap);
                if (!p) ret = PA_ERR_INTERNAL;
                else { s->q = p; s->qcap = cap; }
            }
        }
        if (!ret) {
            memcpy(s->q + s->qlen, data, nbytes);
            s->qlen += nbytes;
            s->write_index += nbytes;
            pthread_cond_broadcast(&s->bcond);
        }
    }
    pthread_mutex_unlock(&s->bmu);
    if (free_cb && data) free_cb((void *)data);
    return ret;
}

static void stream_success_task(void *a, void *b, void *cc, long d) {
    pa_operation *o = a;
    pa_stream *s = cc;
    pa_stream_success_cb_t cb = (pa_stream_success_cb_t)(uintptr_t)d;
    if (o->state == PA_OPERATION_RUNNING) {
        o->state = PA_OPERATION_DONE;
        if (cb) cb(s, 1, b);
    }
    pa_operation_unref(o);
    pa_stream_unref(s);
}
static pa_operation *stream_success(pa_stream *s, pa_stream_success_cb_t cb, void *ud) {
    pa_operation *o = op_new();
    pa_stream_ref(s);
    ml_post(s->ctx->ml, stream_success_task, o, ud, s, (long)(uintptr_t)cb);
    return o;
}

EXPORT pa_operation *pa_stream_cork(pa_stream *s, int b, pa_stream_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&s->bmu);
    s->corked = b ? 1 : 0;
    if (b) s->was_playing = 0;
    pthread_cond_broadcast(&s->bcond);
    pthread_mutex_unlock(&s->bmu);
    uint8_t ck = b ? 1 : 0;
    send_msg(s, 3, &ck, 1);
    return stream_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_flush(pa_stream *s, pa_stream_success_cb_t cb, void *ud) {
    /* wmu first: a chunk the tx thread already took is either sent before the
     * FLUSH message or, seeing the new generation, dropped */
    pthread_mutex_lock(&s->wmu);
    pthread_mutex_lock(&s->bmu);
    s->qoff = s->qlen = 0;
    s->gen++;
    s->was_playing = 0;
    pthread_cond_broadcast(&s->bcond);
    pthread_mutex_unlock(&s->bmu);
    send_locked(s, 4, NULL, 0);
    pthread_mutex_unlock(&s->wmu);
    return stream_success(s, cb, ud);
}

static void fill_timing(pa_stream *s) {
    pthread_mutex_lock(&s->bmu);
    gettimeofday(&s->ti.timestamp, NULL);
    s->ti.synchronized_clocks = 1;
    s->ti.sink_usec = 60000; /* AudioTrack buffer on the app side */
    s->ti.source_usec = 0;
    s->ti.transport_usec = 0;
    s->ti.playing = !s->corked && (s->qlen != s->qoff || s->sent != s->acked);
    s->ti.write_index_corrupt = 0;
    s->ti.write_index = (int64_t)s->write_index;
    s->ti.read_index_corrupt = 0;
    s->ti.read_index = (int64_t)(s->write_index - (s->qlen - s->qoff) - (s->sent - s->acked));
    s->ti.configured_sink_usec = s->ti.sink_usec;
    s->ti.configured_source_usec = 0;
    s->ti.since_underrun = 0;
    pthread_mutex_unlock(&s->bmu);
}
EXPORT pa_operation *pa_stream_update_timing_info(pa_stream *s, pa_stream_success_cb_t cb, void *ud) {
    fill_timing(s);
    return stream_success(s, cb, ud);
}
EXPORT const pa_timing_info *pa_stream_get_timing_info(pa_stream *s) {
    fill_timing(s);
    return &s->ti;
}
EXPORT int pa_stream_get_latency(pa_stream *s, pa_usec_t *r_usec, int *negative) {
    fill_timing(s);
    uint64_t b = (uint64_t)(s->ti.write_index - s->ti.read_index);
    if (r_usec) *r_usec = pa_bytes_to_usec(b, &s->spec) + s->ti.sink_usec;
    if (negative) *negative = 0;
    return 0;
}
EXPORT int pa_stream_get_time(pa_stream *s, pa_usec_t *r_usec) {
    fill_timing(s);
    if (r_usec) *r_usec = pa_bytes_to_usec((uint64_t)s->ti.read_index, &s->spec);
    return 0;
}

/* ----------------------------------------------- sink-input volume control */

static void sub_event_task(void *a, void *b, void *cc, long d) {
    (void)b; (void)cc; (void)d;
    pa_context *c = a;
    if (c->sub_cb) c->sub_cb(c, PA_SUBSCRIPTION_EVENT_SINK_INPUT | PA_SUBSCRIPTION_EVENT_CHANGE, 1, c->sub_ud);
    pa_context_unref(c);
}
EXPORT pa_operation *pa_context_set_sink_input_volume(pa_context *c, uint32_t idx, const pa_cvolume *vol,
                                                      pa_context_success_cb_t cb, void *ud) {
    (void)idx;
    uint32_t v = pa_cvolume_avg(vol);
    c->volume = v;
    if (c->stream) send_u32(c->stream, 5, v);
    pa_context_ref(c);
    ml_post(c->ml, sub_event_task, c, NULL, NULL, 0);
    return ctx_success(c, cb, ud);
}

static void sink_input_info_task(void *a, void *b, void *cc, long d) {
    pa_operation *o = a;
    pa_context *c = cc;
    pa_sink_input_info_cb_t cb = (pa_sink_input_info_cb_t)(uintptr_t)d;
    if (o->state == PA_OPERATION_RUNNING) {
        o->state = PA_OPERATION_DONE;
        if (cb) {
            pa_sink_input_info i;
            memset(&i, 0, sizeof i);
            i.index = 1;
            i.name = "soloist";
            i.owner_module = PA_INVALID_INDEX;
            i.client = 1;
            i.sink = 0;
            if (c->stream) i.sample_spec = c->stream->spec;
            else { i.sample_spec.format = PA_SAMPLE_S16LE; i.sample_spec.rate = 44100; i.sample_spec.channels = 2; }
            pa_channel_map_init_auto(&i.channel_map, i.sample_spec.channels, PA_CHANNEL_MAP_DEFAULT);
            pa_cvolume_set(&i.volume, i.sample_spec.channels, c->volume);
            i.driver = "android-shim";
            i.corked = c->stream ? c->stream->corked : 0;
            i.has_volume = 1;
            i.volume_writable = 1;
            cb(c, &i, 0, b);
            cb(c, NULL, 1, b);
        }
    }
    pa_operation_unref(o);
    pa_context_unref(c);
}
EXPORT pa_operation *pa_context_get_sink_input_info(pa_context *c, uint32_t idx, pa_sink_input_info_cb_t cb, void *ud) {
    (void)idx;
    pa_operation *o = op_new();
    pa_context_ref(c);
    ml_post(c->ml, sink_input_info_task, o, ud, c, (long)(uintptr_t)cb);
    return o;
}

/* ------------------------------------------------------------------- utils */

/* Properties are accepted and ignored. */
EXPORT pa_proplist *pa_proplist_new(void) { return xcalloc(8); }
EXPORT void pa_proplist_free(pa_proplist *p) { free(p); }
EXPORT int pa_proplist_sets(pa_proplist *p, const char *k, const char *v) { (void)p; (void)k; (void)v; return 0; }
EXPORT const char *pa_strerror(int e) {
    switch (e) {
    case PA_OK: return "OK";
    case PA_ERR_CONNECTIONREFUSED: return "Connection refused";
    case PA_ERR_INVALID: return "Invalid argument";
    case PA_ERR_BADSTATE: return "Bad state";
    default: return "Unknown error";
    }
}
EXPORT struct timeval *pa_gettimeofday(struct timeval *tv) { gettimeofday(tv, NULL); return tv; }
EXPORT pa_usec_t pa_timeval_diff(const struct timeval *a, const struct timeval *b) {
    int64_t ua = (int64_t)a->tv_sec * 1000000 + a->tv_usec, ub = (int64_t)b->tv_sec * 1000000 + b->tv_usec;
    return (pa_usec_t)(ua > ub ? ua - ub : ub - ua);
}
static size_t sample_size(pa_sample_format_t f) {
    switch (f) {
    case PA_SAMPLE_U8: case PA_SAMPLE_ULAW: case PA_SAMPLE_ALAW: return 1;
    case PA_SAMPLE_S16LE: case PA_SAMPLE_S16BE: return 2;
    case PA_SAMPLE_S24LE: case PA_SAMPLE_S24BE: return 3;
    default: return 4;
    }
}
EXPORT size_t pa_sample_size(const pa_sample_spec *s) { return sample_size(s->format); }
EXPORT size_t pa_frame_size(const pa_sample_spec *s) { return sample_size(s->format) * s->channels; }
EXPORT size_t pa_bytes_per_second(const pa_sample_spec *s) { return pa_frame_size(s) * s->rate; }
EXPORT pa_usec_t pa_bytes_to_usec(uint64_t len, const pa_sample_spec *s) {
    size_t fs = pa_frame_size(s);
    return fs && s->rate ? (len / fs) * 1000000ull / s->rate : 0;
}
EXPORT size_t pa_usec_to_bytes(pa_usec_t t, const pa_sample_spec *s) {
    return (size_t)(t * s->rate / 1000000ull) * pa_frame_size(s);
}
EXPORT pa_cvolume *pa_cvolume_set(pa_cvolume *a, unsigned channels, pa_volume_t v) {
    if (channels > PA_CHANNELS_MAX) channels = PA_CHANNELS_MAX;
    a->channels = (uint8_t)channels;
    for (unsigned i = 0; i < channels; i++) a->values[i] = v;
    return a;
}
EXPORT pa_volume_t pa_cvolume_avg(const pa_cvolume *a) {
    if (!a || !a->channels) return PA_VOLUME_MUTED;
    uint64_t sum = 0;
    for (unsigned i = 0; i < a->channels; i++) sum += a->values[i];
    return (pa_volume_t)(sum / a->channels);
}
EXPORT pa_channel_map *pa_channel_map_init_auto(pa_channel_map *m, unsigned channels, pa_channel_map_def_t def) {
    (void)def;
    memset(m, 0, sizeof *m);
    m->channels = (uint8_t)channels;
    if (channels == 1) m->map[0] = PA_CHANNEL_POSITION_MONO;
    else if (channels >= 2) { m->map[0] = PA_CHANNEL_POSITION_FRONT_LEFT; m->map[1] = PA_CHANNEL_POSITION_FRONT_RIGHT; }
    return m;
}
EXPORT pa_channel_map *pa_channel_map_init_stereo(pa_channel_map *m) { return pa_channel_map_init_auto(m, 2, PA_CHANNEL_MAP_DEFAULT); }
EXPORT const char *pa_get_library_version(void) { return "16.1.0-android-shim"; }
