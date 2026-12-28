#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# In modrb_host's place, for what the real one doesn't do (rows.rb, modrb_watch's
# tests): stand_in.sh DIR MODE [VERSION REVISION]. Each start adds its pid to
# DIR/starts. Its control channel is descriptor 4 (src/watch.h), here its stdout.
exec 1>&4 4>&-
dir=$1
echo $$ >> "$dir/starts"
take() { printf '>'; head -c "$(cat "$dir/size")" > /dev/null; }
case $2 in
silent) ;;                                   # never asks for its input
unread) printf '>' ;;                        # asks, and never reads it
other) printf 'hello\n' ;;                   # something else than the question
ready) take; printf 'READY %s %s %s\n' $$ "$3" "$4" ;;
partial) take; printf 'READY %s' $$ ;;       # a line that never ends
long) take; head -c 100000 /dev/zero | tr '\0' x; printf '\nREADY %s %s %s\n' $$ "$3" "$4" ;;
dump) cat /proc/$$/environ > "$dir/environ"; cat /proc/$$/cmdline > "$dir/cmdline"
  take; printf 'READY %s %s %s\n' $$ "$3" "$4" ;;
chain) # 40 processes, each with a session of its own and the next one's parent
  if [ -f "$dir/chain" ]; then
    for p in $(cat "$dir/chain"); do [ -d "/proc/$p" ] && echo "$p" >> "$dir/alive"; done
    echo checked >> "$dir/alive"
  else
    cat > "$dir/link.sh" <<'EOF'
echo $$ >> "$2/chain.new"
[ "$1" -gt 1 ] && { setsid sh "$0" $(($1 - 1)) "$2" & }
sleep 300 &
wait
EOF
    setsid sh "$dir/link.sh" 40 "$dir" > /dev/null 2>&1 &
    until [ "$(cat "$dir/chain.new" 2>/dev/null | wc -l)" -ge 40 ]; do sleep 0.05; done
    mv "$dir/chain.new" "$dir/chain"
    exit 9
  fi ;;
esac
case $2 in silent | unread) exec sleep 300 ;; esac
exec cat > /dev/null # until its stdin is closed
