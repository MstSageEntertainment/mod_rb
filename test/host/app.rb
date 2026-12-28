# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The app modrb_host's tests load (per-vhost apps, finding 4b): a Rack app
# dispatched by PATH_INFO, one route per behaviour the tests exercise. Plain
# Ruby, no gems. Every path the tests need comes from the environment, so no
# machine- or user-specific value is baked in.
#
#   /get         200, a small body
#   /echo        echoes the request body back
#   /large       320 KiB (five 64 KiB chunks, over the 256 KiB channel limit)
#   /slow        sleeps MODRB_HOST_SLOW_SECS (default 4), then a small body -
#                a request in flight long enough to be stopped mid-request
#                (the stop-in-flight test)
#   /stuck       as /slow, but no exception or kill gets through meanwhile: a
#                call that RubyTimeout can't end
#   /sendfile    X-Sendfile at MODRB_HOST_TEST_FILE
#   /raise       raises before the first byte
#   /bigheaders  response headers over the 1 MiB HEAD frame, and a 384 KiB
#                streamed body (the host must free a worker stuck on the
#                channel's room wait when the head cannot be encoded)
#   /logspam     many large rack.errors lines (MODRB_HOST_LOGSPAM_N, default
#                100) so the LOG queue fills and the dropped-lines report is
#                used
#   /topath      a body with to_path (refused) and each, so the host logs the
#                refusal at DEBUG (the log-level test)
#   /idle-gap    a streamed body: one chunk, then 10 s of silence
#   /idle-steps  a streamed body: five chunks 0.6 s apart
#   /flush-first a Streaming Body that flushes, waits 2 s, then writes
#   /raise-late  one chunk, which commits, then a raise
#   /rack-errors two rack.errors lines the client compares byte for byte
#   /abort       an exception raised into Ruby's main thread, which ends the VM
#   /kill        kills its own worker before the first byte
#   /kill-late   one chunk, which commits, then kills its own worker
#   /head/N      one response header, x-fill, of N bytes, and no body
#   /file/N      X-Sendfile at a path of N bytes that doesn't exist
#   /fds         writes where each open fd points to the report file (Linux)
#   /env         writes its environment to the report file, in hex
#   /child       starts a program that outlives this process, its pid to the
#                report file
#
# The report file is MODRB_HOST_REPORT. These two are asked from inside because
# on Linux no other process, root's apart, can read this one's memory or its
# /proc/PID/fd (PR_SET_DUMPABLE 0, host_main.c).

# MODRB_HOST_AT_EXIT: an at_exit that never returns, sleeping or stuck in a write
# to a stderr nobody reads (the watchdog test).
case ENV["MODRB_HOST_AT_EXIT"]
when "sleep" then at_exit { loop { sleep 60 } }
when "stderr" then at_exit { loop { $stderr.write("x" * 65_536) } }
end
raise "told to fail" if ENV["MODRB_HOST_FAIL_LOAD"]

# A body with each only, so not finite: its first chunk commits.
streamed = lambda do |&each|
  body = Object.new
  body.define_singleton_method(:each) { |&blk| each.call(blk) }
  [200, { "content-type" => "text/plain" }, body]
end

lambda do |env|
  case env["PATH_INFO"]
  when "/get"
    [200, { "content-type" => "text/plain" }, ["hi"]]
  when "/echo"
    [200, { "content-type" => "text/plain" }, [env["rack.input"].read]]
  when "/large"
    [200, { "content-type" => "text/plain" },
     Array.new(5) { "L" * (64 * 1024) }]
  when "/slow"
    # A request that takes a few seconds to answer, so the stop-in-flight test
    # can stop the host while it is in flight and watch it finish inside the
    # 20 s grace. The sleep is in the app (on its worker thread); the
    # connection thread waits for the response, so the request stays active.
    sleep((ENV["MODRB_HOST_SLOW_SECS"] || 4).to_f)
    [200, { "content-type" => "text/plain" }, ["slow-ok"]]
  when "/stuck"
    Thread.handle_interrupt(Object => :never) { sleep((ENV["MODRB_HOST_SLOW_SECS"] || 4).to_f) }
    [200, { "content-type" => "text/plain" }, ["unstuck"]]
  when "/sendfile"
    [200, { "x-sendfile" => ENV["MODRB_HOST_TEST_FILE"] }, []]
  when "/raise"
    raise "boom before the first byte"
  when "/bigheaders"
    [200, { "content-type" => "text/plain",
            "x-big" => "A" * (1200 * 1024) },
     Array.new(6) { "L" * (64 * 1024) }]
  when "/logspam"
    n = (ENV["MODRB_HOST_LOGSPAM_N"] || 100).to_i
    n.times { |i| env["rack.errors"].puts(format("logspam %d ", i) + ("x" * 7970)) }
    [200, { "content-type" => "text/plain" }, ["ok"]]
  when "/topath"
    # A body with to_path (a path that does not exist, so the FILE_OPEN is
    # refused) and with each (so the body still goes out through each). The
    # host logs the refusal at DEBUG; the log-level test runs this against a
    # default-level host (DEBUG filtered) and a --log-level debug host.
    body = Object.new
    body.define_singleton_method(:to_path) { "/nonexistent/modrb-host-topath" }
    body.define_singleton_method(:each) { |&blk| blk.call("topath-body") }
    body.define_singleton_method(:close) {}
    [200, { "content-type" => "text/plain" }, body]
  when "/logescape"
    # A body whose to_path carries the characters a log line must escape -
    # newline (0a), quote (22), backslash (5c) and bytes over 0x7f (c3 a9) -
    # plus each, so the body still goes out. The FILE_OPEN is refused (the
    # path does not exist), and the host logs the refusal at DEBUG with the
    # path escaped; the log-escape test compares the exact text. The bytes are
    # spelled out so the source needs no escapes.
    body = Object.new
    body.define_singleton_method(:to_path) do
      [0x2F, 0x70, 0x0A, 0x22, 0x5C, 0xC3, 0xA9].pack("C*").force_encoding("UTF-8")
    end
    body.define_singleton_method(:each) { |&blk| blk.call("logescape-body") }
    body.define_singleton_method(:close) {}
    [200, { "content-type" => "text/plain" }, body]
  when "/stream_errors"
    # A streamed body: after its first chunk (which commits the response) it
    # writes marked rack.errors lines - every eighth one ~7000 bytes, the rest
    # short - for a bounded 5000 lines. Committed, those go to modrb_log_error
    # on the host's stderr, sharing fd 2 with the app's own $stderr (the
    # log-atomic test). The count is bounded so the captured stderr stays a
    # file the driver can read; the interleaving shows up within the first
    # lines, so the run does not need to last any particular time.
    errors = env["rack.errors"]
    body = Object.new
    body.define_singleton_method(:each) do |&blk|
      blk.call("x" * (70 * 1024))
      blk.call(".")
      5000.times do |i|
        errors.puts("RKB#{i}" + ("z" * (i % 8 == 0 ? 7000 : 1900)) + "RKE#{i}")
      end
      blk.call("done")
    end
    body.define_singleton_method(:close) {}
    [200, { "content-type" => "text/plain" }, body]
  when "/stderr_spam"
    # Writes marked lines to the app's own $stderr - one string, one call per
    # line, every eighth ~7000 bytes and the rest short, 5000 lines bounded.
    # Ruby releases the GVL for the write, so these share fd 2 with
    # modrb_log_error's lines (the log-atomic test). sync keeps each write
    # immediate.
    $stderr.sync = true
    5000.times do |i|
      $stderr.write("APB#{i}" + ("y" * (i % 8 == 0 ? 7000 : 200)) + "APE#{i}\n")
    end
    [200, { "content-type" => "text/plain" }, ["done"]]
  when "/idle-gap"
    streamed.call { |out| out.call("first"); sleep 10; out.call("second") }
  when "/idle-steps"
    streamed.call { |out| 5.times { |i| sleep 0.6 if i > 0; out.call("s#{i}") } }
  when "/flush-first"
    body = Object.new
    body.define_singleton_method(:call) do |stream|
      stream.flush
      sleep 2
      stream.write("late")
      stream.close
    end
    [200, { "content-type" => "text/plain" }, body]
  when "/raise-late"
    streamed.call { |out| out.call("part"); raise "boom after the commit" }
  when "/rack-errors"
    # The same bytes are in host_test.c (rack_errors_line).
    env["rack.errors"].puts("tab\t\"quoted\" back\\slash 100% %s %n caf\u00e9")
    env["rack.errors"].write("R" * 8000 + "\n")
    [200, { "content-type" => "text/plain" }, ["ok"]]
  when "/abort"
    Thread.main.raise("abort from the app")
    [200, { "content-type" => "text/plain" }, ["aborting"]]
  when "/kill"
    Thread.current.kill
  when "/kill-late"
    streamed.call { |out| out.call("part"); Thread.current.kill }
  when "/fds"
    fds = Dir.children("/proc/self/fd").filter_map do |fd|
      File.readlink("/proc/self/fd/#{fd}")
    rescue Errno::ENOENT
      nil # the one the listing itself used
    end
    File.write(ENV.fetch("MODRB_HOST_REPORT"), fds.join("\n"))
    [200, { "content-type" => "text/plain" }, ["hi"]]
  when "/env"
    hex = ->(s) { s.unpack1("H*") }
    lines = ENV.map { |k, v| "var #{hex.call(k)} #{hex.call(v)}" }
    lines << "rubyopt #{$modrb_host_rubyopt}"
    if File.exist?("/proc/self/stat")
      # The block the process was started with, from memory: the environ file
      # is closed to the process itself too. env_start and env_end are fields 50
      # and 51 of proc_pid_stat(5); the split leaves out the first two.
      require "fiddle"
      from, to = File.read("/proc/self/stat").split(") ").last.split.values_at(47, 48).map(&:to_i)
      lines << "block #{hex.call(Fiddle::Pointer.new(from)[0, to - from])}"
    end
    File.write(ENV.fetch("MODRB_HOST_REPORT"), lines.join("\n"))
    [200, { "content-type" => "text/plain" }, ["hi"]]
  when "/child"
    pid = Process.spawn(ENV.fetch("MODRB_HOST_RUBY"), "-e", "sleep 120",
                        %i[in out err] => File::NULL)
    Process.detach(pid)
    File.write(ENV.fetch("MODRB_HOST_REPORT"), pid.to_s)
    [200, { "content-type" => "text/plain" }, ["hi"]]
  when %r{\A/head/(\d+)\z}
    [200, { "x-fill" => "F" * $1.to_i }, []]
  when %r{\A/file/(\d+)\z}
    [200, { "x-sendfile" => "/".ljust($1.to_i, "p") }, []]
  else
    [404, { "content-type" => "text/plain" }, ["nope"]]
  end
end
