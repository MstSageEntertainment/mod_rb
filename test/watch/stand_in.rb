# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# stand_in.sh on Windows: in modrb_host's place, for what the real one doesn't
# do (rows.rb, modrb_watch's tests): stand_in.rb DIR MODE [VERSION REVISION].
# Each start adds its pid to DIR/starts. There modrb_host doesn't ask for its
# input. Its control channel is the handle after --control (src/watch.h).

require_relative "win32"

dir, mode, version, revision = ARGV
File.write(File.join(dir, "starts"), "#{$$}\n", mode: "a")
$stdin.binmode
control = ARGV[ARGV.index("--control") + 1].to_i
say = ->(text) { Win32.write(control, text) }
take = -> { $stdin.read(File.read(File.join(dir, "size")).to_i) }
ready = -> { say.call("READY #{$$} #{version} #{revision}\r\n") }

case mode
when "silent", "unread" then sleep 300 # never reads it
when "ready" then take.call; ready.call
when "partial" then take.call; say.call("READY #{$$}") # a line that never ends
when "long" then take.call; say.call("x" * 100_000 + "\r\n"); ready.call
when "exit" then take.call; ready.call; exit!(1)
when "handles" # says which ones it has before it opens any more
  File.write(File.join(dir, "up"), "")
  sleep 300
when "dump"
  File.binwrite(File.join(dir, "environ"), Win32.wide(Win32.GetEnvironmentStringsW, "\0\0\0\0").tr("\0", "\n"))
  File.binwrite(File.join(dir, "cmdline"), Win32.wide(Win32.GetCommandLineW, "\0\0"))
  list = "\0" * 256
  count = Win32.GetConsoleProcessList(list, 64)
  File.write(File.join(dir, "console"), list.unpack("L*").first(count).join("\n"))
  take.call
  ready.call
end
$stdin.read # until its stdin is closed
