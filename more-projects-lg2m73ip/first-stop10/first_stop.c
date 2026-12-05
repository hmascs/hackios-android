/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "first_stop.h"
#include <elf.h>
#include <errno.h>
#include <linux/audit.h>
#include <stddef.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>

_Static_assert(sizeof(struct user_pt_regs) == 272, "native AArch64 regset");

static int registers(pid_t child, enum __ptrace_request op, void *data) {
    struct iovec io = { data, sizeof(struct user_pt_regs) };
    if (ptrace(op, child, (void *)(uintptr_t)NT_PRSTATUS, &io)) return -1;
    if (io.iov_len != sizeof(struct user_pt_regs)) { errno = EIO; return -1; }
    return 0;
}
int read_native_frame(pid_t child, struct user_pt_regs *out) {
    return registers(child, PTRACE_GETREGSET, out);
}
int write_native_frame(pid_t child, const struct user_pt_regs *frame) {
    struct user_pt_regs copy = *frame, actual;
    if (registers(child, PTRACE_SETREGSET, &copy) || read_native_frame(child, &actual)) return -1;
    if (memcmp(frame, &actual, sizeof(actual))) { errno = EIO; return -1; }
    return 0;
}
static int owns(uint64_t pc, const struct executable_extent *ranges, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (pc >= ranges[i].start && pc - ranges[i].start < ranges[i].bytes) return 1;
    return 0;
}
static int failure(struct first_stop *out) {
    out->kind = STOP_API_ERROR;
    out->api_errno = errno ? errno : EIO;
    return -1;
}
int observe_first_stop(pid_t child, const struct executable_extent *ranges,
                       size_t count, struct first_stop *out) {
    memset(out, 0, sizeof(*out));
    out->syscall_number = -1;
    if (child <= 0 || !ranges || !count || count > 32) { errno = EINVAL; return failure(out); }
    for (size_t i = 0; i < count; ++i)
        if (!ranges[i].bytes || ranges[i].bytes > UINT64_MAX - ranges[i].start) {
            errno = EINVAL; return failure(out);
        }
    struct __ptrace_syscall_info barrier = {0};
    long size = ptrace(PTRACE_GET_SYSCALL_INFO, child, (void *)sizeof(barrier), &barrier);
    if (size < (long)offsetof(struct __ptrace_syscall_info, entry) ||
        barrier.op != PTRACE_SYSCALL_INFO_NONE) { errno = EPROTO; return failure(out); }
    if (ptrace(PTRACE_SETOPTIONS, child, NULL,
               (void *)(uintptr_t)(PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL))) return failure(out);
    if (ptrace(PTRACE_SYSCALL, child, NULL, NULL)) return failure(out);
    pid_t waited;
    do { waited = waitpid(child, &out->wait_status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != child) return failure(out);
    if (WIFEXITED(out->wait_status) || WIFSIGNALED(out->wait_status)) {
        out->kind = STOP_EXIT; return 0;
    }
    if (!WIFSTOPPED(out->wait_status) || (unsigned)out->wait_status >> 16) {
        out->kind = STOP_WAIT_EVENT; return 0;
    }
    out->signal_number = WSTOPSIG(out->wait_status);
    if (read_native_frame(child, &out->raw)) return failure(out);
    out->pc_in_extent = owns(out->raw.pc, ranges, count);
    out->previous_word_in_extent = out->raw.pc >= 4 && owns(out->raw.pc - 4, ranges, count);
    struct iovec io = { &out->syscall_number, sizeof(out->syscall_number) };
    if (ptrace(PTRACE_GETREGSET, child, (void *)(uintptr_t)NT_ARM_SYSTEM_CALL, &io) ||
        io.iov_len != sizeof(out->syscall_number)) return failure(out);
    if (out->signal_number == (SIGTRAP | 0x80)) {
        struct __ptrace_syscall_info info = {0};
        size = ptrace(PTRACE_GET_SYSCALL_INFO, child, (void *)sizeof(info), &info);
        if (size < (long)(offsetof(struct __ptrace_syscall_info, entry) + sizeof(info.entry)) ||
            info.op != PTRACE_SYSCALL_INFO_ENTRY || info.arch != AUDIT_ARCH_AARCH64 ||
            info.instruction_pointer != out->raw.pc || info.stack_pointer != out->raw.sp) {
            errno = EPROTO; return failure(out);
        }
        out->kind = STOP_SYSCALL;
        out->linux_nr = info.entry.nr;
        memcpy(out->linux_arguments, info.entry.args, sizeof(out->linux_arguments));
    } else {
        if (ptrace(PTRACE_GETSIGINFO, child, NULL, &out->signal)) return failure(out);
        if (out->signal.si_signo != out->signal_number) { errno = EPROTO; return failure(out); }
        out->kind = STOP_SIGNAL;
    }
    return 0;
}
