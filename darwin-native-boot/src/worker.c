/* SPDX-License-Identifier: GPL-3.0-or-later
 * Instrument existing Darling input, never claim an iOS ABI implementation.
 * Upstream source remains external/unmodified; all loader edits are made in
 * the generated trial include.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "protocol.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include <asm/sigcontext.h>
#include <signal.h>
#include <ucontext.h>
struct load_results;
static void baseline_emit_receipt(struct load_results *lr);
static void baseline_block_trace_policy(void);
static uintptr_t baseline_guest_stack_top(void);
#define main baseline_original_main
#include "mldr-observed.inc"
#undef main

int baseline_receipt_fd = -1;
int baseline_fault_fd = -1;
__thread uint64_t baseline_tsd_slot;
uint64_t baseline_tsd_offset(void) {
    uint64_t tpidr;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
    return (uint64_t)((uintptr_t)&baseline_tsd_slot - (uintptr_t)tpidr);
}
static unsigned policy_blocks;

/* Owned SIGSEGV recorder. Installed in our own process before the handoff so a
 * guest fault reaches a real signal frame; the kernel's ESR there classifies the
 * access as read or write. No guest instruction is read or modified, and the
 * record is written before the process dies with the same signal semantics
 * (exit status 128+SIGSEGV). */
static void baseline_fault_handler(int sig, siginfo_t *info, void *context)
{
    ucontext_t *uc = (ucontext_t *)context;
    struct baseline_fault r;
    memset(&r, 0, sizeof r);
    r.magic = BASELINE_FAULT_MAGIC;
    r.address = (uint64_t)(uintptr_t)info->si_addr;
    r.code = info->si_code;
    r.pc = uc ? (uint64_t)uc->uc_mcontext.pc : 0;
    r.sp = uc ? (uint64_t)uc->uc_mcontext.sp : 0;
    r.ec = 0xffffffffu;
    r.wnr = 0xffffffffu;
    if (uc) {
        unsigned char *reserved = (unsigned char *)&uc->uc_mcontext.__reserved;
        size_t off = 0;
        while (off + sizeof(struct _aarch64_ctx) <= sizeof(uc->uc_mcontext.__reserved)) {
            struct _aarch64_ctx *h = (struct _aarch64_ctx *)(reserved + off);
            if (h->magic == 0) break;
            if (h->magic == ESR_MAGIC && h->size >= sizeof(struct esr_context)) {
                struct esr_context *e = (struct esr_context *)h;
                r.present = 1;
                r.esr = (uint64_t)e->esr;
                r.ec = (uint32_t)((e->esr >> 26) & 0x3fu);
                r.wnr = (uint32_t)((e->esr >> 6) & 1u);
                break;
            }
            if (h->size < sizeof(struct _aarch64_ctx)) break;
            off += h->size;
        }
    }
    if (baseline_fault_fd >= 0) {
        ssize_t written;
        do { written = write(baseline_fault_fd, &r, sizeof r); } while (written < 0 && errno == EINTR);
    }
    _exit(128 + (sig == SIGBUS ? SIGBUS : SIGSEGV));
}
static int baseline_install_fault_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = baseline_fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    if (sigemptyset(&sa.sa_mask)) return -1;
    return sigaction(SIGSEGV, &sa, NULL);
}
static void baseline_block_trace_policy(void) {
    /* No PR_SET_PTRACER_ANY or alternative policy write is attempted. The
     * original ignored this call's return; parent-child tracing suffices. */
    ++policy_blocks;
    errno = EINVAL;
}
static uintptr_t baseline_guest_stack_top(void) {
    void *const wanted=(void *)(uintptr_t)GUEST_COMM_RO_BASE;
    unsigned char *page=mmap(wanted,GUEST_PAGE_BYTES,PROT_READ|PROT_WRITE,
        MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    if (page==MAP_FAILED) {
        perror("guest read-only commpage mmap");
        _exit(86);
    }
    if (page!=wanted) {
        munmap(page,GUEST_PAGE_BYTES);
        _exit(86);
    }
    page[GUEST_COMM_USER_SHIFT64]=GUEST_PAGE_SHIFT;
    page[GUEST_COMM_KERNEL_SHIFT]=GUEST_PAGE_SHIFT;
    if (mprotect(page,GUEST_PAGE_BYTES,PROT_READ)) {
        perror("guest read-only commpage mprotect");
        _exit(86);
    }
    /* The former stack crossed the layout-v1 commpage address. */
    return (uintptr_t)wanted;
}
static void baseline_emit_receipt(struct load_results *lr) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_STACK,&limit)) _exit(80);
    uint64_t bytes=PAGE_SIZE*16;
    if (limit.rlim_cur!=RLIM_INFINITY && limit.rlim_cur<bytes) bytes=limit.rlim_cur;
    uint64_t high=GUEST_COMM_RO_BASE;
    struct baseline_receipt r={0};
    r.magic=BASELINE_MAGIC;
    r.entry=lr->entry_point; r.sp=lr->stack_top; r.main_header=lr->mh;
    r.comm_low=commpage_address(true); r.stack_low=high-bytes; r.stack_high=high;
    r.dyld_info=lr->dyld_all_image_location; r.dyld_info_bytes=lr->dyld_all_image_size;
    r.argc=lr->argc; r.envc=lr->envc; r.kernfd=lr->kernfd; r.lifetime_fd=lr->lifetime_pipe;
    r.policy_blocks=policy_blocks;
    r.original_pidfd_lifetime_branch=is_kernel_at_least(5,3);
    r.tsd_offset=baseline_tsd_offset();
    r.elfcalls_initialized=_elfcalls.malloc==malloc && _elfcalls.free==free &&
        _elfcalls.exit==exit && _elfcalls.dlopen && _elfcalls.dserver_per_thread_socket &&
        _elfcalls.dserver_get_process_lifetime_pipe && _elfcalls.darling_thread_create;
    if (r.argc!=1 || r.envc!=1 || bytes<sizeof(r.table) || r.sp<r.stack_low ||
        r.sp>high-sizeof(r.table) || baseline_receipt_fd<0) _exit(81);
    memcpy(r.table,(const void *)(uintptr_t)r.sp,sizeof(r.table));
    ssize_t written;
    do { written=write(baseline_receipt_fd,&r,sizeof(r)); } while(written<0 && errno==EINTR);
    if (written!=(ssize_t)sizeof(r)) _exit(82);
}
static char g_sysroot[PATH_MAX];
/* The guest path root this run was staged in, derived from argv[1]
 * (<sysroot>/sbin/launchd.ios). Used to resolve guest absolute paths. */
const char *guest_sysroot(void) { return g_sysroot; }

int baseline_worker(int argc,char **argv,char **envp) {
    if (argc>1 && argv[1] && argv[1][0]=='/') {
        if ((size_t)snprintf(g_sysroot,sizeof g_sysroot,"%s",argv[1])<sizeof g_sysroot) {
            char *a=strrchr(g_sysroot,'/'); if (a) *a=0;   /* drop file */
            char *b=strrchr(g_sysroot,'/'); if (b) *b=0;   /* drop sbin */
        }
    }
    printf("{\"event\":\"guest_sysroot\",\"path\":\"%s\"}\n",g_sysroot);
    /* Bound only this child to a legacy kernfd formatter's supported FD range.
     * Keep original stack packing, real initializers and RPCs unchanged. */
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE,&limit)) return 83;
    if (limit.rlim_cur>1024) {
        limit.rlim_cur=1024;
        if (setrlimit(RLIMIT_NOFILE,&limit)) return 84;
    }
    if (baseline_install_fault_handler()) return 85;
    return baseline_original_main(argc,argv,envp);
}
