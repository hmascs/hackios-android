/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_PTRACE_BRIDGE_H
#define NATIVE_PTRACE_BRIDGE_H
#include <asm/ptrace.h>
#include "darwin_frame.h"

/* Call only after the tracer authenticates its own completed skip and signal
 * delivery stop. Entry/exit x7 is a Linux marker, not a guest argument.
 * The caller owns signal policy and dispatch; this module never resumes a task.
 */
int darwin_ptrace_recover(const struct user_pt_regs *entry,
                         const struct user_pt_regs *signal_frame,
                         struct darwin_raw_frame *frame);
int darwin_ptrace_commit(const struct darwin_raw_frame *frame,
                        struct user_pt_regs *registers);
#endif
