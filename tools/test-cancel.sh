#!/usr/bin/env bash
# Cancel really means the bytes are gone.
#
# The regression this pins: dl_cancel used to unlink the .part while the worker
# still had the descriptor open (or had not opened it yet), and dl_segmented
# wrote its .part.map at the end of a cancelled run - so a task showed "已取消"
# while both files stayed on disk. Cancelling a paused task must also remove the
# range map, since that map describes bytes that were just deleted.
#
# Three shapes, all against the real host build:
#   1. cancel while segmented download is running  -> no .part, no .part.map
#   2. cancel while queued/paused                  -> both removed immediately
#   3. cancel immediately after queueing           -> worker cannot recreate them
set -euo pipefail

BIN=${BIN:-./quark-dl-linux}
WEB_PORT=${WEB_PORT:-8520}
SEG_PORT=${SEG_PORT:-9153}
SIZE=$((256 * 1024 * 1024))   # 8 ranges of 32 MiB
BASE="http://127.0.0.1:${WEB_PORT}"

WORK=$(mktemp -d)
DEST=$(mktemp -d)
DATA=$(mktemp -d)
MOCK_PID=
APP_PID=
cleanup() {
  [[ -n "$APP_PID" ]] && curl -fsS -X POST "$BASE/api/exit" >/dev/null 2>&1 || true
  [[ -n "$APP_PID" ]] && kill "$APP_PID" 2>/dev/null || true
  [[ -n "$MOCK_PID" ]] && kill "$MOCK_PID" 2>/dev/null || true
  wait 2>/dev/null || true
  echo "--- app boot log (tail) ---"
  tail -30 "$DATA/boot.log" 2>/dev/null || true
  echo "--- destination ---"
  ls -la "$DEST" 2>/dev/null || true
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

assert_clean() {
  local name=$1
  if [ -e "$DEST/$name.part" ]; then
    fail "$name.part survived cancel"
  fi
  if [ -e "$DEST/$name.part.map" ]; then
    fail "$name.part.map survived cancel"
  fi
}

add_slow() {
  local name=$1
  curl -fsS -X POST \
    --data-urlencode "url=http://127.0.0.1:${SEG_PORT}/slowseg?size=${SIZE}&mbps=1" \
    --data-urlencode "name=$name" \
    --data-urlencode "dir=$DEST" \
    "$BASE/api/dl/add" | python3 -c "import json,sys; print(json.load(sys.stdin)['ids'][0])"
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

# ------------------------------------------------- 1. cancel while running ----

say "cancel while the segmented download is running"
ID=$(add_slow running.bin)
for _ in $(seq 1 100); do
  if [ -e "$DEST/running.bin.part" ]; then
    break
  fi
  sleep 0.1
done
[ -e "$DEST/running.bin.part" ] || fail "running download never created .part"
curl -fsS -X POST "$BASE/api/dl/cancel?id=$ID" >/dev/null
wait_state "$ID" canceled
assert_clean running.bin
echo "running cancel clean"

# ------------------------------------------------- 2. pause, then cancel ----

say "pause to materialise the map, then cancel the paused task"
ID=$(add_slow paused.bin)
for _ in $(seq 1 200); do
  now=$(task_field "$ID" done)
  [ "${now:-0}" -ge 524288 ] && break
  sleep 0.05
done
curl -fsS -X POST "$BASE/api/dl/pause?id=$ID" >/dev/null
wait_state "$ID" paused
[ -e "$DEST/paused.bin.part" ] || fail "paused task lost its .part"
[ -e "$DEST/paused.bin.part.map" ] || fail "paused segmented task has no .part.map"
curl -fsS -X POST "$BASE/api/dl/cancel?id=$ID" >/dev/null
wait_state "$ID" canceled
assert_clean paused.bin
echo "paused cancel clean"

# ------------------------------------------- 3. cancel immediately on add ----

say "cancel immediately after queueing (worker may not have opened yet)"
ID=$(add_slow queued.bin)
curl -fsS -X POST "$BASE/api/dl/cancel?id=$ID" >/dev/null
wait_state "$ID" canceled
# Give a worker that raced the cancel time to notice and finish cleaning.
sleep 1
assert_clean queued.bin
echo "immediate cancel clean"

echo
echo "cancel cleanup ok"
