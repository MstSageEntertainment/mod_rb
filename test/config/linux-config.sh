#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, findings 5a, 5b and 6: build mod_rb, its test build
# (mod_rb_test) and modrb_host in the Linux build (the one linux-rows.sh uses)
# and run a test file, pass_env.rb, vhost_app.rb or app_process.rb.
# Exits 1 on a build warning/error or a test failure.
#
#   bash test/config/linux-config.sh pass_env|vhost_app|app_process
#     [--dotenv SO]... [--only REGEX]
#
# From PowerShell: wsl.exe -d archlinux -- bash /mnt/c/.../test/config/linux-config.sh
# Overrides (environment): MRB_RUBY_BIN, MRB_HTTPD, MRB_BUILD.
set -u
export PATH="${MRB_RUBY_BIN:-$HOME/.local/share/mise/installs/ruby/4.0.9/bin}:/usr/bin:/bin"
SRC=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
MRB_HTTPD=${MRB_HTTPD:-$HOME/opt/httpd-2.4.69}
BUILD=${MRB_BUILD:-$HOME/build/mod_rb-linux}
TEST=${1:?pass_env, vhost_app or app_process}
shift

if [ ! -f "$BUILD/build.ninja" ]; then
  cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DAPXS_EXECUTABLE="$MRB_HTTPD/bin/apxs" -DRUBY_EXECUTABLE="$(command -v ruby)" >/dev/null || exit 1
fi
OUT=$(cmake --build "$BUILD" --target mod_rb mod_rb_test modrb_host modrb_host_test \
  $(grep -q '^build modrb_watch:' "$BUILD/build.ninja" && echo modrb_watch) 2>&1)
CODE=$?
WARN=$(printf '%s\n' "$OUT" | grep -Ei 'warning|error' || true)
if [ $CODE -ne 0 ] || [ -n "$WARN" ]; then
  printf '%s\n' "$OUT"
  echo "FAIL linux build of mod_rb/mod_rb_test (exit $CODE)"
  exit 1
fi
echo "built $BUILD/mod_rb.so and $BUILD/mod_rb_test.so, no warnings"
exec ruby "$SRC/test/config/$TEST.rb" "$MRB_HTTPD/bin/httpd" "$BUILD/mod_rb.so" "$BUILD/mod_rb_test.so" "$@"