/* SPDX-License-Identifier: MIT */
#ifndef FIRST_STOP_H
#define FIRST_STOP_H
#include <asm/ptrace.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct executable_extent { uint64_t start, bytes; };
enum stop_kind { STOP_API_ERROR, STOP_SYSCALL, STOP_SIGNAL, STOP_EXIT, STOP_WAIT_EVENT };
struct first_stop {
    enum stop_kind kind;
    int api_errno, wait_status, signal_number, syscall_number;
    struct user_pt_regs raw;
    siginfo_t signal;
    uint64_t linux_arguments[6], linux_nr;
    int pc_in_extent, previous_word_in_extent;
};
/* Caller owns an already ptrace-stopped, single-threaded child and arms its
 * bounded watchdog. No pending syscall may exist at this handoff. This routine
 * sets TRACESYSGOOD/EXITKILL, resumes exactly once, and never resumes after the
 * first wait event. Caller must kill/reap the child, including on errors.
 * Extents classify the event only: even events outside them stop execution.
 * This is not a dispatcher and never invokes host services for guest requests.
 */
int observe_first_stop(pid_t child, const struct executable_extent *ranges,
                       size_t count, struct first_stop *out);
int read_native_frame(pid_t child, struct user_pt_regs *out);
int write_native_frame(pid_t child, const struct user_pt_regs *frame);
#endif
