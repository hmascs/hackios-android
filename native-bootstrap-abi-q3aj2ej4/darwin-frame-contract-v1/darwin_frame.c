/* SPDX-License-Identifier: MIT
 * Public-contract-only Darwin ARM64 syscall frame codec.
 * This is not a syscall interceptor and never invokes a handler.
 */
#include "darwin_frame.h"
#include <limits.h>
#include <string.h>

static void set_result(struct darwin_result *result, enum darwin_result_kind kind,
                       uint64_t value0, uint64_t value1, uint32_t error)
{
    if (!result) return;
    result->kind = kind;
    result->value0 = value0;
    result->value1 = value1;
    result->darwin_errno = error;
}

enum darwin_decode_status darwin_decode_call(const struct darwin_raw_frame *frame,
                                             enum darwin_frame_domain domain,
                                             struct darwin_call *call)
{
    if (!frame || !call) return DARWIN_DECODE_BAD_ARGUMENT;

    struct darwin_call decoded;
    memset(&decoded, 0, sizeof(decoded));
    decoded.domain = domain;

    if (domain == DARWIN_DOMAIN_BSD) {
        const uint64_t selector = frame->x[16];
        if (selector == 0) {
            decoded.indirect = 1;
            decoded.number = (uint32_t)frame->x[0];
            if (frame->x[0] > UINT32_MAX) return DARWIN_DECODE_OUT_OF_RANGE;
            if (decoded.number == 0 || decoded.number >= DARWIN_BSD_TABLE_COUNT)
                return DARWIN_DECODE_OUT_OF_RANGE;
            decoded.argument_count = 8;
            for (unsigned i = 0; i < 8; ++i) decoded.arguments[i] = frame->x[i + 1];
        } else {
            if (selector > UINT32_MAX || selector >= DARWIN_BSD_TABLE_COUNT)
                return DARWIN_DECODE_OUT_OF_RANGE;
            decoded.number = (uint32_t)selector;
            decoded.argument_count = 8;
            for (unsigned i = 0; i < 8; ++i) decoded.arguments[i] = frame->x[i];
        }
    } else if (domain == DARWIN_DOMAIN_MACH) {
        const int64_t selector = (int64_t)frame->x[16];
        if (selector == INT64_MIN) return DARWIN_DECODE_OUT_OF_RANGE;
        if (selector == -3 || selector == -4) {
            decoded.domain = DARWIN_DOMAIN_CLOCK_SPECIAL;
            decoded.number = (uint32_t)(-selector);
            decoded.argument_count = 8;
            for (unsigned i = 0; i < 8; ++i) decoded.arguments[i] = frame->x[i];
        } else {
            if (selector >= 0) return DARWIN_DECODE_UNSUPPORTED_SELECTOR;
            const uint64_t number = (uint64_t)(-selector);
            if (number == 0 || number >= DARWIN_MACH_TABLE_COUNT)
                return DARWIN_DECODE_OUT_OF_RANGE;
            decoded.number = (uint32_t)number;
            decoded.argument_count = 8;
            for (unsigned i = 0; i < 8; ++i) decoded.arguments[i] = frame->x[i];
        }
    } else {
        return DARWIN_DECODE_BAD_ARGUMENT;
    }

    *call = decoded;
    return DARWIN_DECODE_OK;
}

int darwin_encode_bsd_success(struct darwin_raw_frame *frame, uint64_t value0,
                              uint64_t value1, struct darwin_result *result)
{
    if (!frame || !result) return 0;
    frame->x[0] = value0;
    frame->x[1] = value1;
    frame->pstate &= ~DARWIN_PSTATE_C;
    set_result(result, DARWIN_RESULT_BSD_SUCCESS, value0, value1, 0);
    return 1;
}

int darwin_encode_bsd_error(struct darwin_raw_frame *frame, uint32_t darwin_errno,
                            struct darwin_result *result)
{
    if (!frame || !result || darwin_errno == 0 || darwin_errno > 4095) return 0;
    frame->x[0] = darwin_errno;
    frame->x[1] = 0;
    frame->pstate |= DARWIN_PSTATE_C;
    set_result(result, DARWIN_RESULT_BSD_ERROR, darwin_errno, 0, darwin_errno);
    return 1;
}

int darwin_encode_mach_return(struct darwin_raw_frame *frame, uint32_t kern_return,
                              struct darwin_result *result)
{
    if (!frame || !result) return 0;
    frame->x[0] = kern_return;
    frame->x[1] = 0;
    frame->pstate &= ~DARWIN_PSTATE_C;
    set_result(result, DARWIN_RESULT_MACH_RETURN, kern_return, 0, 0);
    return 1;
}
