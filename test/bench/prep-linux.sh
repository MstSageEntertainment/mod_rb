#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Copy the working copy's test/rails to WSL's own filesystem for the benchmark.
set -e
export PATH="$HOME/.local/share/mise/installs/ruby/4.0.9/bin:/usr/bin:/bin"
SRC=/mnt/c/Users/example/Projects/mod_rb/test/rails
mkdir -p ~/bench/rails ~/bench/spool ~/bench/results
if command -v rsync >/dev/null; then
  rsync -a --delete --exclude tmp/ --exclude log/ --exclude .bundle/ $SRC/ ~/bench/rails/
else
  rm -rf ~/bench/rails && mkdir -p ~/bench/rails
  (cd $SRC && tar --exclude=./tmp --exclude=./log --exclude=./.bundle -cf - .) | (cd ~/bench/rails && tar xf -)
fi
mkdir -p ~/bench/rails/tmp ~/bench/rails/log
echo "$(svnversion /mnt/c/Users/example/Projects/mod_rb 2>/dev/null || echo '?') (working copy, copied $(date '+%F %T'))" > ~/bench/rails/.bench-source
cat ~/bench/rails/.bench-source
cd ~/bench/rails && BUNDLE_PATH=$HOME/.cache/rbtest-bundle bundle check
ls ~/opt/httpd-2.4.69/modules | grep -E 'proxy\.so|proxy_http|mpm_event|alias|env\.so|reqtimeout' | tr '\n' ' '; echo
ls "/mnt/c/Program Files/PowerShell/7/pwsh.exe"
ruby -c "$(dirname "$(readlink -f "$0")")/bench.rb"
