/*
 * Diagnostic launcher (bionic, built with the NDK): runs a command under ptrace and
 * reports every syscall that the Android app seccomp filter traps, answering it with
 * ENOSYS so the program keeps going. Used to find out what glibc trips over.
 */
#include <elf.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    pid_t child = fork();
    if (child == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        execv(argv[1], argv + 1);
        perror("execv");
        _exit(127);
    }
    int status, first = 1, code = 1;
    for (;;) {
        pid_t p = waitpid(-1, &status, __WALL);
        if (p < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (p == child) {
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                if (WIFSIGNALED(status)) fprintf(stderr, "[soltrace] killed by signal %d\n", WTERMSIG(status));
                break;
            }
            continue;
        }
        if (!WIFSTOPPED(status)) continue;
        int sig = WSTOPSIG(status), deliver = 0;
        if (first && p == child) {
            first = 0;
            ptrace(PTRACE_SETOPTIONS, p, 0,
                   PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_EXITKILL);
        } else if (sig == SIGSYS) {
            siginfo_t si;
            struct user_pt_regs regs;
            struct iovec iov = { &regs, sizeof regs };
            ptrace(PTRACE_GETSIGINFO, p, 0, &si);
            ptrace(PTRACE_GETREGSET, p, (void *)NT_PRSTATUS, &iov);
            fprintf(stderr, "[soltrace] tid %d: seccomp trapped syscall %d (x8=%llu) pc=%#llx -> ENOSYS\n", p,
                    si.si_syscall, (unsigned long long)regs.regs[8], (unsigned long long)regs.pc);
            regs.regs[0] = (unsigned long long)-ENOSYS;
            ptrace(PTRACE_SETREGSET, p, (void *)NT_PRSTATUS, &iov);
        } else if (sig == SIGTRAP || sig == SIGSTOP) {
            deliver = 0; /* exec / clone event stops, new-thread stops */
        } else {
            deliver = sig;
        }
        ptrace(PTRACE_CONT, p, 0, deliver);
    }
    return code;
}
