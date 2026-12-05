#!/bin/sh
# Packaging-chain hook: turn a stock dyld into the TPIDRRO-rewritten image.
#
#   ./apply_dyld_patch.sh /path/dyld ./out
#
# Writes ./out/dyld.patched + ./out/patch-result.json and fails loudly if the
# expected 20 sites are not found/verified, so a packaging run can never ship
# a half-patched dyld.
set -eu
src=${1:?input dyld}
out=${2:?output dir}
mkdir -p "$out"
python3 "$(dirname "$0")/patch_dyld.py" "$src" "$out/dyld.patched" > "$out/patch-result.json"
python3 - "$out/patch-result.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d['sites'] == 20, d['sites']
assert d['verified_sites'] == 20, d['verified_sites']
assert not d['errors'], d['errors']
assert d['changes_inside_window'] and d['size_unchanged']
print('patched ok: sites=%d words=%d word_off=%#x sha256=%s'
      % (d['sites'], d['changed_words'], d['offset_word'], d['dst_sha256'][:16]))
PY
