#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 3: build the wire codec's test program in the Linux
# build (the one linux-rows.sh uses) and run it. Prints the compiler's warning
# lines, if any, then the test's own lines; exits 1 on a warning or a failure.
#
#   bash test/wire/linux-wire.sh
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../linux-wire.sh
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD.
set -u
export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}

if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
OUT=$(cmake --build "$BUILD" --target modrb_wire_test 2>&1)
CODE=$?
WARN=$(printf '%s\n' "$OUT" | grep -Ei 'warning|error' || true)
if [ $CODE -ne 0 ] || [ -n "$WARN" ]; then
  printf '%s\n' "$OUT"
  echo "FAIL linux build of modrb_wire_test (exit $CODE)"
  exit 1
fi
echo "built $BUILD/modrb_wire_test, no warnings"
"$BUILD/modrb_wire_test"
