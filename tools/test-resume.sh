#!/usr/bin/env bash
# Pause, then continue - and prove that "continue" continued.
#
# The engine preallocates the .part to the file's full length and writes ranges
# into it in place, so neither the file's length nor its contiguous prefix says
# what is really on disk. That is how "暂停 → 继续" once turned into an instant
# 完成 on a hollow file, and later into a full re-download on both drives.
#
# This script is the only place that can see the difference without a console.
# It reproduces the console's own report - zero finished ranges in the first
# seconds - by pausing a 256 MB file while all eight 32 MiB ranges are still a
# fraction written, and then requires:
#
#   - the bytes to survive: a .part at the preallocated length, a version 2 map
#     next to it, a non-zero byte offset recorded inside a range, and progress
#     that is not zero,
#   - continue to resume inside the ranges instead of at their start: no
#     request may begin at byte 0,
#   - the finished file to be byte-for-byte the payload.
#
# A run that restarts from zero fails the offset and the byte-0 assertions; one
# that keeps nothing of a half-written range fails the .part-must-not-shrink
# assertion; one that renames holes fails the compare.
set -euo pipefail

BIN=${BIN:-./quark-dl-linux}
WEB_PORT=${WEB_PORT:-8520}   # the app's own port; it does not take one from env
SEG_PORT=${SEG_PORT:-9152}
SIZE=$((256 * 1024 * 1024))     # 8 ranges of 32 MB, all eight in flight
WARM=$((1 * 1024 * 1024))       # pause once a megabyte is on disk: no range whole yet
BASE="http://127.0.0.1:${WEB_PORT}"

WORK=$(mktemp -d)
DEST=$(mktemp -d)
DATA=$(mktemp -d)
MOCK_PID=
APP_PID=
cleanup() {
  [[ -n "$APP_PID" ]] && kill "$APP_PID" 2>/dev/null || true
  [[ -n "$MOCK_PID" ]] && kill "$MOCK_PID" 2>/dev/null || true
  wait 2>/dev/null || true
  echo "--- app boot log (tail) ---"
  tail -40 "$DATA/boot.log" 2>/dev/null || true
  echo "--- mock log (tail) ---"
  tail -20 "$WORK/mock.log" 2>/dev/null || true
  echo "--- destination ---"
  ls -l "$DEST" 2>/dev/null || true
}
trap cleanup EXIT

say() { printf '\n=== %s ===\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

task_field() {
  python3 - "$BASE" "$1" "$2" <<'PY'
import json, sys, urllib.request
d = json.load(urllib.request.urlopen(sys.argv[1] + '/api/dl/list', timeout=10))
for t in d['tasks']:
    if t['id'] == int(sys.argv[2]):
        v = t.get(sys.argv[3])
        print(v if v is not None else '')
        break
PY
}

# The map is what the next attempt will read. It has to exist, be version 2, and
# admit to bytes inside a range - that last part is the whole point: it is the
# difference between 64 MB kept and nothing kept when no range finished.
map_report() {
  python3 - "$1" <<'PY'
import sys
try:
    lines = [l.strip() for l in open(sys.argv[1]) if l.strip()]
except OSError:
    print('none')
    sys.exit(0)
if len(lines) < 3 or not lines[0].startswith('PanDLMAP '):
    print('bad')
    sys.exit(0)
ver = lines[0].split()[1]
bits = bytes.fromhex(lines[2])
offs = [int(x) for x in lines[3].split()] if len(lines) > 3 else []
whole = sum(bin(b).count('1') for b in bits)
print(ver, whole, max(offs) if offs else 0, sum(offs) if offs else 0)
PY
}

wait_state() {
  local id=$1 want=$2 i state
  for i in $(seq 1 240); do
    state=$(task_field "$id" state)
    case "$state" in
      "$want"*) return 0;;
      failed*|canceled*) fail "task $id ended as $state ($(task_field "$id" err))";;
      gone*|"") fail "task $id vanished from the queue";;
    esac
    sleep 0.25
  done
  fail "task $id never reached $want (last: $state)"
}

# ------------------------------------------------------------------ setup ----

say "start the mock and the app"
python3 tools/mockdl.py --port "$SEG_PORT" >>"$WORK/mock.log" 2>&1 &
MOCK_PID=$!
for _ in $(seq 1 40); do
  curl -fsS "http://127.0.0.1:${SEG_PORT}/echo" >/dev/null 2>&1 && break
  sleep 0.25
done
curl -fsS "http://127.0.0.1:${SEG_PORT}/echo" >/dev/null || fail "mock did not start"

QDL_DATA_DIR="$DATA" QDL_DEFAULT_DIR="$DEST" "$BIN" >"$WORK/server.log" 2>&1 &
APP_PID=$!
for _ in $(seq 1 60); do
  curl -fsS "$BASE/api/health" >/dev/null 2>&1 && break
  sleep 0.25
done
curl -fsS "$BASE/api/health" >/dev/null || fail "app did not start"

# --------------------------------------------------------------- download ----

say "queue a 256 MB download and pause it before any range is whole"
# 2 MB/s per connection, eight connections: a 32 MB range needs sixteen seconds,
# so a pause a fraction of a second in finds every range partially written and
# none complete - exactly the state the console reported as "0/14 片已完成".
add=$(curl -fsS -X POST \
  --data-urlencode "url=http://127.0.0.1:${SEG_PORT}/slowseg?size=${SIZE}&mbps=2" \
  --data-urlencode "name=big.bin" \
  --data-urlencode "dir=$DEST" \
  "$BASE/api/dl/add")
ID=$(python3 -c "import json,sys;print(json.loads(sys.argv[1])['ids'][0])" "$add")
echo "task $ID"

PART="$DEST/big.bin.part"
MAP="$PART.map"

for _ in $(seq 1 600); do
  now=$(task_field "$ID" done)
  if [ "${now:-0}" -ge "$WARM" ] 2>/dev/null; then
    break
  fi
  sleep 0.1
done
now=${now:-0}
if [ "$now" -lt "$WARM" ]; then
  fail "the download never reached $WARM bytes (last: $now)"
fi

curl -fsS -X POST "$BASE/api/dl/pause?id=$ID" >/dev/null
wait_state "$ID" paused

BEFORE=$(stat -c%s "$PART" 2>/dev/null || echo 0)
KEPT=$(task_field "$ID" done)
read -r VER WHOLE MAXOFF SUMOFF <<<"$(map_report "$MAP")"
VER=${VER:-none}
WHOLE=${WHOLE:-0}
MAXOFF=${MAXOFF:-0}
SUMOFF=${SUMOFF:-0}
echo ".part = $BEFORE bytes, queue says done = $KEPT, map = v$VER whole=$WHOLE max=$MAXOFF sum=$SUMOFF"
if [ "$BEFORE" -lt "$SIZE" ]; then
  fail ".part shrank to $BEFORE bytes: the preallocation a resume needs went away"
fi
if [ "${KEPT:-0}" -le 0 ]; then
  fail "progress reset to zero after the pause"
fi
if [ "$VER" != "2" ]; then
  fail "no version 2 range map next to the .part (got '$VER')"
fi
if [ "$SUMOFF" -le 0 ]; then
  fail "the map kept no bytes from the unfinished ranges: a pause discards everything"
fi

say "continue, and it must resume inside the ranges"
LINES_BEFORE=$(wc -l <"$WORK/mock.log")
curl -fsS -X POST "$BASE/api/dl/resume?id=$ID" >/dev/null

for _ in $(seq 1 100); do
  now=$(task_field "$ID" done)
  state=$(task_field "$ID" state)
  if [ "$state" = running ] || [ "$state" = done ]; then
    break
  fi
  sleep 0.05
done
now=${now:-0}
echo "after resume: state=$state done=$now"
if [ "$now" -lt "$KEPT" ]; then
  fail "progress fell back to $now (was $KEPT): the download restarted"
fi

wait_state "$ID" done
echo "finished"

# --------------------------------------------------------------- verify ----

say "the resumed transfer never asked for byte 0 again"
python3 - "$WORK/mock.log" "$LINES_BEFORE" <<'PY'
import sys
lines = open(sys.argv[1], errors='replace').read().splitlines()
skip = int(sys.argv[2])
starts = []
for line in lines[skip:]:
    if not line.startswith('RANGE /slowseg') or 'bytes=' not in line:
        continue
    try:
        first, _, last = line.split('bytes=', 1)[1].partition('-')
        a, b = int(first), int(last)
    except ValueError:
        continue
    # The size probe is a two-byte request; it says nothing about resuming.
    if b - a + 1 <= (1 << 20):
        continue
    starts.append(a)
print('range starts after the resume:', sorted(set(starts))[:12])
assert starts, 'the resume fetched no real range at all'
bad = [s for s in starts if s <= 0]
assert not bad, 'ranges were fetched from byte 0 again: the download restarted'
PY

say "the finished file is the payload"
python3 - "$DEST/big.bin" "$SIZE" <<'PY'
import sys
sys.path.insert(0, 'tools')
import mockdl
size = int(sys.argv[2])
pos = 0
with open(sys.argv[1], 'rb') as f:
    while True:
        chunk = f.read(1 << 20)
        if not chunk:
            break
        assert chunk == mockdl.payload_at(pos, len(chunk)), \
            'bytes differ at offset %d' % pos
        pos += len(chunk)
assert pos == size, 'size %d != %d' % (pos, size)
print('file ok:', pos, 'bytes, byte for byte')
PY

if [ -e "$MAP" ]; then
  fail "range map left behind after completion"
fi
if [ -e "$PART" ]; then
  fail ".part left behind after completion"
fi

echo
echo "resume after pause ok"
