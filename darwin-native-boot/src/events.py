#!/usr/bin/env python3
"""Query a run's event log: the driver stdout is one line of concatenated JSON.

Usage:
  events.py run115-driver.stdout --from 420 --to 451 [--event guest_vm_map]
  events.py run115-driver.stdout --grep malloc

Events are printed one per line with the fields that matter for boot analysis;
the raw record stays available via --raw.
"""
import json
import re
import sys

DECODER = json.JSONDecoder()
START = re.compile(r'\{"(?:event|scope|status)"')


def records(path):
    text = open(path, 'r', errors='replace').read()
    for match in START.finditer(text):
        try:
            yield DECODER.raw_decode(text, match.start())[0]
        except ValueError:
            continue


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    path = argv[0]
    start = end = None
    names = []
    raw = False
    index = 1
    while index < len(argv):
        arg = argv[index]
        if arg == '--from':
            start = int(argv[index + 1], 0)
            index += 2
            continue
        if arg == '--to':
            end = int(argv[index + 1], 0)
            index += 2
            continue
        if arg == '--event':
            names.append(argv[index + 1])
            index += 2
            continue
        if arg == '--raw':
            raw = True
            index += 1
            continue
        print('unknown argument %r' % arg)
        return 2
    for record in records(path):
        call = record.get('call')
        if start is not None and (not isinstance(call, int) or call < start):
            continue
        if end is not None and (not isinstance(call, int) or call > end):
            continue
        if names and record.get('event') not in names:
            continue
        print(json.dumps(record) if raw else brief(record))
    return 0


def brief(record):
    event = record.get('event', '?')
    call = record.get('call', '-')
    fields = []
    for key in ('name', 'operation', 'nr', 'op', 'args', 'pc', 'sp', 'hits', 'hints',
                'size', 'flags', 'tag', 'low', 'address', 'length', 'protection',
                'value', 'result', 'linux_errno', 'darwin_errno', 'plausible',
                'at', 'name_hint'):
        if key in record:
            fields.append('%s=%s' % (key, json.dumps(record[key])[:120]))
    extra = {k: v for k, v in record.items()
             if k not in ('event', 'call') and k not in
             ('name', 'operation', 'nr', 'op', 'args', 'pc', 'sp', 'hits', 'hints',
              'size', 'flags', 'tag', 'low', 'address', 'length', 'protection',
              'value', 'result', 'linux_errno', 'darwin_errno', 'plausible',
              'at', 'name_hint')}
    if extra:
        fields.append(json.dumps(extra)[:160])
    return '%-6s %-5s %s' % (call, event, ' '.join(fields))


if __name__ == '__main__':
    raise SystemExit(main(sys.argv[1:]))
