#!/bin/bash
# SPDX-License-Identifier: MIT
# Host-side smoke test for the dumper logic.  Not used on the PS5.
# Runs the "copy" and "rest" scenarios in parallel, or only the one named.
set -eu

here="$(cd "$(dirname "$0")/.." && pwd)"

if [ $# -eq 0 ]; then
  "$0" copy & copy=$!
  "$0" rest & rest=$!
  status=0
  wait $copy || status=1
  wait $rest || status=1
  exit $status
fi
scenario="$1"
case "$scenario" in copy | rest) ;; *) echo "usage: $0 [copy|rest]"; exit 2 ;; esac

tmp="$(mktemp -d)"
watch="$tmp/watch"
out="$tmp/out"

mkdir -p "$watch"
klog="$tmp/klog"
: >"$klog"
echo 1000 >"$tmp/state"

clang -std=gnu11 -O1 -g -Wall -Wextra -DHOST_TEST \
  "-DDUMPER_WATCH_DIR=\"$watch\"" "-DDUMPER_OUT_ROOT=\"$out\"" \
  "-DDUMPER_KLOG_PATH=\"$tmp/klog\"" -DDUMPER_RESUME_GRACE_MS=1500 "-DTEST_STATE_PATH=\"$tmp/state\"" \
  -I"$here/src" -o "$tmp/dumper" \
  "$here"/src/main.c "$here"/src/dump.c "$here"/src/dumper.c "$here"/src/fs.c \
  "$here"/src/instance.c "$here"/src/klog.c "$here"/src/log.c \
  "$here"/src/launch.c "$here"/src/notify.c "$here"/src/power.c "$here"/src/util.c "$here/test/host_stubs.c"

"$tmp/dumper" >"$tmp/run.log" 2>&1 &
pid=$!
trap 'kill $pid 2>/dev/null || true; [ -n "${KEEP:-}" ] || rm -rf "$tmp"' EXIT
if [ -n "${KEEP:-}" ]; then echo "tmp: $tmp"; fi

sleep 0.3
printf 'line before crash\n' >>"$klog"

if [ "$scenario" = copy ]; then

# Crash folder appears.  The dump is written as .tmp and renamed when ready.
crash="$watch/TEST00001_1234567890"
mkdir -p "$crash"
head -c 20000000 /dev/urandom >"$crash/dump.prosperodmp.tmp.part"
mv "$crash/dump.prosperodmp.tmp.part" "$crash/dump.prosperodmp.tmp"
mv "$crash/dump.prosperodmp.tmp" "$crash/dump.prosperodmp"
printf 'notes\n' >"$crash/notes.txt"
head -c 300000 /dev/urandom >"$crash/video.webm"
printf 'line during crash\n' >>"$klog"

sleep 0.5
rm -rf "$crash"
printf 'line after disappearance\n' >>"$klog"
sleep 4

dest="$out/coredumps/TEST00001_1234567890"
[ -f "$dest/dump.prosperodmp" ] || { echo "FAIL: dump missing"; exit 1; }
[ -f "$dest/notes.txt" ] || { echo "FAIL: notes missing"; exit 1; }
[ -f "$dest/video.webm" ] || { echo "FAIL: video missing"; exit 1; }
[ "$(stat -c %s "$dest/dump.prosperodmp" 2>/dev/null || stat -f %z "$dest/dump.prosperodmp")" = "20000000" ] \
  || { echo "FAIL: dump truncated"; exit 1; }
[ "$(stat -c %s "$dest/video.webm" 2>/dev/null || stat -f %z "$dest/video.webm")" = "300000" ] \
  || { echo "FAIL: video truncated"; exit 1; }
grep -q '^dump.prosperodmp' "$dest/_manifest.txt" || { echo "FAIL: manifest"; exit 1; }
[ -f "$dest/_klog.txt" ] || { echo "FAIL: kernel log missing"; exit 1; }
[ ! -e "$dest/dump.prosperodmp.tmp" ] || { echo "FAIL: duplicate tmp copy"; exit 1; }
grep -q 'line before crash' "$dest/_klog.txt" || { echo "FAIL: pre-crash log missing"; exit 1; }
grep -q 'line during crash' "$dest/_klog.txt" || { echo "FAIL: during-crash log missing"; exit 1; }
grep -q 'line after disappearance' "$dest/_klog.txt" || { echo "FAIL: post-crash log missing"; exit 1; }

# Second crash: .tmp never renamed, folder vanishes.  Data must still survive.
crash2="$watch/TEST00002_2234567890"
mkdir -p "$crash2"
head -c 5000000 /dev/urandom >"$crash2/never.prosperodmp.tmp"
sleep 0.3
rm -rf "$crash2"
sleep 2

dest2="$out/coredumps/TEST00002_2234567890"
[ -f "$dest2/never.prosperodmp.tmp" ] || { echo "FAIL: unrenamed tmp missing"; exit 1; }
[ "$(stat -c %s "$dest2/never.prosperodmp.tmp" 2>/dev/null || stat -f %z "$dest2/never.prosperodmp.tmp")" = "5000000" ] \
  || { echo "FAIL: unrenamed tmp truncated"; exit 1; }

# Third crash: late file added while the folder exists must be picked up.
crash3="$watch/TEST00003_3234567890"
mkdir -p "$crash3"
printf 'first\n' >"$crash3/first.txt"
sleep 0.4
printf 'late\n' >"$crash3/late.txt"
sleep 0.4
rm -rf "$crash3"
sleep 2

dest3="$out/coredumps/TEST00003_3234567890"
[ -f "$dest3/late.txt" ] || { echo "FAIL: late file missing"; exit 1; }

# Fourth crash: still growing while the folder is deleted.  An open fd keeps
# the inode alive, so the complete data must be drained.
crash4="$watch/TEST00004_4234567890"
mkdir -p "$crash4"
(
  exec 3>"$crash4/growing.prosperodmp.tmp"
  for i in $(seq 1 20); do
    head -c 500000 /dev/urandom >&3
    sleep 0.05
  done
) &
writer=$!
sleep 0.3
rm -rf "$crash4"
wait $writer
sleep 2

dest4="$out/coredumps/TEST00004_4234567890"
[ -f "$dest4/growing.prosperodmp.tmp" ] || { echo "FAIL: growing file missing"; exit 1; }
[ "$(stat -c %s "$dest4/growing.prosperodmp.tmp" 2>/dev/null || stat -f %z "$dest4/growing.prosperodmp.tmp")" = "10000000" ] \
  || { echo "FAIL: growing file truncated"; exit 1; }

else

# Rest mode: the kernel log and the watch directory are released on the way in.
# Both are replaced while asleep, so old descriptors would see nothing.
open_files() { lsof -p "$pid" 2>/dev/null | grep -cE "$tmp/(klog|watch)" || true; }
[ "$(open_files)" -ge 2 ] || { echo "FAIL: klog and watch directory not open"; exit 1; }
# A dump that is still being finished must not reopen the watch directory.
crash0="$watch/TEST00000_1234567890"
mkdir -p "$crash0"
printf 'busy\n' >"$crash0/busy.txt"
sleep 0.4
rm -rf "$crash0"
sleep 0.3
echo 300 >"$tmp/state"
sleep 4
[ -f "$out/coredumps/TEST00000_1234567890/_klog.txt" ] || { echo "FAIL: dump not finished while suspending"; exit 1; }
[ "$(open_files)" = "0" ] || { echo "FAIL: descriptors held during rest mode"; exit 1; }
echo 500 >"$tmp/state"
rm -rf "$watch" "$klog"
mkdir -p "$watch"
: >"$klog"
sleep 0.5
echo 1000 >"$tmp/state"
sleep 1

crash5="$watch/TEST00005_5234567890"
mkdir -p "$crash5"
printf 'awake\n' >"$crash5/awake.txt"
printf 'line after resume\n' >>"$klog"
sleep 0.5
rm -rf "$crash5"
sleep 4

dest5="$out/coredumps/TEST00005_5234567890"
[ -f "$dest5/awake.txt" ] || { echo "FAIL: dump after resume missing"; exit 1; }
grep -q 'line after resume' "$dest5/_klog.txt" || { echo "FAIL: kernel log after resume missing"; exit 1; }
[ "$(grep -c 'resumed from rest mode' "$out/dumper.log")" = "1" ] || { echo "FAIL: resume count"; exit 1; }

# Frozen without a state change: SIGCONT alone must restart the services once
# the grace period after the previous resume is over.
sleep 2
kill -STOP "$pid"
sleep 0.5
kill -CONT "$pid"
sleep 1
[ "$(grep -c 'resumed from rest mode' "$out/dumper.log")" = "2" ] || { echo "FAIL: SIGCONT resume"; exit 1; }

# A replaced instance is asked to stop and must exit promptly by itself.
kill -TERM "$pid"
for _ in $(seq 1 30); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$pid" 2>/dev/null; then echo "FAIL: SIGTERM ignored"; exit 1; fi
grep -q 'stopping (signal 15)' "$out/dumper.log" || { echo "FAIL: unclean stop"; exit 1; }

fi

echo "PASS: $scenario"
