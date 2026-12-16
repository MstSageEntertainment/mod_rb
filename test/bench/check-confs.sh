#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

W=$(readlink -f "$(dirname "$(readlink -f "$0")")/../../conf")
# httpd -t on every WSL variant; Passenger's version; the app copy's source.
export BENCH_CONF=$W BENCH_OUT=/tmp/bench-check; mkdir -p $BENCH_OUT
# The paths bench.rb passes the confs (see its linux block).
export BENCH_HTTPD_ROOT=$HOME/opt/httpd-2.4.69 BENCH_MODULE=$HOME/build/mod_rb-linux/mod_rb.so BENCH_APP=$HOME/bench/rails
export BENCH_SPOOL=$HOME/bench/spool BENCH_BUNDLE=$HOME/.cache/rbtest-bundle BENCH_PASSENGER=$HOME/.cache/bench-gems/gems/passenger-6.2.2
export BENCH_RUBY=$HOME/.local/share/mise/installs/ruby/4.0.9/bin/ruby
H=~/opt/httpd-2.4.69/bin/httpd
for a in "mod_rb-bench-linux-instance.conf -D INPROC -D A3" "mod_rb-bench-linux-instance.conf -D INPROC" "mod_rb-bench-linux-instance.conf" "mod_rb-bench-linux-front.conf" "mod_rb-bench-linux-front.conf -D TO_PUMA" "mod_rb-bench-linux-passenger.conf"; do
  set -- $a; echo "$a: $($H -t -f $W/$1 ${@:2} 2>&1 | tr '\n' ' ')"
done
GEM_HOME=~/.cache/bench-gems ~/.local/share/mise/installs/ruby/4.0.9/bin/ruby ~/.cache/bench-gems/gems/passenger-6.2.2/bin/passenger-config --version
ls -l ~/.cache/bench-gems/gems/passenger-6.2.2/buildout/apache2/mod_passenger.so | cut -c1-80
cat ~/bench/rails/.bench-source; svnversion "$(readlink -f "$W/..")"
