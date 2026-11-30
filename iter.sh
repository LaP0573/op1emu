#!/bin/sh
# iter.sh [seconds]: rebuild the disk, boot, and show where the boot stopped (for filling in stand-in content)
cd "$(dirname "$0")"
/opt/homebrew/bin/python3.12 -I tools/make_disk.py > /dev/null || exit 1
./run.sh ${1:-60} --max ${2:-4000000000} --json-keys > /dev/null 2>&1
head -2 out/stderr.txt | tail -1
grep "^json:" out/emu.log | awk '{print $3}' | tail -${3:-15} | tr '\n' ' '; echo
grep -v "bitmapfont\|callstack\|knobs not found\|failed to load settings for knob\|Invalid synth\|Invalid drum\|validation failed\|database group .* not found\|instr_types\|chain reconcile" out/stdout.txt | tail -${4:-8} | cut -c1-200
grep -A1 "^task main" out/stderr.txt | tail -1
