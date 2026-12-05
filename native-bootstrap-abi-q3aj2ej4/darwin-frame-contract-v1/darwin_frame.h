/* SPDX-License-Identifier: MIT
 * Own public-contract Darwin ARM64 syscall-frame adapter.
 *
 * This is deliberately a pure frame codec. It does not install a signal filter,
 * ptrace another process, issue SVC, or call any Apple or Darling handler.
 * Contract inputs are the public ARM64 register conventions: BSD selector in
 * x16 (or x0 for the syscall indirection form), Mach negative selector in x16,
 * arguments in x0..x7, and Darwin's carry/error result convention.
 */
#ifndef DARWIN_FRAME_H
#define DARWIN_FRAME_H

#include <stdint.h>

#define DARWIN_BSD_TABLE_COUNT 600u
#define DARWIN_MACH_TABLE_COUNT 128u
#define DARWIN_PSTATE_C (UINT64_C(1) << 29)

struct darwin_raw_frame {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};

enum darwin_frame_domain {
    DARWIN_DOMAIN_BSD = 1,
    DARWIN_DOMAIN_MACH = 2,
    DARWIN_DOMAIN_CLOCK_SPECIAL = 3
};

enum darwin_decode_status {
    DARWIN_DECODE_OK = 0,
    DARWIN_DECODE_BAD_ARGUMENT = 1,
    DARWIN_DECODE_UNSUPPORTED_SELECTOR = 2,
    DARWIN_DECODE_OUT_OF_RANGE = 3,
    DARWIN_DECODE_INDIRECT_UNSUPPORTED = 4
};

struct darwin_call {
    enum darwin_frame_domain domain;
    uint32_t number;
    uint32_t argument_count;
    uint64_t arguments[8];
    uint8_t indirect;
};

enum darwin_result_kind {
    DARWIN_RESULT_BSD_SUCCESS = 1,
    DARWIN_RESULT_BSD_ERROR = 2,
    DARWIN_RESULT_MACH_RETURN = 3
};

struct darwin_result {
    enum darwin_result_kind kind;
    uint64_t value0;
    uint64_t value1;
    uint32_t darwin_errno;
};

enum darwin_decode_status darwin_decode_call(const struct darwin_raw_frame *frame,
                                             enum darwin_frame_domain domain,
                                             struct darwin_call *call);
int darwin_encode_bsd_success(struct darwin_raw_frame *frame, uint64_t value0,
                               uint64_t value1, struct darwin_result *result);
int darwin_encode_bsd_error(struct darwin_raw_frame *frame, uint32_t darwin_errno,
                            struct darwin_result *result);
int darwin_encode_mach_return(struct darwin_raw_frame *frame, uint32_t kern_return,
                              struct darwin_result *result);

#endif
