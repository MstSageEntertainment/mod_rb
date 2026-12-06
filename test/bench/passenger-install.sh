#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Passenger into a private GEM_HOME (mise's shared Ruby untouched); no sudo.
set -e
export PATH="$HOME/.local/share/mise/installs/ruby/4.0.9/bin:$HOME/opt/httpd-2.4.69/bin:/usr/bin:/bin"
export GEM_HOME=$HOME/.cache/bench-gems GEM_PATH=$HOME/.cache/bench-gems
mkdir -p $GEM_HOME
echo "gems in mise before: $(gem list --no-versions 2>/dev/null | wc -l) (GEM_HOME view)"
env -u GEM_HOME -u GEM_PATH gem list --no-versions | wc -l > /tmp/mise-gems-before
gem install passenger --no-document 2>&1 | tail -3
P=$GEM_HOME/bin
$P/passenger-config --version
ls ~/opt/httpd-2.4.69/bin | grep -E 'apr|apu|apxs' | tr '\n' ' '; echo
$P/passenger-install-apache2-module --auto --languages ruby \
  --apxs2-path ~/opt/httpd-2.4.69/bin/apxs \
  --apr-config-path $(ls ~/opt/httpd-2.4.69/bin/apr-1-config 2>/dev/null || command -v apr-1-config) 2>&1 | sed 's/\x1b\[[0-9;]*m//g' | tail -40
echo "mise gems after: $(env -u GEM_HOME -u GEM_PATH gem list --no-versions | wc -l) (before $(cat /tmp/mise-gems-before))"
