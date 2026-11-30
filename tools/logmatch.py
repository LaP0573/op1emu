"""logmatch.py <emulated log> <unit log> [stop text]: each line of the unit's log (up to the first line holding the
stop text, if given) against the emulated log, order aside: '=' the same text is in the emulated log, '~' a line of
the same level, tag and line number is there with other text (the closest one is shown), '-' none. Time stamps
are left out. Then the counts."""
import re, sys, difflib

def norm(line):
    m = re.match(r'\s*\d+\.\d+\.\d+: (.*)$', line.rstrip('\n'))
    return m.group(1) if m else None

def key(text):
    m = re.match(r'([IWE?D]) (\S+?)\[(\d+)\]', text)
    return m.groups() if m else text[:40]

def lines(path, stop):
    out = []
    for raw in open(path, errors='replace'):
        n = norm(raw)
        if n is None:
            continue
        out.append(n)
        if stop and stop in n:
            break
    return out

stop = sys.argv[3] if len(sys.argv) > 3 else None
emu, unit = lines(sys.argv[1], stop), lines(sys.argv[2], stop)
emu_set = set(emu)
by_key = {}
for e in emu:
    by_key.setdefault(key(e), []).append(e)
counts = {'=': 0, '~': 0, '-': 0}
for u in unit:
    if u in emu_set:
        mark, extra = '=', ''
    elif key(u) in by_key:
        best = max(by_key[key(u)], key=lambda e: difflib.SequenceMatcher(None, u, e).ratio())
        mark, extra = '~', '\n      emu: ' + best
    else:
        mark, extra = '-', ''
    counts[mark] += 1
    print(mark, u + extra)
print('\nsummary: %d of the unit\'s lines: %d the same, %d same place other text, %d not in the emulated log'
      % (len(unit), counts['='], counts['~'], counts['-']))
