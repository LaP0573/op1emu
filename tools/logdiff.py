"""logdiff.py <emulated boot.log> <unit log>: the emulated boot's log lines against the unit's, in order.

Lines are compared without their time stamp. Each unit line is marked:
  =  the emulator wrote the same line
  ~  the same tag and line number, other text (numbers, versions, addresses)
  -  the emulator did not write it (yet)
and the emulator's lines the unit does not have follow with '+'. Only the unit's lines up to the last one the
emulator matched are listed in full; the rest are counted.
"""
import re, sys, difflib

def norm(line):
    m = re.match(r'\s*\d+\.\d+\.\d+: (.*)$', line.rstrip('\n'))
    return m.group(1) if m else None

def key(text):
    m = re.match(r'([IWE?D]) (\S+?)\[(\d+)\]', text)
    return m.groups() if m else text[:40]

emu = [n for n in map(norm, open(sys.argv[1], errors='replace')) if n]
unit = [n for n in map(norm, open(sys.argv[2], errors='replace')) if n]
sm = difflib.SequenceMatcher(None, [key(x) for x in unit], [key(x) for x in emu], autojunk=False)
out, last, counts = [], 0, {'=': 0, '~': 0, '-': 0, '+': 0}
for op, a0, a1, b0, b1 in sm.get_opcodes():
    if op == 'equal':
        for i, j in zip(range(a0, a1), range(b0, b1)):
            mark = '=' if unit[i] == emu[j] else '~'
            counts[mark] += 1
            out.append('%s %s' % (mark, unit[i]) + ('' if mark == '=' else '\n      emu: %s' % emu[j]))
            last = len(out)
    else:
        for i in range(a0, a1):
            counts['-'] += 1
            out.append('- %s' % unit[i])
        for j in range(b0, b1):
            counts['+'] += 1
            out.append('+ %s' % emu[j])
            last = len(out)
print('\n'.join(out[:last]))
rest = [l for l in out[last:] if l.startswith('-')]
print('\n... %d more lines of the unit\'s log after the last one the emulator reached' % len(rest))
print('summary: %d same, %d same place other text, %d only on the unit, %d only in the emulator' %
      (counts['='], counts['~'], counts['-'], counts['+']))
