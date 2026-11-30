#!/bin/sh
# Double-click in Finder: the emulator's live view at http://localhost:8020/ (stop it with Ctrl-C or by closing the
# window). Terminal runs it at the owner's normal priority, so the unit gets the fast cores (about 1.5 times the speed
# of a start from a background tool's shell on a busy Mac). A live view already on 8020 is stopped first.
cd "$(dirname "$0")"
P=$(lsof -t -nP -iTCP:8020 -sTCP:LISTEN 2>/dev/null)
if [ -n "$P" ]; then echo "stopping the live view already on 8020 (pid $P)"; kill $P; sleep 2; fi
echo "the live view of the OP-1 Field emulator: http://localhost:8020/  (Ctrl-C stops it)"
( sleep 4; open "http://localhost:8020/" ) &
exec ./live.sh
