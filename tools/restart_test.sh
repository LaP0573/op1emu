#!/bin/sh
# restart_test.sh BIN LDR DISK OUT: two restarts of the unit through the door, on a scratch copy of DISK.
# The emulator runs with --restart 2 and its options in an order where the image is NOT last (the disk's folder is),
# as a runner may hand them over; each start must boot the image again. Needs node 22+ and the door's client that
# tools/usbmidi_door.mjs loads (README, "USB MIDI"). PASS: three starts (the logs before
# kept as boot-before-1.log and boot-before-2.log), the door back after each restart, and the run's exit status 0.
# Every value is in OUT; the scratch disk is OUT/disk. Ends by itself (timeout 300 s at most).
set -u
BIN=$1; LDR=$2; DISK=$3; OUT=$4
HERE=$(cd "$(dirname "$0")" && pwd)
case "$(uname -s)" in Darwin) CP="cp -c -R" ;; *) CP="cp -a --reflink=auto --sparse=always" ;; esac
rm -rf "$OUT" && mkdir -p "$OUT/out" || exit 2
$CP "$DISK" "$OUT/disk" || exit 2
SOCK="$OUT/u.sock"
echo 'when "confirm page is asked" +1500 press 6' > "$OUT/confirm.txt"
( cd "$OUT" && exec "$BIN" --out out --usb-midi-socket "$SOCK" --restart 2 --kb-handler --input confirm.txt \
    --max 60000000000 "$LDR" --disk disk > out/stdout.txt 2> out/stderr.txt ) &
P=$!
( sleep 300; kill -INT $P 2>/dev/null ) &
W=$!
ok=1
for r in 1 2; do
  i=0; while [ ! -S "$SOCK" ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
  sleep 15
  if ! node "$HERE/usbmidi_door.mjs" "$SOCK" restart > "$OUT/door-$r.txt" 2>&1 || ! grep -q "back after the restart" "$OUT/door-$r.txt"; then
    echo "restart $r: the door did not see the unit come back"; ok=0; break
  fi
done
sleep 5
kill -INT $P 2>/dev/null; wait $P; rc=$?
{ kill $W; wait $W; } 2>/dev/null
for f in boot-before-1.log boot-before-2.log boot.log; do [ -s "$OUT/out/$f" ] || { echo "missing $f"; ok=0; }; done
grep -q "Is a directory" "$OUT/out/stderr.txt" && { echo "a start read a folder as the image"; ok=0; }
case $rc in 0|130) ;; *) echo "exit status $rc"; ok=0 ;; esac
[ $ok = 1 ] && echo "restart_test: PASS (three starts)" || { echo "restart_test: FAIL"; exit 1; }
