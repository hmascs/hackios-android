/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BASELINE_PROTOCOL_H
#define BASELINE_PROTOCOL_H
#include <stdint.h>
#define BASELINE_MAGIC UINT64_C(0x424153454c494e45)
/* ARM64 commpage layout v1, public XNU 8796.121.2 cpu_capabilities.h. */
#define GUEST_COMM_RO_BASE UINT64_C(0x0000000fffff4000)
#define GUEST_COMM_USER_SHIFT64 0x025u
#define GUEST_COMM_KERNEL_SHIFT 0x037u
#define GUEST_PAGE_SHIFT 14u    /* iPhone X 20F66 guest profile, not host PAGE_SIZE */
#define GUEST_PAGE_BYTES (UINT64_C(1) << GUEST_PAGE_SHIFT)
struct baseline_receipt {
    uint64_t magic, entry, sp, main_header, comm_low, stack_low, stack_high;
    uint64_t dyld_info, dyld_info_bytes, argc, envc, policy_blocks, elfcalls_initialized;
    int64_t kernfd, lifetime_fd;
    uint64_t table[11];
    uint64_t original_pidfd_lifetime_branch;
    uint64_t tsd_offset;
};
/* Owned fault report: the tracee's own SIGSEGV handler records the kernel's
 * fault classification so the tracer can classify a guest fault without
 * reading any guest instruction. */
#define BASELINE_FAULT_MAGIC UINT64_C(0x424153454c46554c) /* "BASELFL" */
struct baseline_fault {
    uint64_t magic;
    uint64_t address;
    uint64_t pc;
    uint64_t sp;
    int32_t  code;      /* siginfo si_code */
    int32_t  present;   /* ESR record found in the sigcontext */
    uint64_t esr;
    uint32_t ec;        /* ESR.EC  */
    uint32_t wnr;       /* ESR.WnR: 0 read, 1 write */
    uint64_t instruction; /* faulting instruction word, if readable */
};
extern int baseline_receipt_fd;
/* Darwin TSD base carried in ordinary host TLS; the patched dyld reads it via
 * [TPIDR_EL0 + baseline_tsd_offset()]. */
extern __thread uint64_t baseline_tsd_slot;
uint64_t baseline_tsd_offset(void);
extern int baseline_fault_fd;
int baseline_worker(int argc, char **argv, char **envp);
extern const unsigned char baseline_owned_brk[], baseline_owned_resume[];
const char *guest_sysroot(void);
#endif
