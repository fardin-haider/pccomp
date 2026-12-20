#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
make pressline
URL=http://127.0.0.1:5000
PYTHON=python3
if [ -x "$ROOT/.venv/bin/python3" ]; then
    PYTHON="$ROOT/.venv/bin/python3"
fi

"$PYTHON" ui/app.py &
server_pid=$!
trap 'kill "$server_pid" 2>/dev/null || true' EXIT INT TERM

"$PYTHON" - "$URL" <<'PY'
import sys
import time
import urllib.error
import urllib.request

for _ in range(40):
    try:
        urllib.request.urlopen(sys.argv[1], timeout=0.25).close()
        break
    except (urllib.error.URLError, TimeoutError):
        time.sleep(0.25)
PY

if grep -qi microsoft /proc/version 2>/dev/null; then
    if command -v powershell.exe >/dev/null 2>&1; then
        powershell.exe -NoProfile -Command "Start-Process '$URL'" >/dev/null 2>&1 || true
    elif command -v wslview >/dev/null 2>&1; then
        wslview "$URL" >/dev/null 2>&1 || true
    else
        echo "Open $URL in your Windows browser."
    fi
fi

echo "pressline UI listening at $URL (Ctrl+C to stop)"
wait "$server_pid"
