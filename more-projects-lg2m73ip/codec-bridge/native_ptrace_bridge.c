/* SPDX-License-Identifier: MIT
 * Public Linux AArch64 ptrace GPR layout and the existing MIT Darwin codec.
 * No guest instructions, host policy, FP state or thread-pointer registers.
 */
#include "native_ptrace_bridge.h"
#include <string.h>

_Static_assert(sizeof(struct user_pt_regs) == 272, "AArch64 GPR regset");

int darwin_ptrace_recover(const struct user_pt_regs *entry,
                         const struct user_pt_regs *signal_frame,
                         struct darwin_raw_frame *frame)
{
    if (!entry || !signal_frame || !frame || entry->pc != signal_frame->pc ||
        entry->sp != signal_frame->sp) return 0;
    /* A skipped syscall may alter result registers. Other original arguments
     * must still agree; x7 is recovered only at signal delivery, after Linux
     * restores the value hidden by its syscall-stop direction marker.
     */
    for (unsigned i = 2; i < 31; ++i)
        if (i != 7 && entry->regs[i] != signal_frame->regs[i]) return 0;
    struct darwin_raw_frame recovered;
    memcpy(recovered.x, entry->regs, sizeof(recovered.x));
    recovered.x[7] = signal_frame->regs[7];
    recovered.sp = entry->sp;
    recovered.pc = entry->pc;
    recovered.pstate = entry->pstate;
    *frame = recovered;
    return 1;
}

int darwin_ptrace_commit(const struct darwin_raw_frame *frame,
                        struct user_pt_regs *registers)
{
    if (!frame || !registers) return 0;
    memcpy(registers->regs, frame->x, sizeof(frame->x));
    registers->sp = frame->sp;
    registers->pc = frame->pc;
    registers->pstate = frame->pstate;
    return 1;
}
