/* SPDX-License-Identifier: MIT
 * Tests are derived from the public ARM64 register and Darwin return contracts.
 * They exercise only the pure codec; no SVC, ptrace, seccomp, or external input.
 */
#include "darwin_frame.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static void check(const char *name, int ok)
{
    ++checks;
    if (!ok) {
        fprintf(stderr, "failed: %s\n", name);
        _Exit(1);
    }
}
static struct darwin_raw_frame baseline(void)
{
    struct darwin_raw_frame frame;
    memset(&frame, 0, sizeof(frame));
    for (unsigned i = 0; i < 31; ++i) frame.x[i] = UINT64_C(0x1000) + i;
    frame.sp = UINT64_C(0x8000);
    frame.pc = UINT64_C(0x9000);
    frame.pstate = UINT64_C(0x80000000) | UINT64_C(0x40000000);
    return frame;
}
static void test_direct_and_indirect(void)
{
    struct darwin_raw_frame frame = baseline();
    struct darwin_call call;
    frame.x[16] = 20;
    check("bsd direct accepted", darwin_decode_call(&frame, DARWIN_DOMAIN_BSD, &call) == DARWIN_DECODE_OK);
    check("bsd direct number", call.number == 20 && call.argument_count == 8 && !call.indirect);
    for (unsigned i = 0; i < 8; ++i) check("bsd direct argument", call.arguments[i] == frame.x[i]);

    frame = baseline();
    frame.x[16] = 0;
    frame.x[0] = 20;
    for (unsigned i = 1; i <= 8; ++i) frame.x[i] = UINT64_C(0x5000) + i;
    check("bsd indirect accepted", darwin_decode_call(&frame, DARWIN_DOMAIN_BSD, &call) == DARWIN_DECODE_OK);
    check("bsd indirect shape", call.number == 20 && call.argument_count == 8 && call.indirect);
    for (unsigned i = 0; i < 8; ++i) check("bsd indirect preserves x8 argument", call.arguments[i] == frame.x[i + 1]);
}
static void test_boundaries(void)
{
    struct darwin_raw_frame frame = baseline();
    struct darwin_call call;
    frame.x[16] = DARWIN_BSD_TABLE_COUNT;
    check("bsd upper bound rejected", darwin_decode_call(&frame, DARWIN_DOMAIN_BSD, &call) == DARWIN_DECODE_OUT_OF_RANGE);
    frame.x[16] = 0;
    frame.x[0] = DARWIN_BSD_TABLE_COUNT;
    check("bsd indirect upper bound rejected", darwin_decode_call(&frame, DARWIN_DOMAIN_BSD, &call) == DARWIN_DECODE_OUT_OF_RANGE);
    frame = baseline();
    frame.x[16] = UINT64_C(1) << 63;
    check("mach negative min rejected", darwin_decode_call(&frame, DARWIN_DOMAIN_MACH, &call) == DARWIN_DECODE_OUT_OF_RANGE);
    frame.x[16] = (uint64_t)-128;
    check("mach table upper bound rejected", darwin_decode_call(&frame, DARWIN_DOMAIN_MACH, &call) == DARWIN_DECODE_OUT_OF_RANGE);
    frame.x[16] = (uint64_t)-31;
    check("mach negative trap accepted", darwin_decode_call(&frame, DARWIN_DOMAIN_MACH, &call) == DARWIN_DECODE_OK);
    check("mach trap number and args", call.number == 31 && call.argument_count == 8 && !call.indirect);
    frame.x[16] = 31;
    check("mach positive selector rejected", darwin_decode_call(&frame, DARWIN_DOMAIN_MACH, &call) == DARWIN_DECODE_UNSUPPORTED_SELECTOR);
    frame.x[16] = (uint64_t)-3;
    check("clock special separated", darwin_decode_call(&frame, DARWIN_DOMAIN_MACH, &call) == DARWIN_DECODE_OK
          && call.domain == DARWIN_DOMAIN_CLOCK_SPECIAL && call.number == 3);
}
static void test_returns(void)
{
    struct darwin_raw_frame frame = baseline();
    const uint64_t original_pstate = frame.pstate;
    struct darwin_result result;
    check("bsd success encodes", darwin_encode_bsd_success(&frame, 111, 222, &result));
    check("bsd success values", frame.x[0] == 111 && frame.x[1] == 222);
    check("bsd success clears carry only", frame.pstate == (original_pstate & ~DARWIN_PSTATE_C));
    check("bsd success result", result.kind == DARWIN_RESULT_BSD_SUCCESS && result.value0 == 111 && result.value1 == 222);
    check("bsd error encodes", darwin_encode_bsd_error(&frame, 35, &result));
    check("bsd error values", frame.x[0] == 35 && frame.x[1] == 0 && (frame.pstate & DARWIN_PSTATE_C));
    check("bsd error result", result.kind == DARWIN_RESULT_BSD_ERROR && result.darwin_errno == 35);
    check("zero errno rejected", !darwin_encode_bsd_error(&frame, 0, &result));
    check("oversize errno rejected", !darwin_encode_bsd_error(&frame, 4096, &result));
    check("mach result encodes", darwin_encode_mach_return(&frame, 0x10000002, &result));
    check("mach result nonerrno", frame.x[0] == 0x10000002 && result.kind == DARWIN_RESULT_MACH_RETURN
          && result.darwin_errno == 0 && !(frame.pstate & DARWIN_PSTATE_C));
}
int main(void)
{
    test_direct_and_indirect();
    test_boundaries();
    test_returns();
    printf("{\"status\":\"darwin_frame_contract_pass\",\"checks\":%u,\"handler_calls\":0,\"svc_calls\":0}\n", checks);
    return 0;
}
