#!/bin/sh
# Finds out why DazzleRecorder's window does not appear on an old Mac (issue: no window on macOS 10.9, menu bar only).
# Starts the app from the terminal with verbose logging, waits, then records: whether the process is stuck (a call-stack
# sample of its main thread), which windows it owns and where they are on screen, its log, and any crash report.
#   mac-window-probe.sh [/path/to/DazzleRecorder.app]     (run it in the logged-in user's session; over ssh is fine)
# Results: /tmp/dvc-window/dvc-window.tgz. The device should be plugged in, as for normal use.
app=$(cd "$(dirname "${1:-/Applications/DazzleRecorder.app}")" && pwd)/$(basename "${1:-/Applications/DazzleRecorder.app}")
work=${WORK:-/tmp/dvc-window}
rm -rf "$work"; mkdir -p "$work" && cd "$work" || exit 2
exe=$(ls "$app"/Contents/MacOS/* 2>/dev/null | head -1)
[ -x "$exe" ] || { echo "no app at $app: give the path to DazzleRecorder.app"; exit 2; }
{
  echo "== system"; sw_vers; uname -m; date
  echo "== app"; ls -l "$app/Contents/MacOS"; file "$exe" 2>/dev/null
  /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist" 2>/dev/null
  echo "== displays"; system_profiler SPDisplaysDataType 2>/dev/null | grep -i 'resolution\|display type\|main display'
  echo "== saved preferences (window frame)"; ls ~/Library/Preferences | grep -i dazzle
  for p in $(ls ~/Library/Preferences | grep -i dazzle | sed 's/\.plist$//'); do defaults read "$p" 2>&1 | grep -i 'NSWindow\|Frame\|input\|format'; done
} > system.txt 2>&1
pkill -x "$(basename "$exe")" 2>/dev/null; sleep 1
"$exe" -v > app-log.txt 2>&1 &
pid=$!
echo "started pid $pid; waiting 12 s"
sleep 12
{
  echo "== process"; ps -o pid,stat,%cpu,etime,command -p $pid
  echo "== windows owned by the app (kCGWindowIsOnscreen, bounds)"
  /usr/bin/python -c '
from __future__ import print_function
import sys
try:
    import Quartz
except Exception as e:
    print("no Quartz python module:", e); sys.exit(0)
for w in Quartz.CGWindowListCopyWindowInfo(Quartz.kCGWindowListOptionAll, Quartz.kCGNullWindowID):
    if "azzle" in (w.get("kCGWindowOwnerName") or ""):
        print(w.get("kCGWindowOwnerName"), w.get("kCGWindowName"), "onscreen:", w.get("kCGWindowIsOnscreen"), "layer:", w.get("kCGWindowLayer"), "bounds:", dict(w.get("kCGWindowBounds") or {}))
' 2>&1
} > window.txt 2>&1
sample $pid 3 -file sample.txt > /dev/null 2>&1
kill $pid 2>/dev/null; sleep 1; kill -9 $pid 2>/dev/null
ls ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -i dazzle > crashlist.txt
for f in $(ls -t ~/Library/Logs/DiagnosticReports/*azzle* 2>/dev/null | head -2); do cp "$f" .; done
tar czf dvc-window.tgz *.txt *.crash *.ips 2>/dev/null
echo; echo "results in $work/dvc-window.tgz:"; ls -l "$work"/dvc-window.tgz
