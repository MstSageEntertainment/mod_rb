#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 6: build modrb_watch, its test build and modrb_host in
# the Linux build (the one linux-rows.sh uses), check that modrb_watch has
# nothing of Ruby, httpd or APR, and run its tests (test/watch/rows.rb). Exits 1
# on a build warning/error or a test failure.
#
#   bash test/watch/linux-watch.sh [--asan | --boundary] [--only REGEX]
#
# --asan: modrb_watch built with AddressSanitizer (modrb_host as it is). The
# last line is "asan: no reports", or the reports' first lines and exit 1.
# --boundary: that check only.
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../test/watch/linux-watch.sh
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD.
set -u
export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}
MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
FILES="$SRC/src/watch.c $SRC/src/watch_out.c $SRC/src/log_entry.c $SRC/src/watch_linux.c"
MODE=${1:-}
case $MODE in --asan | --boundary) shift ;; *) MODE= ;; esac

if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
OUT=$(cmake --build "$BUILD" --target modrb_watch modrb_watch_test modrb_host modrb_host_test 2>&1)
CODE=$?
WARN=$(printf '%s\n' "$OUT" | grep -Ei 'warning|error' || true)
if [ $CODE -ne 0 ] || [ -n "$WARN" ]; then
  printf '%s\n' "$OUT"
  echo "FAIL linux build of modrb_watch (exit $CODE)"
  exit 1
fi
echo "built $BUILD/modrb_watch, no warnings"

# Each part must have read something: an empty result must not pass.
FOUND=$(
  H=$(gcc -M $FILES 2>/dev/null | tr -s ' \\' '\n')
  grep -q '/src/watch\.h$' <<<"$H" || echo "watch header: (reading them failed)"
  grep -E 'ruby|httpd|/ap[ru]?_|/apr|modrb_core|/host\.h|mod_rb\.h' <<<"$H" | sed 's/^/watch header: /'
  # Each of the three must have reached the header the parts share.
  [ "$(grep -c '/src/watch_os\.h$' <<<"$H")" = 3 ] || echo "watch header: (reading them failed)"
  S=$(nm -D --undefined-only "$BUILD/modrb_watch" | awk '{print $2}')
  grep -q '^signalfd' <<<"$S" || echo "watch symbol: (reading them failed)"
  grep -E '^(ap|apr|apu|rb|ruby)_' <<<"$S" | sed 's/^/watch symbol: /'
  L=$(readelf -d "$BUILD/modrb_watch" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p')
  grep -q '^libc\.' <<<"$L" || echo "watch library: (reading them failed)"
  grep -v '^libc\.' <<<"$L" | sed 's/^/watch library: /'
)
if [ -n "$FOUND" ]; then
  printf '%s\nFAIL boundary: modrb_watch\n' "$FOUND"
  exit 1
fi
echo "PASS boundary: modrb_watch has no Ruby, httpd or APR header or symbol and needs libc only"
[ "$MODE" = --boundary ] && exit 0

W=$BUILD/modrb_watch
T=$BUILD/modrb_watch_test
if [ "$MODE" = --asan ]; then
  DIR=$(mktemp -d)
  # The leak check attaches to the process, which PR_SET_DUMPABLE 0 forbids.
  export ASAN_OPTIONS="detect_leaks=0:log_path=$DIR/asan"
  FLAGS="-std=gnu99 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"
  gcc $FLAGS -o "$DIR/modrb_watch" $FILES &&
    gcc $FLAGS -DMODRB_WATCH_TEST -o "$DIR/modrb_watch_test" $FILES || exit 1
  W=$DIR/modrb_watch
  T=$DIR/modrb_watch_test
fi
ruby "$SRC/test/watch/rows.rb" "$W" "$T" "$BUILD/modrb_host" "$BUILD/modrb_host_test" "$@"
CODE=$?
[ "$MODE" = --asan ] || exit $CODE
if ls "$DIR"/asan.* >/dev/null 2>&1; then
  grep -hE 'ERROR:|SUMMARY:|runtime error' "$DIR"/asan.* | head -10
  echo "asan: $(ls "$DIR"/asan.* | wc -l) report(s) in $DIR"
  exit 1
fi
rm -rf "$DIR"
echo "asan: no reports"
exit $CODE
