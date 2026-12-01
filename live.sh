#!/bin/sh
# live.sh [--port 8020] [--fork-ms 6000] [--bin FILE]: the live view of the emulator at http://localhost:8020/ .
# Runs the tested emulator in stable/ when it is there (then nothing is built); else builds ./op1emu when its sources
# changed. Makes disk/ when there is none (from the newest copy of the unit's disk, with the tapes' audio when
# emulator/tapes/ holds the owner's export), then serves the page until Ctrl-C.
# Started from Terminal (or live.command in Finder) it runs at the owner's normal priority.
cd "$(dirname "$0")"
if [ ! -x stable/op1emu ]; then make -s op1emu || exit 1; fi
# Homebrew's Python 3.12 when it is there, else the python3 on the PATH (the scripts use only Python's own library)
PY=/opt/homebrew/bin/python3.12
[ -x "$PY" ] || PY=python3
[ -d disk/user ] || "$PY" -I tools/make_disk.py || exit 1
"$PY" -I tools/sync_packs.py || true    # our newest packs (deck, meter, ...) onto the disk
if lsof -nP -iTCP:8020 -sTCP:LISTEN >/dev/null 2>&1 && [ -z "$1" ]; then
  echo "something already serves port 8020 (the live view running?): open http://localhost:8020/"; exit 1
fi
exec python3 -I tools/live_server.py "$@"
