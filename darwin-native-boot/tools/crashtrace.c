/* Minimal tracer: follow fork/exec, report the first fatal signal with
 * registers and the owning mapping. Diagnostic only. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <elf.h>
#include <unistd.h>

static void report(pid_t tid, int sig) {
    struct user_pt_regs { unsigned long x[31], sp, pc, pstate; } r;
    struct iovec io = { &r, sizeof r };
    siginfo_t si;
    if (ptrace(PTRACE_GETREGSET, tid, (void *)NT_PRSTATUS, &io)) return;
    int have_si = !ptrace(PTRACE_GETSIGINFO, tid, 0, &si);
    printf("{\"event\":\"guest_fatal\",\"tid\":%d,\"signal\":%d,\"pc\":%llu,\"sp\":%llu,"
           "\"lr\":%llu,\"x0\":%llu,\"x1\":%llu,\"x8\":%llu,\"x16\":%llu,\"fault\":%llu}\n",
           (int)tid, sig, (unsigned long long)r.pc, (unsigned long long)r.sp,
           (unsigned long long)r.x[30], (unsigned long long)r.x[0],
           (unsigned long long)r.x[1], (unsigned long long)r.x[8],
           (unsigned long long)r.x[16],
           have_si ? (unsigned long long)(unsigned long)si.si_addr : 0ULL);
    char path[64]; snprintf(path, sizeof path, "/proc/%d/maps", (int)tid);
    FILE *all = fopen(path, "r");
    if (all) {
        char line[512]; int shown = 0;
        while (fgets(line, sizeof line, all)) {
            unsigned long lo = 0, hi = 0, off = 0;
            if (sscanf(line, "%lx-%lx %*s %lx", &lo, &hi, &off) != 3) continue;
            if (r.pc >= lo && r.pc < hi) { printf("{\"map_pc\":\"%s\"}", line); shown++; }
            else if (r.x[30] >= lo && r.x[30] < hi) { printf("{\"map_lr\":\"%s\"}", line); shown++; }
        }
        fclose(all);
    }
    FILE *m = fopen(path, "r");
    if (m) {
        char line[512];
        while (fgets(line, sizeof line, m)) {
            unsigned long lo, hi;
            if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && r.pc >= lo && r.pc < hi)
                printf("{\"event\":\"guest_fatal_map\",\"line\":\"%s\"}", line);
        }
        fclose(m);
    }
    printf("{\"event\":\"guest_fatal_stack\",\"words\":[");
    for (int i = 0; i < 24; ++i) {
        errno = 0;
        long w = ptrace(PTRACE_PEEKDATA, tid, (void *)(r.sp + i * 8), 0);
        printf("%s%lld", i ? "," : "", errno ? -1L : (long long)w);
    }
    printf("]}\n");
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    pid_t child = fork();
    if (child == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0)) _exit(127);
        raise(SIGSTOP);
        execvp(argv[1], argv + 1);
        _exit(127);
    }
    int status = 0;
    waitpid(child, &status, 0);
    ptrace(PTRACE_SETOPTIONS, child, 0,
           (void *)(PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
                    PTRACE_O_TRACEEXEC | PTRACE_O_EXITKILL));
    ptrace(PTRACE_CONT, child, 0, 0);
    for (;;) {
        pid_t tid = waitpid(-1, &status, __WALL);
        if (tid < 0) break;
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (tid == child) printf("{\"event\":\"leader_exit\",\"signaled\":%d}\n",
                                     WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            continue;
        }
        int sig = WSTOPSIG(status);
        if (status >> 16) { ptrace(PTRACE_CONT, tid, 0, 0); continue; }
        if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGABRT ||
            sig == SIGTRAP) {
            if (sig != SIGTRAP) report(tid, sig);
            if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL) {
                ptrace(PTRACE_CONT, tid, 0, 0);
                continue;
            }
        }
        ptrace(PTRACE_CONT, tid, 0, (void *)(long)sig);
    }
    return 0;
}
