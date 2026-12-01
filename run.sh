#!/bin/sh
# run.sh [seconds] [emulator options...]: boot the unit's image with a time limit; output in out/.
# Every run starts from a fresh copy of disk/ (out/disk), so runs are repeatable; what the firmware writes
# (its own log files, tapes, settings) stays in out/disk for reading afterwards.
cd "$(dirname "$0")"
S=${1:-30}; [ $# -gt 0 ] && shift; mkdir -p out
rm -rf out/disk && cp -R disk out/disk
./op1emu --syms syms.txt --disk out/disk "$@" ../unit/install-folder/open-field-os.ldr > out/stdout.txt 2> out/stderr.txt &
P=$!
( sleep $S; kill -INT $P 2>/dev/null ) &
W=$!
wait $P
kill $W 2>/dev/null
tail -25 out/stderr.txt
