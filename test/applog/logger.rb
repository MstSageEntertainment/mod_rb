# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# A log program for test/applog/rows.rb: logger.rb FILE [GO]. It adds its input
# to FILE. With GO it reads nothing until there is a file of that name.
#
# On Windows httpd's parent and its child each start one, and to append isn't
# atomic there: without the lock one overwrites what the other has just written.

to, go = ARGV
$stdin.binmode
sleep 0.05 until go.nil? || File.exist?(go)
lock = File.open("#{to}.lock", "w") # one of its own: on Windows FILE couldn't be read
File.open(to, "ab") do |f|
  f.sync = true
  loop do
    text = $stdin.readpartial(65_536)
    lock.flock(File::LOCK_EX)
    f.seek(0, IO::SEEK_END)
    f.write(text)
    lock.flock(File::LOCK_UN)
  end
rescue EOFError
  nil
end
