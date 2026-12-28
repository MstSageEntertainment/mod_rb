#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 4b: build modrb_host and its test client in the Linux
# build (the one linux-rows.sh uses) and run the host tests (test/host/rows.rb).
# Prints the compiler's warning lines, if any, then the tests' own lines; exits
# 1 on a build warning/error or a test failure.
#
#   bash test/host/linux-host.sh [--asan] [--only REGEX] [--ready-limit N] ...
#
# --asan (first): a build of its own with AddressSanitizer, longer limits, and,
# unless --only says otherwise, every test but slow-client (a 150 s pause). The
# last line is "asan: no reports", or the reports' first lines and exit 1.
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../test/host/linux-host.sh
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD.
set -u
export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
ASAN=
FLAGS=()
if [ "${1:-}" = --asan ]; then
  shift
  ASAN=1
  BUILD=${MRB_BUILD:-$HOME/build/mod_rb-asan}
  FLAGS=("-DCMAKE_C_FLAGS=-fsanitize=address -fno-omit-frame-pointer"
    "-DCMAKE_C_FLAGS_RELWITHDEBINFO=-O0 -g -DNDEBUG"
    "-DCMAKE_MODULE_LINKER_FLAGS=-fsanitize=address")
else
  BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}
fi

if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo "${FLAGS[@]}" \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
OUT=$(cmake --build "$BUILD" --target modrb_host modrb_host_test modrb_host_fail 2>&1)
CODE=$?
WARN=$(printf '%s\n' "$OUT" | grep -Ei 'warning|error' || true)
if [ $CODE -ne 0 ] || [ -n "$WARN" ]; then
  printf '%s\n' "$OUT"
  echo "FAIL linux build of modrb_host and its test programs (exit $CODE)"
  exit 1
fi
echo "built $BUILD/modrb_host and $BUILD/modrb_host_test, no warnings"
ROWS=("$SRC/test/host/rows.rb" "$BUILD/modrb_host" "$BUILD/modrb_host_test" "$SRC/test/host/app.rb")
[ -n "$ASAN" ] || exec ruby "${ROWS[@]}" "$@"

# Ruby scans the machine stack and leaves its own memory to the OS at exit, so
# the fake stack and the leak check are off. The quarantine keeps its default
# size (256 MB): a smaller one can miss a use-after-free. --no-memory: rows.rb's
# report_memory says why.
LOGS=$(mktemp -d)
export ASAN_OPTIONS="use_sigaltstack=0:detect_leaks=0:detect_stack_use_after_return=0:log_path=$LOGS/asan"
case " $* " in *" --only "*) ;; *) set -- --only '^(?!slow-client$)' "$@" ;; esac
ruby "${ROWS[@]}" --no-memory --ready-limit 180 --req-limit 180 "$@"
CODE=$?
if ls "$LOGS"/asan.* >/dev/null 2>&1; then
  grep -hE 'ERROR:|SUMMARY:' "$LOGS"/asan.* | head -10
  echo "asan: $(ls "$LOGS"/asan.* | wc -l) report(s) in $LOGS"
  exit 1
fi
rm -rf "$LOGS"
echo "asan: no reports"
exit $CODE
