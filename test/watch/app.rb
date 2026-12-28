# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The app that modrb_watch's tests run in the real modrb_host. MODRB_T_DIR is a
# directory it shares with the test:
#
#   plan     one line per start: what to do while loading (below; "ok" after
#            the last line)
#   starts   written: one line per start: pid, parent, session
#   children written: the pids of what it started
#   cmd      read ten times a second once loaded: what to do then
#
# Commands, in both: "exit N", "kill SIGNAL", "raise", "abort", "sleep SECS",
# "hang" (never ends by itself), "at-stop N" (its exit code once stopped),
# "at-exit SECS" (takes that long to end, then writes the file "at-exit"),
# "children" (one daemonized, one with setsid), "read FILE" (whether it can:
# written to the file "read").
# /report writes the open files, the blocked signals, and the SHA-1 of each
# variable's value (the first two on Linux).
#
# On Windows: "crash" (an access violation), "breakaway" (whether a child may
# leave the job: its pid or minus the error, to the file "breakaway"), and
# "children" are a detached one, one in a new process group and one of cmd's.

require "digest/sha1"

windows = RUBY_PLATFORM.match?(/mswin|mingw/)
require_relative "win32" if windows

dir = ENV.fetch("MODRB_T_DIR")
starts = File.join(dir, "starts")
start = File.exist?(starts) ? File.readlines(starts).size : 0
File.write(starts, "#{$$} #{Process.ppid} #{Process.getsid unless windows}\n", mode: "a")

run = lambda do |command|
  word, arg = command.split
  case word
  when "exit" then exit!(arg.to_i)
  when "kill" then Process.kill(arg, $$)
  when "crash" then Win32.TerminateProcess(Win32::SELF, 0xC0000005 - (1 << 32))
  when "breakaway"
    File.write(File.join(dir, "breakaway"), Win32.create("ping -n 300 127.0.0.1", Win32::CREATE_BREAKAWAY_FROM_JOB))
  when "raise" then raise "told to fail"
  when "abort" then Thread.main.raise("told to abort")
  when "sleep" then sleep(arg.to_f)
  when "hang" then at_exit { loop { sleep 60 } }
  when "at-exit"
    at_exit do
      sleep(arg.to_f)
      File.write(File.join(dir, "at-exit"), "done")
    end
  when "at-stop" then at_exit { exit!(arg.to_i) }
  when "read"
    got = File.read(arg) && "yes" rescue $!.class.name
    File.write(File.join(dir, "read"), got)
  when "children"
    pids = File.join(dir, "children")
    if windows
      ping = "ping -n 300 127.0.0.1"
      detached = Win32.create(ping, Win32::DETACHED_PROCESS)
      group = Process.spawn(ping, new_pgroup: true, out: File::NULL)
      cmd = Process.spawn("cmd /c #{ping}", out: File::NULL)
      File.write(pids, "#{detached}\n#{group}\n#{cmd}\n", mode: "a")
      next
    end
    system("sh", "-c", 'sleep 300 >/dev/null 2>&1 & echo $! >> "$0"', pids)
    system("sh", "-c", 'setsid sh -c \'echo $$ >> "$0"; exec sleep 300\' "$0" >/dev/null 2>&1 &', pids)
    sleep 0.02 until File.exist?(pids) && File.readlines(pids).size >= 2
  end
end

plan = File.join(dir, "plan")
(File.exist?(plan) ? File.readlines(plan, chomp: true)[start] : nil).to_s.split(";").each { |c| run.call(c) }

Thread.new do
  cmd = File.join(dir, "cmd")
  loop do
    if File.exist?(cmd)
      now = File.read(cmd)
      File.delete(cmd)
      now.split(";").each { |c| run.call(c) }
    end
    sleep 0.1
  end
end

lambda do |env|
  case env["PATH_INFO"]
  when "/slow" then sleep 3
  when "/report"
    fds = windows ? [] : Dir.children("/proc/self/fd").filter_map { |fd| "fd #{fd} #{File.readlink("/proc/self/fd/#{fd}")}" rescue nil }
    vars = ENV.map { |k, v| "var #{k} #{Digest::SHA1.hexdigest(v)}" }
    File.write(File.join(dir, "report"), (fds + vars << "cwd #{Dir.pwd}" << (windows ? "" : File.read("/proc/self/status")[/^SigBlk.*/])).join("\n"))
  end
  [200, { "content-type" => "text/plain" }, ["hi"]]
end
