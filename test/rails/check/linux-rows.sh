#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# v1 gate item 8: build mod_rb on Linux and run every row of the Rails test
# app against conf/mod_rb-railstest-linux.conf under one MPM, then the crash
# rows (one fresh instance each) and item 9's crash counting rows. Prints
# PASS/FAIL lines; exits 1 on any FAIL.
#
#   bash test/rails/check/linux-rows.sh event|prefork [--only RE] [--no-crash] [--no-rows]
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../linux-rows.sh event
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD, MRB_APP,
# MRB_RUN, MRB_BUNDLE. Nothing here needs root.
set -u
MPM=${1:-}
shift || true
case $MPM in
  event) DEFS=() ;;
  prefork) DEFS=(-D PREFORK) ;;
  *) echo "usage: $0 event|prefork [--only RE] [--no-crash]" >&2; exit 2 ;;
esac
ONLY=() CRASH=1 ROWS_RUN=1
while [ $# -gt 0 ]; do
  case $1 in
    --only) ONLY=(--only "$2"); shift 2 ;;
    --no-crash) CRASH=0; shift ;;
    --no-rows) ROWS_RUN=0; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done

export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../../.." && pwd)
export MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}
export MRB_MODULE=$BUILD/mod_rb.so
export MRB_APP=${MRB_APP:-$HOME/modrb-test/rails}
export MRB_RUN=${MRB_RUN:-$HOME/modrb-test/run-$MPM}
export MRB_BUNDLE=${MRB_BUNDLE:-$HOME/.cache/rbtest-bundle}
CONF=$SRC/conf/mod_rb-railstest-linux.conf
H=$MRB_HTTPD/bin/httpd
LOG=$MRB_RUN/error.log
BASE=http://127.0.0.1:8123
FAILS=0

say() { printf '%s\n' "$*"; }
verdict() { # verdict PASS|FAIL text
  [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
  say "$1 $2"
}

# --- build -----------------------------------------------------------------
if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
cmake --build "$BUILD" 2>&1 | grep -Ei "warning|error|Linking" || true
[ -f "$MRB_MODULE" ] || { say "no $MRB_MODULE"; exit 1; }
EXPORTS=$(nm -D --defined-only "$MRB_MODULE" | awk '{print $3}' | tr '\n' ' ')
[ "$EXPORTS" = "rb_module " ] && verdict PASS "exports: rb_module only" || verdict FAIL "exports: $EXPORTS"
say "module $(sha256sum "$MRB_MODULE" | cut -c1-16), source $(svnversion "$SRC" 2>/dev/null || echo '?')"

# --- the app, on a Linux filesystem -----------------------------------------
mkdir -p "$MRB_APP" "$MRB_RUN/spool"
rsync -a --delete --exclude tmp/ --exclude log/ --exclude .bundle/ "$SRC/test/rails/" "$MRB_APP/"
mkdir -p "$MRB_APP/tmp/fixtures" "$MRB_APP/tmp/narrow" "$MRB_APP/log"
(cd "$MRB_APP" && export BUNDLE_PATH=$MRB_BUNDLE BUNDLE_WITH=crash &&
  { bundle check >/dev/null 2>&1 || bundle install --quiet; }) || { say "bundle failed"; exit 1; }

# --- httpd -----------------------------------------------------------------
log_size() { stat -c %s "$LOG" 2>/dev/null || echo 0; }
since() { tail -c +$(($1 + 1)) "$LOG" 2>/dev/null; }
start() { # start [extra -D ...]; waits for the first VM (or 30 s)
  local off; off=$(log_size)
  "$H" -f "$CONF" "${DEFS[@]}" "$@" || return 1
  for _ in $(seq 1 120); do since "$off" | grep -q 'mod_rb: [0-9]* worker threads' && return 0; sleep 0.25; done
  return 0
}
stop() {
  "$H" -f "$CONF" "${DEFS[@]}" -k stop 2>/dev/null
  for _ in $(seq 1 120); do [ -e "$MRB_RUN/httpd.pid" ] || return 0; sleep 0.25; done
  say "httpd still running after 30 s"
}
parent_alive() { [ -e "$MRB_RUN/httpd.pid" ] && kill -0 "$(cat "$MRB_RUN/httpd.pid")" 2>/dev/null; }
get() { curl -s -o /dev/null -m "${2:-30}" -w '%{http_code}' "$BASE$1"; }

stop >/dev/null 2>&1
: >"$LOG"
ROWS="$MRB_APP/check/rows.rb"

# --- the rows (the copy's rows.rb, so FIXTURES is this app's) -------------------
if [ $ROWS_RUN -eq 1 ]; then
say "===== rows ($MPM)"
start
ruby "$ROWS" "$BASE/rbtest" --heavy --spool "$MRB_RUN/spool" --noroot "$BASE/norootrb" \
  --error-log "$LOG" "${ONLY[@]}" | tee "$MRB_RUN/rows.txt" | grep -E '^(FAIL|INFO)|pass, '
grep -q ', 0 fail,' "$MRB_RUN/rows.txt" || FAILS=$((FAILS + 1))
if [ ${#ONLY[@]} -eq 0 ]; then
  say "===== the abort row alone (--output-abort)"
  ruby "$ROWS" "$BASE/rbtest" --heavy --error-log "$LOG" --output-abort --only 'before an abort' | grep -E '^(PASS|FAIL|INFO)'
  ruby "$ROWS" "$BASE/rbtest" --heavy --error-log "$LOG" --output-abort --only 'before an abort' >/dev/null # second abort: count 2
  since 0 | grep -c 'carries over\|abort [0-9] of at most' | sed 's/^/abort lines: /'
  u=$(grep -ac 'ended without a clean exit' "$LOG")
  [ "$u" = 0 ] && verdict PASS "the app's own restarts aren't counted again as crashes (item 9)" \
    || verdict FAIL "$u child exit(s) counted as crashes during the rows"
fi
stop
cp "$LOG" "$MRB_RUN/rows-error.log" # the crash rows below truncate the log
say "error-level lines in the log (kept as rows-error.log): $(grep -cE ':(crit|alert|emerg)\]' "$LOG") crit+, $(grep -c 'rb:error' "$LOG") rb:error"
grep -E ':(crit|alert|emerg)\]' "$LOG" | cut -c1-220 | head -5
fi

# --- crash rows (finding 18 on Linux: the MPM replaces the child) ----------------
# Expected: the child that crashed is gone and the parent keeps running and
# serving. Signal kinds log AH00052; exit!(3) is an ordinary exit (no line).
# Each one is counted once (item 9), exit!(3) included: no clean exit.
# Ruby's report ([BUG]) where its handler runs. Event's one child must be
# replaced by a new VM; prefork replaces only to keep MinSpareServers (the
# request itself may already have made it fork a fifth), so it must keep 4.
children() { ps -o pid= --ppid "$(cat "$MRB_RUN/httpd.pid")" | tr -d ' ' | sort; }
if [ $CRASH -eq 1 ] && [ ${#ONLY[@]} -eq 0 ]; then
  for kind in segv abort null exit3; do
    : >"$LOG"
    start -D CRASH
    want=1; [ "$MPM" = prefork ] && want=4
    for _ in $(seq 1 120); do [ "$(grep -c 'mod_rb: [0-9]* worker threads' "$LOG")" -ge $want ] && break; sleep 0.25; done
    before=$(children)
    off=$(log_size)
    code=$(get "/rbtest/heavy/crash/$kind" 15)
    gone=
    for _ in $(seq 1 60); do
      gone=$(comm -23 <(printf '%s\n' "$before") <(children) | head -1)
      [ -n "$gone" ] && break; sleep 0.25
    done
    sleep 2 # the parent's maintenance pass and a new child's load
    for _ in $(seq 1 120); do
      fresh=$(comm -13 <(printf '%s\n' "$before") <(children))
      newvm=no
      for p in $fresh; do grep -aq "pid $p:.*mod_rb: [0-9]* worker threads" "$LOG" && newvm=yes; done
      [ $newvm = yes ] || [ "$MPM" = prefork ] && break; sleep 0.25
    done
    after=$(get /rbtest/ 60)
    t=$(since "$off")
    bug=$(printf '%s' "$t" | grep -ac '\[BUG\]')
    ah=$(printf '%s' "$t" | grep -a -o 'AH00052: child pid [0-9]* exit signal [A-Za-z ]* ([0-9]*)' | head -1)
    counted=no; printf '%s' "$t" | grep -aq "child pid $gone ended without a clean exit; counted as an app abort (1 in the last 600 s)" && counted=yes
    alive=no; parent_alive && alive=yes
    n=$(children | wc -l)
    v=PASS
    [ -n "$gone" ] && [ "$after" = 200 ] && [ $alive = yes ] || v=FAIL
    [ -n "$ah" ] || [ $kind = exit3 ] || v=FAIL
    [ $counted = yes ] || v=FAIL
    if [ "$MPM" = prefork ]; then [ "$n" -ge 4 ] || v=FAIL; else [ $newvm = yes ] || v=FAIL; fi
    verdict $v "crash $kind ($MPM): response ${code:-none}, child ${gone:-none} gone, ${ah:-no AH00052}, counted $counted, [BUG] lines $bug, children $n, new VM $newvm, /rbtest/ $after, parent alive $alive"
    stop >/dev/null
  done

  # Finding 46: code in a child overwrites the abort counter segment (every
  # field, every pid, where the table's size once was) with 0xFF and exits.
  # The parent takes nothing from the segment but pids to compare: it looks
  # the exiting child up in the whole (overwritten) table, finds no entry
  # (debug line), and keeps running (no AH00060) with a new child that serves
  # /rbtest/. Before the fix it read the table's size from the segment.
  : >"$LOG"
  start -D CRASH -D RBDEBUG
  want=1; [ "$MPM" = prefork ] && want=4
  for _ in $(seq 1 120); do [ "$(grep -ac 'mod_rb: [0-9]* worker threads' "$LOG")" -ge $want ] && break; sleep 0.25; done
  before=$(children)
  code=$(get /rbtest/heavy/crash/shm 15)
  gone=
  for _ in $(seq 1 60); do
    gone=$(comm -23 <(printf '%s\n' "$before") <(children 2>/dev/null) | head -1)
    [ -n "$gone" ] && break; sleep 0.25
  done
  sleep 3
  after=$(get /rbtest/ 60)
  alive=no; parent_alive && alive=yes
  segv=$(grep -ac 'AH00060' "$LOG")
  looked=no; grep -aq "child pid $gone (generation [0-9]*) exited: no entry, not judged" "$LOG" && looked=yes
  v=PASS
  [ -n "$gone" ] && [ $alive = yes ] && [ "$after" = 200 ] && [ "$segv" = 0 ] && [ $looked = yes ] || v=FAIL
  verdict $v "shared segment overwritten by a child ($MPM, finding 46): response ${code:-none}, child ${gone:-none} gone, looked up and not found $looked, parent alive $alive, AH00060 lines $segv, /rbtest/ $after"
  if [ $alive = yes ]; then stop >/dev/null; else pkill -9 -f "$CONF"; rm -f "$MRB_RUN/httpd.pid"; fi

  # A crash while the app loads (item 9): each one is counted, and past
  # MODRB_ABORT_MAX (5) in 600 s the app is failed: the next child doesn't
  # load it and answers 503, so the crashes stop. prefork's 4 children load
  # at once, so a few more than 6 may die before the mark.
  : >"$LOG"
  "$H" -f "$CONF" "${DEFS[@]}" -D CRASH_LOAD
  for _ in $(seq 1 240); do grep -aq 'not loading .*aborted too often' "$LOG" && break; sleep 0.25; done
  sleep 3
  n=$(grep -ac 'AH00052' "$LOG"); counted=$(grep -ac 'ended without a clean exit; counted' "$LOG")
  failed=$(grep -ac 'the app is failed: new children answer 503' "$LOG")
  notload=$(grep -ac 'not loading .*aborted too often' "$LOG")
  n1=$(grep -ac 'AH00052' "$LOG"); sleep 4; n2=$(grep -ac 'AH00052' "$LOG")
  code=$(get /rbtest/ 15)
  alive=no; parent_alive && alive=yes
  fatal=$(grep -cE 'AH00050|AH02818|AH00427' "$LOG")
  v=PASS
  [ $alive = yes ] && [ "$counted" -ge 6 ] && [ "$failed" -ge 1 ] && [ "$notload" -ge 1 ] || v=FAIL
  [ "$code" = 503 ] && [ "$n1" = "$n2" ] && [ "$fatal" -eq 0 ] || v=FAIL
  verdict $v "crash load ($MPM): $n children died (AH00052), $counted counted, failed line $failed, 'not loading' $notload, then no more deaths in 4 s ($n1 -> $n2), /rbtest/ $code, parent alive $alive, fatal lines $fatal"
  # Finding 44: the app is failed now, so an upload gets its 503 before its
  # body is read (60 MiB announced, 64 KiB sent).
  o=$(ruby "$SRC/test/rails/check/early_refusal.rb" "$BASE/rbtest/heavy/raw" "$MRB_RUN/spool") && v=PASS || v=FAIL
  verdict $v "early 503 on a failed app ($MPM, finding 44): $o"
  stop >/dev/null

  # Planned exits aren't crashes (item 9): MaxConnectionsPerChild 5, and under
  # prefork idle children shrinking from 4 to 2. Every exit is judged (debug
  # line), none counted, and the table is empty once httpd has stopped.
  : >"$LOG"
  start -D RECYCLE -D RBDEBUG
  sleep 3
  codes=$(for _ in $(seq 1 15); do get /rbtest/ 60; echo; done | sort | uniq -c | tr -s ' \n' ' ')
  sleep 2
  stop >/dev/null
  exits=$(grep -ac 'exited; child table' "$LOG"); u=$(grep -ac 'ended without a clean exit' "$LOG")
  last=$(grep -ao 'child table [0-9]* in use' "$LOG" | tail -1)
  v=PASS
  [ "$exits" -ge 3 ] && [ "$u" = 0 ] && [ "$last" = 'child table 0 in use' ] && [ "$codes" = ' 15 200 ' ] || v=FAIL
  verdict $v "planned exits ($MPM, MaxConnectionsPerChild 5$([ "$MPM" = prefork ] && echo ', idle shrink')): 15 requests:$codes| $exits exits judged, $u counted, last: $last"

  # Graceful restart under a slow request: one crash before it counts 1; the
  # old generation's child, still busy, exits after the new generation's
  # post_config zeroed the table. Its exit finds no entry ("not judged"),
  # its clean mark can't create one, and a crash after the restart counts
  # 1 again. At stop every entry is freed: the last line says 0 in use.
  : >"$LOG"
  start -D CRASH -D RBDEBUG
  want=1; [ "$MPM" = prefork ] && want=4
  for _ in $(seq 1 120); do [ "$(grep -ac 'mod_rb: [0-9]* worker threads' "$LOG")" -ge $want ] && break; sleep 0.25; done
  get /rbtest/heavy/crash/segv 15 >/dev/null
  for _ in $(seq 1 40); do grep -aq 'counted as an app abort' "$LOG" && break; sleep 0.25; done
  sleep 3
  for _ in $(seq 1 120); do [ "$(children | wc -l)" -ge $want ] && get /rbtest/ 30 >/dev/null && break; sleep 0.25; done
  slowout=$MRB_RUN/slow.out
  curl -s -o /dev/null -m 30 -w '%{http_code}' "$BASE/rbtest/heavy/slow?s=3" >"$slowout" &
  cpid=$!
  sleep 0.7
  old=$(children)
  off=$(log_size)
  "$H" -f "$CONF" "${DEFS[@]}" -k graceful
  wait $cpid
  slow=$(cat "$slowout")
  for _ in $(seq 1 120); do
    left=0; for p in $old; do kill -0 "$p" 2>/dev/null && left=$((left + 1)); done
    [ $left = 0 ] && break; sleep 0.25
  done
  for _ in $(seq 1 160); do since "$off" | grep -aq 'mod_rb: [0-9]* worker threads' && get /rbtest/ 30 | grep -aq 200 && break; sleep 0.25; done
  t=$(since "$off")
  notjudged=0; for p in $old; do printf '%s' "$t" | grep -aq "child pid $p (generation [0-9]*) exited: no entry, not judged" && notjudged=$((notjudged + 1)); done
  oldcounted=0; for p in $old; do printf '%s' "$t" | grep -aq "child pid $p ended without a clean exit" && oldcounted=$((oldcounted + 1)); done
  nold=$(printf '%s\n' "$old" | grep -ac .)
  get /rbtest/heavy/crash/segv 15 >/dev/null
  for _ in $(seq 1 40); do since "$off" | grep -aq 'counted as an app abort' && break; sleep 0.25; done
  again=$(since "$off" | grep -ao 'counted as an app abort ([0-9]* in the last' | head -1)
  sleep 2
  stop >/dev/null
  last=$(grep -ao 'child table [0-9]* in use' "$LOG" | tail -1)
  v=PASS
  [ "$slow" = 200 ] && [ "$left" = 0 ] && [ "$notjudged" -ge 1 ] && [ "$oldcounted" = 0 ] || v=FAIL
  [ "$again" = 'counted as an app abort (1 in the last' ] && [ "$last" = 'child table 0 in use' ] || v=FAIL
  verdict $v "graceful under a slow request ($MPM): slow request $slow, old children $nold, gone $([ "$left" = 0 ] && echo yes || echo "no ($left left)"), not judged $notjudged (at least the busy one), counted $oldcounted; crash after the restart: '${again:-none}'; at stop: $last"
fi

say "===== $MPM: $([ $FAILS -eq 0 ] && echo 'all passed' || echo "$FAILS failed")"
[ $FAILS -eq 0 ]
