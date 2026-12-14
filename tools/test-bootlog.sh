#!/usr/bin/env bash
# boot.log: what the newest few loads wrote - not everything ever written.
#
# The old rule rotated the file at 120 KB into boot.log.old and deleted nothing,
# ever. After months of loading it was hundreds of starts long, and the run that
# just failed sat at the bottom of that wall. "日志" on the page means "最近几次
# 加载", so the file is cut by start sections on every boot.
#
# Three properties, all executed rather than grepped from source:
#   1. a pre-0.13.5 boot.log.old is folded in and then removed
#   2. after several starts, only the newest four sections remain
#   3. every line starts with [YYYY-MM-DD HH:MM:SS]
set -euo pipefail

BIN=${BIN:-./quark-dl-linux}
WORK=$(mktemp -d)
DATA="$WORK/data"
APP_PID=
BASE=

cleanup() {
  if [[ -n "$APP_PID" ]]; then
    kill "$APP_PID" 2>/dev/null || true
  fi
  wait 2>/dev/null || true
  echo "--- boot.log (final) ---"
  cat "$DATA/boot.log" 2>/dev/null || true
}
trap cleanup EXIT

say() { printf '\n=== %s ===\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

# The app serves 8520 unless something else already holds it, and it does not
# take a port from the environment, so ask it which port it ended up on.
start_app() {
  QDL_DATA_DIR="$DATA" "$BIN" >"$WORK/server.log" 2>&1 &
  APP_PID=$!
  for _ in $(seq 1 120); do
    BASE=$(sed -n 's/^listening on port //p' "$WORK/server.log" | tail -1)
    if [[ -n "$BASE" ]] &&
       curl -fsS "http://127.0.0.1:${BASE}/api/health" >/dev/null 2>&1; then
      return 0
    fi
    sleep 0.25
  done
  fail "app did not start: $(tail -5 "$WORK/server.log" 2>/dev/null)"
}

stop_app() {
  curl -fsS -X POST "http://127.0.0.1:${BASE}/api/exit" >/dev/null 2>&1 || true
  for _ in $(seq 1 40); do
    if ! kill -0 "$APP_PID" 2>/dev/null; then
      APP_PID=
      return 0
    fi
    sleep 0.25
  done
  kill "$APP_PID" 2>/dev/null || true
  wait "$APP_PID" 2>/dev/null || true
  APP_PID=
}

section_count() { grep -c '^===== 启动 ' "$DATA/boot.log" || true; }

# ------------------------------------------- 1. the two-generation pair is gone

say "fold a 0.13.4 boot.log.old into boot.log"
mkdir -p "$DATA"
# 0.13.4 wrote no section headers and stamped lines with a bare epoch. Both
# halves have to survive the merge: a headerless block would otherwise be cut
# away on the very next scan, which reads as "the upgrade ate my log".
printf '%s\n' \
  '[1797269000] main 进入, build 0.12.8, pid 9' \
  '[1797269001] OLD-MARKER 上一次加载的最后一行' >"$DATA/boot.log.old"
printf '%s\n' \
  '===== 启动 2025-01-01 10:00:00 · Pan-DL 0.13.4 · pid 10 =====' \
  '[2025-01-01 10:00:01] NEW-MARKER 当前这份的第一行' >"$DATA/boot.log"

start_app
[[ ! -e "$DATA/boot.log.old" ]] || fail "boot.log.old survived the merge"
grep -q 'OLD-MARKER' "$DATA/boot.log" || fail "the merged generation was dropped"
grep -q 'NEW-MARKER' "$DATA/boot.log" || fail "the current generation was dropped"
grep -q 'main 进入' "$DATA/boot.log" || fail "this run wrote nothing"
stop_app

# ------------------------------------------------- 2. only the newest sections

say "keep the newest four sections across starts"
for _ in 1 2 3 4 5; do
  start_app
  stop_app
done

n=$(section_count)
[[ "$n" -eq 4 ]] || fail "expected 4 sections, found $n"
grep -q '日志：只保留最近 4 次启动的记录' "$DATA/boot.log" ||
  fail "the cut was never recorded"

# ------------------------------------------------ 3. readable time on the line

say "every line carries a readable time"
python3 - "$DATA/boot.log" <<'PY'
import re
import sys

bad = []
lines = open(sys.argv[1], encoding='utf-8', errors='replace').read().splitlines()
for i, line in enumerate(lines, 1):
    if not line.strip():
        continue
    if line.startswith('===== 启动 ') or line.startswith('FATAL '):
        continue
    if not re.match(r'^\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\] ', line):
        bad.append((i, line[:90]))
if bad:
    print('lines without a readable timestamp:')
    for i, line in bad[:8]:
        print(' ', i, line)
    sys.exit(1)
print('ok, %d lines' % len(lines))
PY

# The newest start has to be the last section, not the first: a cut that keeps
# the wrong end looks exactly like a file that stopped being written.
say "the newest section is the last one"
python3 - "$DATA/boot.log" <<'PY'
import sys

text = open(sys.argv[1], encoding='utf-8', errors='replace').read()
if not text.startswith('===== 启动 '):
    print('the file does not open with a section header:')
    print(text[:300])
    sys.exit(1)
idx = text.rindex('===== 启动 ')
tail = text[idx:]
if 'main 进入' not in tail:
    print('the last section is not this run:')
    print(tail[:400])
    sys.exit(1)
print('ok')
PY
