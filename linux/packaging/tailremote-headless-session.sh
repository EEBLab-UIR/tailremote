#!/usr/bin/env bash
set -Eeuo pipefail

# Executed inside the private, authenticated display created by xvfb-run.
if [[ -z ${DISPLAY:-} || -z ${XAUTHORITY:-} ]]; then
  printf 'No authenticated Xvfb display has been created.\n' >&2
  exit 1
fi

desktop_pid=
terminal_pid=
host_pid=
cleanup() {
  for pid in "$host_pid" "$terminal_pid" "$desktop_pid"; do
    if [[ -n $pid ]]; then kill "$pid" 2>/dev/null || true; fi
  done
  wait 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT

if command -v openbox >/dev/null 2>&1; then
  openbox &
  desktop_pid=$!
fi
if command -v xterm >/dev/null 2>&1; then
  xterm -title 'TailRemote virtual desktop' &
  terminal_pid=$!
fi

# Use a separate loopback port so the logged-in physical host can use 7442.
/usr/bin/tailremote up --port 17442 --web-dir /usr/share/tailremote/web --no-serve &
host_pid=$!
wait "$host_pid"
