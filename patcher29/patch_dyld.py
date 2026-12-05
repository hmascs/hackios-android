#!/usr/bin/env python3
"""Static patcher: rewrite every `mrs xN, TPIDRRO_EL0` in a dyld image into a
branch to a generated stub that reads the Darwin TSD base out of host TLS.

Layout of each stub (24 bytes), placed in the trailing __TEXT zero padding:

    bti c                     ; harmless NOP for direct branch, allows indirect
    adrp x2, cave_page        ; page holding the runtime offset word
    ldr  x2, [x2, #off]       ; host TLS offset of the per-thread Darwin slot
    mrs  x1, tpidr_el0        ; this thread's host TLS base
    ldr  xN, [x1, x2]         ; -> Darwin TSD base for this thread
    b    site+4               ; resume the original straight-line code

The offset word starts as 0 and MUST be filled by the loader before dyld runs
(it is the only runtime-dependent value). Nothing outside __TEXT changes.

Verification performed here (independent decode, not re-encoding):
  * sites found == expected, and become `b` with in-range target
  * every stub entry decodes to bti c / adrp / ldr / mrs / ldr / b
  * adrp page and ldr offset actually resolve to the offset word
  * b target actually resolves to the original site+4
  * file length and all bytes outside the patched windows are unchanged
"""
import hashlib
import json
import struct
import sys

MRS_RO = 0xD53BD060          # mrs xN, TPIDRRO_EL0 (| N)
MRS_TLS = 0xD53BD040 | 1     # mrs x1, tpidr_el0
BTI_C = 0xD503245F
LDR_X_REG = 0xF8626800       # ldr xN, [x1, x2] LSL (Rm=2 option=011)
LDR_X_UOFF = 0xF9400000      # ldr xN, [x2, #imm12*8]
TEXT = 0x80000

CALLER = sys.argv[3] if len(sys.argv) > 3 else 'unknown'


def w(buf, o):
    return struct.unpack_from('<I', buf, o)[0]


def find_sites(buf):
    return [(o, w(buf, o) & 31) for o in range(0, TEXT - 3, 4)
            if (w(buf, o) & 0xFFFFFFE0) == MRS_RO]


def find_cave(buf, need):
    """Longest run of zero words in __TEXT tail, 16-byte aligned start."""
    best = (0, None)
    run, start = 0, 0
    for o in range(0, TEXT - 3, 4):
        if w(buf, o) == 0:
            if run == 0:
                start = o
            run += 4
            if run > best[0]:
                best = (run, start)
        else:
            run = 0
    if best[0] < need:
        raise SystemExit('cave too small: %d < %d' % best)
    start = (best[1] + 15) & ~15
    if start + need > TEXT:
        raise SystemExit('cave alignment overruns __TEXT')
    return start


def enc_adrp(rd, pc, target):
    delta = (target & ~0xFFF) - (pc & ~0xFFF)
    imm = delta >> 12
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd


def enc_ldr_uoff(rt, rn, byte_off):
    return LDR_X_UOFF | ((byte_off // 8) << 10) | (rn << 5) | rt


def enc_b(pc, target):
    delta = target - pc
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise SystemExit('branch out of range %#x -> %#x' % (pc, target))
    return 0x14000000 | ((delta >> 2) & 0x03FFFFFF)


def build_stub(pc, rt, word_addr, back):
    if rt in (1, 2):
        raise SystemExit('stub preserves x1/x2; site may not target them')
    page = word_addr & ~0xFFF
    return [
        BTI_C,                             # 0
        0xA9BF0BE1,                        # 4  stp x1, x2, [sp, #-16]!
        enc_adrp(2, pc + 8, page),         # 8
        enc_ldr_uoff(2, 2, word_addr - page),  # 12
        MRS_TLS,                           # 16
        LDR_X_REG | (1 << 5) | rt,          # 20
        0xA8C10BE1,                        # 24 ldp x1, x2, [sp], #16
        enc_b(pc + 28, back),              # 28
    ]


def verify(buf, sites, stub_base, word_addr, stub_len):
    ok, errs = [], []
    for i, (site, rt) in enumerate(sites):
        spc = stub_base + i * stub_len
        if (w(buf, site) & 0xFC000000) != 0x14000000:
            errs.append('site %#x not b: %#x' % (site, w(buf, site)))
            continue
        imm = (w(buf, site) & 0x03FFFFFF) << 2
        if imm & (1 << 27):
            imm -= 1 << 28
        tgt = site + imm
        if tgt != spc:
            errs.append('site %#x -> %#x want %#x' % (site, tgt, spc))
        if w(buf, spc) != BTI_C:
            errs.append('stub %#x no bti c: %#x' % (spc, w(buf, spc)))
            continue
        if w(buf, spc + 4) != 0xA9BF0BE1:
            errs.append('stub %#x no stp' % spc)
        a = w(buf, spc + 8)
        if (a & 0x9F000000) != 0x90000000:
            errs.append('stub %#x adrp?%#x' % (spc, a))
            continue
        immlo = (a >> 29) & 3
        immhi = (a >> 5) & 0x7FFFF
        imm = (immhi << 2) | immlo
        if imm & (1 << 20):
            imm -= 1 << 21
        apage = ((spc + 8) & ~0xFFF) + (imm << 12)
        if apage != (word_addr & ~0xFFF):
            errs.append('stub %#x adrp -> %#x' % (spc, apage))
        l = w(buf, spc + 12)
        if (l & 0xFFC00000) != LDR_X_UOFF:
            errs.append('stub %#x ldr?%#x' % (spc, l))
            continue
        aoff = apage + ((l >> 10) & 0xFFF) * 8
        if aoff != word_addr:
            errs.append('stub %#x ldr -> %#x want %#x' % (spc, aoff, word_addr))
        if w(buf, spc + 16) != MRS_TLS:
            errs.append('stub %#x mrs tls?%#x' % (spc, w(buf, spc + 16)))
        if (w(buf, spc + 20) & 0xFFFFFC00) != LDR_X_REG or (w(buf, spc + 20) & 31) != rt:
            errs.append('stub %#x ldr slot?%#x' % (spc, w(buf, spc + 20)))
        if w(buf, spc + 24) != 0xA8C10BE1:
            errs.append('stub %#x no ldp' % spc)
        b = w(buf, spc + 28)
        if (b & 0xFC000000) != 0x14000000:
            errs.append('stub %#x no b back' % spc)
            continue
        imm = (b & 0x03FFFFFF) << 2
        if imm & (1 << 27):
            imm -= 1 << 28
        back = spc + 28 + imm
        if back != site + 4:
            errs.append('stub %#x back -> %#x want %#x' % (spc, back, site + 4))
        ok.append(site)
    return ok, errs


def main(src, dst):
    raw = open(src, 'rb').read()
    buf = bytearray(raw)
    sites = find_sites(buf)
    if len(sites) != 20:
        raise SystemExit('expected 20 sites, found %d' % len(sites))
    stub_len = 32
    need = 32 + len(sites) * stub_len + 8
    cave = find_cave(buf, need)
    word_addr = cave              # runtime offset word (8 bytes)
    stub_base = cave + 32         # keep stubs 16-byte aligned
    for i, (site, rt) in enumerate(sites):
        spc = stub_base + i * stub_len
        for k, word in enumerate(build_stub(spc, rt, word_addr, site + 4)):
            struct.pack_into('<I', buf, spc + 4 * k, word)
        struct.pack_into('<I', buf, site, enc_b(site, spc))
    ok, errs = verify(buf, sites, stub_base, word_addr, stub_len)
    changed = [o for o in range(0, len(raw), 4) if raw[o:o + 4] != bytes(buf[o:o + 4])]
    in_window = all(
        any(abs(o - s) < 4 for s, _ in sites) or (cave <= o < cave + need)
        for o in changed)
    open(dst, 'wb').write(bytes(buf))
    res = {
        'caller': CALLER,
        'src': src, 'dst': dst,
        'src_sha256': hashlib.sha256(raw).hexdigest(),
        'dst_sha256': hashlib.sha256(bytes(buf)).hexdigest(),
        'src_size': len(raw), 'dst_size': len(buf),
        'sites': len(sites),
        'site_offsets': [s for s, _ in sites],
        'stub_base': stub_base, 'offset_word': word_addr,
        'cave': cave, 'cave_window': need,
        'verified_sites': len(ok), 'errors': errs,
        'changed_words': len(changed), 'changes_inside_window': in_window,
        'size_unchanged': len(raw) == len(buf),
        'offsets_to_fill_at_load': {'offset_word': word_addr, 'width': 8},
    }
    print(json.dumps(res, indent=1))
    return 0 if (not errs and in_window and len(ok) == 20) else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1], sys.argv[2]))
