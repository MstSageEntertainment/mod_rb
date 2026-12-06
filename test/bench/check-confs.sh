#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

W=$(readlink -f "$(dirname "$(readlink -f "$0")")/../../conf")
# httpd -t on every WSL variant; Passenger's version; the app copy's source.
export BENCH_CONF=$W BENCH_OUT=/tmp/bench-check; mkdir -p $BENCH_OUT
H=~/opt/httpd-2.4.69/bin/httpd
for a in "mod_rb-bench-linux-instance.conf -D INPROC -D A3" "mod_rb-bench-linux-instance.conf -D INPROC" "mod_rb-bench-linux-instance.conf" "mod_rb-bench-linux-front.conf" "mod_rb-bench-linux-front.conf -D TO_PUMA" "mod_rb-bench-linux-passenger.conf"; do
  set -- $a; echo "$a: $($H -t -f $W/$1 ${@:2} 2>&1 | tr '\n' ' ')"
done
GEM_HOME=~/.cache/bench-gems ~/.local/share/mise/installs/ruby/4.0.9/bin/ruby ~/.cache/bench-gems/gems/passenger-6.2.2/bin/passenger-config --version
ls -l ~/.cache/bench-gems/gems/passenger-6.2.2/buildout/apache2/mod_passenger.so | cut -c1-80
cat ~/bench/rails/.bench-source; svnversion /mnt/c/Users/example/Projects/mod_rb
