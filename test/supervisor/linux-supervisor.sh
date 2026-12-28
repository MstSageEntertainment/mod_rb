#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 6: build mod_rb with its test build and programs in
# the Linux build (the one linux-rows.sh uses), check that the supervisor
# (src/app_sup.c, app_sup_linux.c) and app_conn.c have nothing of Ruby, and
# run its tests (test/supervisor/rows.rb) under event and prefork. Exits 1 on
# a build warning/error or a test failure.
#
#   bash test/supervisor/linux-supervisor.sh [--boundary | --rows NAME]
#     [--mpm event|prefork|worker] [--only REGEX]
#
# --boundary: that check only. --rows NAME: test/NAME/rows.rb instead: handoff
# (src/app_conn.c: requests to those apps), applog (their log lines), vhost
# (every row of the Rails test app against one) or abort (how a child ends for
# the main config's app or for httpd; under event, prefork and worker). --mpm:
# one MPM only.
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../test/supervisor/linux-supervisor.sh
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD.
set -u
export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}
MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
MODE= ROWS=supervisor MPMS="event prefork"
if [ "${1:-}" = --boundary ]; then MODE=$1; shift; fi
if [ "${1:-}" = --rows ]; then ROWS=$2; shift 2; fi
[ $ROWS = abort ] && MPMS="event prefork worker"
if [ "${1:-}" = --mpm ]; then MPMS=$2; shift 2; fi

if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
OUT=$(cmake --build "$BUILD" --target mod_rb mod_rb_test modrb_watch modrb_watch_test modrb_host modrb_host_test 2>&1)
CODE=$?
WARN=$(printf '%s\n' "$OUT" | grep -Ei 'warning|error' || true)
if [ $CODE -ne 0 ] || [ -n "$WARN" ]; then
  printf '%s\n' "$OUT"
  echo "FAIL linux build of mod_rb and its programs (exit $CODE)"
  exit 1
fi
echo "built $BUILD/mod_rb.so, mod_rb_test.so and the programs, no warnings"

# Each part must have read something: an empty result must not pass.
INC=$("$MRB_HTTPD/bin/apxs" -q INCLUDEDIR APR_INCLUDEDIR APU_INCLUDEDIR | tr ' ;' '\n\n' | grep '^/' | sort -u | sed 's/^/-I/')
FOUND=$(for F in app_sup app_sup_linux app_conn; do
  H=$(gcc -M $INC -I"$BUILD" "$SRC/src/$F.c" 2>/dev/null | tr -s ' \\' '\n')
  grep -q '/httpd\.h$' <<<"$H" || echo "supervisor header: (reading them failed)"
  grep -E '/ruby|rb_internal\.h' <<<"$H" | sed 's/^/supervisor header: /'
  T=$(gcc -E -P $INC -I"$BUILD" "$SRC/src/$F.c" 2>/dev/null | sed -E 's/"([^"\\]|\\.)*"/""/g')
  grep -q 'modrb_srv_cfg_t' <<<"$T" || echo "supervisor name: (preprocessing it failed)"
  grep -owE 'rb_[A-Za-z0-9_]+|RUBY_\w+|ruby_\w+|VALUE|Qnil|Qtrue|Qfalse|RSTRING_\w+|RB_\w+' <<<"$T" | grep -vx rb_module | sort -u | sed 's/^/supervisor name: /'
  S=$(nm --undefined-only "$BUILD/CMakeFiles/mod_rb.dir/src/$F.c.o" | awk '{print $2}')
  grep -q '^ap_log_error_' <<<"$S" || echo "supervisor symbol: (reading them failed)"
  grep -E '^(rb|ruby)_' <<<"$S" | grep -vx rb_module | sed 's/^/supervisor symbol: /'
done)
if [ -n "$FOUND" ]; then
  printf '%s\nFAIL boundary: app_sup.c, app_sup_linux.c, app_conn.c\n' "$FOUND"
  exit 1
fi
echo "PASS boundary: app_sup.c, app_sup_linux.c and app_conn.c have no Ruby header, name or symbol"
[ "$MODE" = --boundary ] && exit 0

CODE=0
for mpm in $MPMS; do
  echo "== $mpm"
  ruby "$SRC/test/$ROWS/rows.rb" "$MRB_HTTPD/bin/httpd" "$BUILD/mod_rb.so" "$BUILD/mod_rb_test.so" --mpm $mpm "$@"
  rc=$?
  echo "exit $rc"
  [ $rc = 0 ] || CODE=1
done
exit $CODE
