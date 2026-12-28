#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# v1 gate item 8 step 2 (and items 9, 10): the Linux rows with a root parent
# and children as modrb-test, under event and prefork. Run from a WSL terminal:
#
#   sudo bash test/rails/check/linux-root.sh [--setup] [--out FILE]
#     [--dotenv SO]...
#
# Default (the account and /opt Ruby already exist): as the invoking user
# (SUDO_USER, no root) build mod_rb against /opt/ruby/4.0.9, copy test/rails
# to /srv/modrb-test/rails and install its bundle; then, as root, the child's
# permissions, and for each MPM: ownership and every row (D), the abort
# counter in the parent's shared memory and no exit counted as a crash (E),
# the signal table (F); then a RubyTempDir the child can't write (G), and a
# virtual host's app, its watcher and its socket (H, test/supervisor/root.rb).
# --dotenv SO, more than once if need be: a mod_dotenv for H's root-only .env;
# without one that tells Define where its line stands, that row says SKIP.
# --setup first creates the modrb-test user and group and installs the staged
# Ruby (~/stage/ruby-opt, built with --prefix=/opt/ruby/4.0.9: the vault's
# "mod_rb building", Linux install steps).
#
# Uses 127.0.0.1:8123 inside WSL only. Takes the machine-wide timing lock
# (C:\var\lock\timing.lock) and keeps out of the soak's daily window. Prints
# PASS/FAIL lines and "===== linux-root: all passed" or "N failed"; output also
# goes to --out (default /srv/modrb-test/linux-root.txt). Exits 1 on any FAIL.
set -u
[ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }
SETUP=0 OUTF=/srv/modrb-test/linux-root.txt DOTENV=()
while [ $# -gt 0 ]; do
  case $1 in
    --setup) SETUP=1; shift ;;
    --out) OUTF=$2; shift 2 ;;
    --dotenv) DOTENV+=(--dotenv "$2"); shift 2 ;;
    *) echo "usage: $0 [--setup] [--out FILE] [--dotenv SO]..." >&2; exit 2 ;;
  esac
done
ME=${SUDO_USER:-}
[ -n "$ME" ] && [ "$ME" != root ] || { echo "run it with sudo from your own account (SUDO_USER is the build user)"; exit 1; }
MEH=$(getent passwd "$ME" | cut -d: -f6)
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../../.." && pwd)
T=/srv/modrb-test
OPT_RUBY=/opt/ruby/4.0.9
export MRB_HTTPD=${MRB_HTTPD:-$MEH/opt/httpd-2.4.69}
BUILD=$MEH/build/mod_rb-linux-opt
export MRB_MODULE=$BUILD/mod_rb.so
export MRB_APP=$T/rails MRB_BUNDLE=$T/bundle
export MRB_DOCROOT=$T/htdocs # empty; httpd maps requests onto it (AS_ROOT)
CONF=$SRC/conf/mod_rb-railstest-linux.conf
H=$MRB_HTTPD/bin/httpd
RUBY=$OPT_RUBY/bin/ruby
ROWS=$T/rails/check/rows.rb
BASE=http://127.0.0.1:8123
DEFS=() LOG= FAILS=0

mkdir -p "$(dirname "$OUTF")"
exec > >(tee "$OUTF") 2>&1

say() { printf '%s\n' "$*"; }
step() { say ""; say "===== $* ($(date +%T))"; }
verdict() { [ "$1" = FAIL ] && FAILS=$((FAILS + 1)); say "$1 $2"; }
now() { date +%s.%N; }
since_t() { awk -v a="$1" -v b="$(now)" 'BEGIN { printf "%.2f", b - a }'; }
logsize() { stat -c %s "$LOG" 2>/dev/null || echo 0; }
from() { tail -c +$(($1 + 1)) "$LOG" 2>/dev/null; }
ppid_now() { cat "$MRB_RUN/httpd.pid" 2>/dev/null; }
kids() { local p; p=$(ppid_now); [ -n "$p" ] && ps -o pid= --ppid "$p" | tr -d ' ' | sort; }
start() { # start [extra args]: waits for a VM
  local off; off=$(logsize)
  "$H" -f "$CONF" "${DEFS[@]}" "$@" || { say "httpd failed to start"; return 1; }
  for _ in $(seq 1 160); do from "$off" | grep -aq 'mod_rb: [0-9]* worker threads' && return 0; sleep 0.25; done
  say "no VM within 40 s"; return 1
}
stop() {
  "$H" -f "$CONF" "${DEFS[@]}" -k stop 2>/dev/null
  for _ in $(seq 1 160); do [ -e "$MRB_RUN/httpd.pid" ] || return 0; sleep 0.25; done
  say "still running after 40 s; killing"; pkill -KILL -u modrb-test httpd; kill -KILL "$(ppid_now)" 2>/dev/null; rm -f "$MRB_RUN/httpd.pid"
}
setrun() { # setrun DIR: logs and pid there, spool owned by modrb-test, 0700
  export MRB_RUN=$1
  install -d -o "$ME" -g "$ME" -m 0755 "$MRB_RUN"
  rm -rf "$MRB_RUN/spool"; install -d -o modrb-test -g modrb-test -m 0700 "$MRB_RUN/spool"
  LOG=$MRB_RUN/error.log; : >"$LOG"
}

# --- the soak window and the timing lock -------------------------------------
# The soak's daily run (12:30) gets 12:20-12:45 to itself up to 2026-12-11;
# this run takes about 10 minutes, so it doesn't start after 12:05 there.
while [ "$(date +%Y%m%d)" -le 20261211 ] && [ "$(date +%H%M)" -ge 1205 ] && [ "$(date +%H%M)" -lt 1245 ]; do
  say "soak window: waiting until 12:45"; sleep 60
done
LOCKF=/mnt/c/var/lock/timing.lock
LOCKLINE="session=mod_rb-linux-root pid=$$ platform=wsl"
mkdir -p "$(dirname "$LOCKF")"
logged=0
until (set -o noclobber; printf '%s since=%s\n' "$LOCKLINE" "$(date +%FT%T%z)" >"$LOCKF") 2>/dev/null; do
  holder=$(cat "$LOCKF" 2>/dev/null)
  case $holder in
    "session=mod_rb-linux-root pid="*) # ours from a run that died?
      p=${holder#*pid=}; p=${p%% *}
      kill -0 "$p" 2>/dev/null || { say "timing lock: removing a dead run's lock ($holder)"; rm -f "$LOCKF"; continue; } ;;
  esac
  [ $logged = 0 ] && say "timing lock held by ${holder:-?}; waiting" && logged=1
  sleep 5
done
trap 'grep -q "^$LOCKLINE " "$LOCKF" 2>/dev/null && rm -f "$LOCKF"' EXIT

say "linux-root: revision $(svnversion "$SRC" 2>/dev/null || echo '?'), started $(date +%FT%T%z)"

# --- setup (once) ------------------------------------------------------------
if [ $SETUP = 1 ]; then
  step "A. account, Ruby, directories"
  getent group modrb-test >/dev/null || groupadd --system modrb-test
  id modrb-test >/dev/null 2>&1 || useradd --system -g modrb-test -d /nonexistent -M -s /usr/bin/nologin modrb-test
  id modrb-test
  if [ ! -x $OPT_RUBY/bin/ruby ]; then
    [ -x "$MEH/stage/ruby-opt$OPT_RUBY/bin/ruby" ] || { say "no staged Ruby in $MEH/stage/ruby-opt"; exit 1; }
    mkdir -p "$(dirname $OPT_RUBY)"
    cp -a "$MEH/stage/ruby-opt$OPT_RUBY" $OPT_RUBY
    chown -R root:root $OPT_RUBY
    chmod -R u=rwX,go=rX $OPT_RUBY
  fi
fi
id modrb-test >/dev/null 2>&1 || { say "no modrb-test account: run with --setup once"; exit 1; }
runuser -u modrb-test -- $RUBY -e 'require "openssl"; require "psych"; puts "modrb-test runs #{RUBY_DESCRIPTION}"' || exit 1
install -d -o "$ME" -g "$ME" -m 0755 $T

# --- B. build, app and bundle, as the invoking user ---------------------------
step "B. build, app and bundle (as $ME)"
runuser -u "$ME" -- env -i HOME="$MEH" SRC="$SRC" B="$BUILD" T="$T" APXS="$MRB_HTTPD/bin/apxs" OPT_RUBY="$OPT_RUBY" bash -eu -c '
  export PATH=$OPT_RUBY/bin:/usr/bin:/bin
  if [ ! -f "$B/build.ninja" ]; then
    cmake -S "$SRC" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DAPXS_EXECUTABLE="$APXS" -DRUBY_EXECUTABLE=$OPT_RUBY/bin/ruby >/dev/null
  fi
  cmake --build "$B" 2>&1 | grep -Ei "warning|error|Linking" || true
  echo "exports: $(nm -D --defined-only "$B/mod_rb.so" | awk "{print \$3}" | tr "\n" " ")"
  echo "module $(sha256sum "$B/mod_rb.so" | cut -c1-16), libruby $(ldd "$B/mod_rb.so" | grep -o "/[^ ]*libruby[^ ]*")"
  mkdir -p "$T/rails" "$T/bundle"
  rsync -a --delete --exclude tmp/ --exclude log/ --exclude .bundle/ "$SRC/test/rails/" "$T/rails/"
  mkdir -p "$T/rails/tmp/fixtures" "$T/rails/tmp/narrow" "$T/rails/log"
  cd "$T/rails"
  export BUNDLE_PATH=$T/bundle BUNDLE_WITH=crash
  lock=$(sha256sum Gemfile.lock)
  bundle check >/dev/null 2>&1 || bundle install --quiet
  bundle check
  # The children (modrb-test) can'"'"'t write the app: a lock Bundler wants to
  # change (a missing platform or checksum) would make every boot fail.
  if [ "$lock" != "$(sha256sum Gemfile.lock)" ]; then
    diff "$SRC/test/rails/Gemfile.lock" Gemfile.lock | head -20
    exit 3
  fi
'
rc=$?
if [ $rc = 3 ]; then
  verdict FAIL "Bundler changed the copied Gemfile.lock (diff above): a read-only app can't boot with it; add the platform with checksums (bundle lock --add-platform x86_64-linux; bundle lock --add-checksums) and commit the lock"
  say "===== linux-root: $FAILS failed"; exit 1
elif [ $rc != 0 ]; then
  verdict FAIL "the build/app/bundle part (as $ME) failed"; say "===== linux-root: $FAILS failed"; exit 1
fi
verdict PASS "Gemfile.lock unchanged by bundle check (the read-only app can boot)"
EXPORTS=$(nm -D --defined-only "$MRB_MODULE" | awk '{print $3}' | tr '\n' ' ')
[ "$EXPORTS" = "rb_module " ] && verdict PASS "exports: rb_module only" || verdict FAIL "exports: $EXPORTS"

# --- C. permissions for the child ---------------------------------------------
step "C. permissions for the child"
chmod -R go-w $T/rails # rsync carries drvfs's 777 modes
for d in tmp log; do
  chgrp -R modrb-test $T/rails/$d; chmod -R g+rwX $T/rails/$d
  find $T/rails/$d -type d -exec chmod g+s {} +
done
install -d -o root -g root -m 0755 "$MRB_DOCROOT"
runuser -u modrb-test -- test -r $T/rails/config.ru && runuser -u modrb-test -- test -x "$MRB_DOCROOT" &&
  verdict PASS "modrb-test can read the app and search $MRB_DOCROOT" || verdict FAIL "modrb-test can't read the app or search $MRB_DOCROOT"

# --- per MPM -----------------------------------------------------------------
rows_and_counter() { # rows_and_counter MPM
  local mpm=$1 off bad seq u crit
  step "D. $mpm: ownership, startup notices, every row"
  setrun $T/run-$mpm
  start || { verdict FAIL "$mpm: httpd didn't start"; stop; return; }
  ps -o user=,pid=,ppid=,comm= -C httpd | sed 's/^/  /'
  bad=$(ps -o user= --ppid "$(ppid_now)" | grep -vc '^modrb-test$')
  [ "$(ps -o user= -p "$(ppid_now)" | tr -d ' ')" = root ] && [ "$bad" = 0 ] &&
    verdict PASS "$mpm: parent root, children modrb-test" || verdict FAIL "$mpm: ownership"
  if grep -aq 'mod_rb: loaded app from' "$LOG"; then
    verdict PASS "$mpm: app loaded"
  else
    verdict FAIL "$mpm: app not loaded: $(grep -a 'mod_rb: loading app' "$LOG" | head -1 | sed -E 's/^\[[^]]*\] //' | cut -c1-300)"
  fi
  $RUBY "$ROWS" "$BASE/rbtest" --heavy --spool "$MRB_RUN/spool" --noroot "$BASE/norootrb" --error-log "$LOG" \
    >"$MRB_RUN/rows.txt"
  grep -E '^(FAIL|INFO)' "$MRB_RUN/rows.txt" | sed 's/^/  row /' # only verdicts start with PASS/FAIL
  local sum; sum=$(grep -E 'pass, .* fail' "$MRB_RUN/rows.txt" | tail -1)
  case $sum in *", 0 fail,"*) verdict PASS "$mpm rows: $sum" ;; *) verdict FAIL "$mpm rows: ${sum:-no summary}" ;; esac

  step "E. $mpm: the abort counter in the parent's shared memory"
  off=$(logsize)
  for _ in 1 2; do
    $RUBY "$ROWS" "$BASE/rbtest" --heavy --error-log "$LOG" --output-abort --only 'before an abort' | grep -E '^(PASS|FAIL)' | sed 's/^/  row /'
  done
  "$H" -f "$CONF" "${DEFS[@]}" -k graceful
  sleep 4
  $RUBY "$ROWS" "$BASE/rbtest" --heavy --error-log "$LOG" --output-abort --only 'before an abort' | grep -E '^(PASS|FAIL)' | sed 's/^/  row /'
  seq=$(from "$off" | grep -ao 'the app ended the Ruby VM ([^;]*; abort [0-9]' | grep -o '[0-9]$' | tr '\n' ' ')
  [ "$seq" = "1 2 1 " ] && verdict PASS "$mpm: aborts counted 1, 2, then 1 after a graceful restart" ||
    verdict FAIL "$mpm: aborts counted '${seq}' (want 1 2 1)"
  stop
  cp "$LOG" "$MRB_RUN/rows-error.log"
  u=$(grep -ac 'ended without a clean exit' "$LOG")
  crit=$(grep -acE ':(crit|alert|emerg)\]' "$LOG")
  say "  rb:error $(grep -ac 'rb:error' "$LOG"), AH00529 $(grep -ac AH00529 "$LOG"), core:error $(grep -ac 'core:error' "$LOG")"
  [ "$u" = 0 ] && [ "$crit" = 0 ] && verdict PASS "$mpm: 0 exits counted as crashes, 0 crit" ||
    verdict FAIL "$mpm: $u exits counted as crashes, $crit crit"
  grep -aE ':(crit|alert|emerg)\]' "$LOG" | cut -c1-200 | head -5
}

signals() { # signals MPM: the finding 17 table with a root parent
  local mpm=$1 act t0 old p gone newvm off pp left
  step "F. $mpm: signals (root parent, modrb-test children)"
  setrun $T/run-$mpm-sig
  for act in graceful restart graceful-stop stop kill-TERM-child; do
    start || { verdict FAIL "$mpm $act: httpd didn't start"; stop; continue; }
    old=$(kids); t0=$(now)
    off=$(logsize)
    case $act in
      graceful|restart)
        "$H" -f "$CONF" "${DEFS[@]}" -k $act
        for _ in $(seq 1 120); do
          gone=yes; for p in $old; do kill -0 $p 2>/dev/null && gone=no; done
          newvm=no; for p in $(kids); do from "$off" | grep -aq "pid $p:.*worker threads" && newvm=yes; done
          [ $gone = yes ] && [ $newvm = yes ] && break; sleep 0.25
        done
        [ $gone = yes ] && [ $newvm = yes ] && v=PASS || v=FAIL
        verdict $v "$mpm $act: old children gone $gone, new VM $newvm, $(since_t $t0) s"
        stop ;;
      graceful-stop|stop)
        pp=$(ppid_now)
        "$H" -f "$CONF" "${DEFS[@]}" -k $act
        for _ in $(seq 1 160); do kill -0 $pp 2>/dev/null || [ -n "$(pgrep -u modrb-test httpd)" ] || break; sleep 0.25; done
        left=$(pgrep -u modrb-test httpd | wc -l)
        kill -0 $pp 2>/dev/null && v=FAIL || v=PASS
        [ "$left" = 0 ] || v=FAIL
        verdict $v "$mpm $act: parent gone $(kill -0 $pp 2>/dev/null && echo no || echo yes), children left $left, $(since_t $t0) s"
        [ "$left" = 0 ] || pkill -KILL -u modrb-test httpd
        rm -f "$MRB_RUN/httpd.pid" ;;
      kill-TERM-child)
        p=$(echo "$old" | head -1)
        kill -TERM "$p"
        for _ in $(seq 1 20); do kill -0 "$p" 2>/dev/null || break; sleep 0.25; done
        if kill -0 "$p" 2>/dev/null; then
          # stock event ignores a TERM sent to a child (only the parent's pod ends it)
          [ "$mpm" = event ] && v=PASS || v=FAIL
          verdict $v "$mpm kill -TERM child $p: still running after 5 s (as stock event)"
        else
          sleep 2
          [ "$(kids | wc -l)" -ge 1 ] && v=PASS || v=FAIL
          verdict $v "$mpm kill -TERM child $p: exited in $(since_t $t0) s, children now $(kids | wc -l)"
        fi
        stop ;;
    esac
  done
  local se crit u
  se=$(grep -ac SignalException "$LOG"); crit=$(grep -acE ':(crit|alert|emerg)\]' "$LOG"); u=$(grep -ac 'ended without a clean exit' "$LOG")
  [ "$se" = 0 ] && [ "$crit" = 0 ] && [ "$u" = 0 ] && v=PASS || v=FAIL
  verdict $v "$mpm signals: SignalException lines $se, crit $crit, exits counted as crashes $u"
}

DEFS=(-D AS_ROOT)
rows_and_counter event
signals event
DEFS=(-D AS_ROOT -D PREFORK)
rows_and_counter prefork
signals prefork

# --- G. a RubyTempDir the child can't write -----------------------------------
step "G. RubyTempDir the child can't write (event)"
DEFS=(-D AS_ROOT)
setrun $T/run-badspool
chown root:root "$MRB_RUN/spool"; chmod 0700 "$MRB_RUN/spool"
start
head -c 300000 /dev/urandom >"$MRB_RUN/body.bin"
post=$(curl -s -o /dev/null -w '%{http_code}' --data-binary @"$MRB_RUN/body.bin" -H 'Content-Type: application/octet-stream' "$BASE/rbtest/heavy/raw")
get=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/rbtest/")
startup=$(grep -ac 'cannot create files in .* (RubyTempDir)' "$LOG")
grep -aE 'rb:(error|crit)' "$LOG" | sed -E 's/^\[[^]]*\] //' | cut -c1-200 | head -4
[ "$startup" -ge 1 ] && [ "$post" = 500 ] && [ "$get" = 200 ] && v=PASS || v=FAIL
verdict $v "bad RubyTempDir: startup error lines $startup, 300 KB upload $post, GET /rbtest/ $get"
stop

# --- H. a virtual host's app --------------------------------------------------
# The module and its programs where the account can reach them, root's, as an
# install has them; the tests too.
step "H. a virtual host's app: accounts, socket, a root-only .env"
P=$T/programs
rm -rf "$P" "$T/suptest"
install -d -o root -g root -m 0755 "$P" "$T/suptest"
install -o root -g root -m 0755 "$BUILD"/{mod_rb.so,mod_rb_test.so,modrb_host,modrb_watch,modrb_watch_test,modrb_host_test} "$P/"
for d in config supervisor watch; do
  install -d -m 0755 "$T/suptest/$d"
  install -m 0644 "$SRC/test/$d"/*.rb "$T/suptest/$d/"
done
for mpm in event prefork; do
  $RUBY "$T/suptest/supervisor/root.rb" modrb-test "$H" "$P/mod_rb.so" "$P/mod_rb_test.so" --mpm $mpm "${DOTENV[@]}" >"$T/app-$mpm.txt" 2>&1
  rc=$?
  while IFS= read -r l; do
    case $l in
      "PASS "*) verdict PASS "$mpm app: ${l#PASS }" ;;
      "FAIL "*) verdict FAIL "$mpm app: ${l#FAIL }" ;;
      *) say "  $l" ;;
    esac
  done <"$T/app-$mpm.txt"
  [ $rc = 0 ] || grep -q "^FAIL " "$T/app-$mpm.txt" || verdict FAIL "$mpm app: root.rb ended with $rc"
done

step "done"
say "httpd processes left: $(pgrep -f mod_rb-railstest-linux | wc -l)"
say "left in place: user/group modrb-test, $OPT_RUBY, $T (remove: userdel modrb-test; groupdel modrb-test; rm -rf $OPT_RUBY $T)"
say "===== linux-root: $([ $FAILS = 0 ] && echo 'all passed' || echo "$FAILS failed")"
[ $FAILS = 0 ]
