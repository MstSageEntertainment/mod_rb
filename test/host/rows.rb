# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The modrb_host tests (per-vhost apps, finding 4b): start the app process,
# drive it with the wire client (modrb_host_test), and check each behaviour -
# the response, and where a behaviour is about the host's own state, that too
# (the spool dir, open fds, stderr lines, timings). One line per test, PASS or
# FAIL, then a summary; exit 1 on any FAIL. Plain Ruby, no gems.
#
# No machine- or user-specific paths: the host, client and app are arguments,
# and every scratch file (socket, spool dir, test file, stderr capture) goes to
# the temp dir.
#
#   ruby test/host/rows.rb HOST_EXE CLIENT_EXE APP_RB [--only REGEX]
#                          [--ready-limit SECS] [--req-limit SECS]
#                          [--slow-pause SECS] [--load SECS] [--clients N]
#                          [--seed N] [--no-memory] [--environ FILE]
#
# HOST_EXE is the modrb_host binary (modrb_host_fail, the build whose thread
# creations and allocations can fail, must be beside it), CLIENT_EXE the
# modrb_host_test client, APP_RB the Rack app it loads. --only runs the tests
# whose name matches REGEX; the limits bound READY and each request (the
# memory-tool runs need more); --slow-pause is the slow-client stall in seconds
# (default 75 on Windows, 150 on Linux, where the host's effective give-up is
# ~2x its send timeout). The client bounds its own reads and writes with
# MODRB_HOST_TIMEOUT_MS. The load tests run only with --load, for that many
# seconds after a warm-up of about 5 minutes, with --clients at once (default
# 16) and the --seed they print; on Linux "load" measures at least 900 s, unless
# --no-memory is given.
# --no-memory prints the memory figures without checking them (report_memory).
# --environ FILE: "NAME=value" entries, each ended by a NUL; the test "environ",
# which runs only with it, starts a host with those and nothing else.

require "optparse"
require "securerandom"
require "tmpdir"
require "open3"
require "fileutils"
require "timeout"
require "socket"
require "etc"

$options = { only: nil, ready: 60, req: 30, slow_pause: nil, load: nil,
             clients: 16, seed: nil, ctrl_c: nil, memory: true, environ: nil }
OptionParser.new do |o|
  o.on("--only REGEX") { |v| $options[:only] = Regexp.new(v) }
  o.on("--ready-limit SECS", Integer) { |v| $options[:ready] = v }
  o.on("--req-limit SECS", Integer) { |v| $options[:req] = v }
  o.on("--slow-pause SECS", Integer) { |v| $options[:slow_pause] = v }
  o.on("--load SECS", Integer) { |v| $options[:load] = v }
  o.on("--clients N", Integer) { |v| $options[:clients] = v }
  o.on("--seed N", Integer) { |v| $options[:seed] = v }
  o.on("--no-memory") { $options[:memory] = false }
  o.on("--environ FILE") { |v| $options[:environ] = v }
  # Internal (Windows, the signals test): this process is alone on a console of
  # its own; send Ctrl+C there and write the result to FILE.
  o.on("--ctrl-c FILE") { |v| $options[:ctrl_c] = v }
end.parse!

HOST, CLIENT, APP = ARGV
abort "usage: ruby rows.rb HOST_EXE CLIENT_EXE APP_RB [options]" if
  HOST.nil? || CLIENT.nil? || APP.nil?

$stdout.sync = true
$fails = 0

def report(name, ok, detail = "")
  puts((ok ? "PASS " : "FAIL ") + name + (detail.empty? ? "" : " : " + detail))
  $fails += 1 unless ok
end

# A memory limit. Not checked with --no-memory, which the AddressSanitizer runs
# use: there it measures ASan, not the host. ASan keeps freed memory in a
# quarantine (256 MB by default, and a smaller one can miss a use-after-free),
# and about 190 bytes for every thread ever created (measured with GCC 16.2; a
# program that only makes threads grows the same), and the host makes one per
# connection. The runs without ASan check it.
def report_memory(name, grown, text)
  if $options[:memory]
    report(name, grown < 50 * MIB, text)
  else
    puts "SKIP #{name} : not checked (--no-memory); #{text}"
  end
end

def windows?
  RUBY_PLATFORM =~ /mingw|mswin|cygwin/ ? true : false
end

def monotonic
  Process.clock_gettime(Process::CLOCK_MONOTONIC)
end

# What modrb_host reads from its stdin before it starts (host_input.c has the
# layout): the token, on Windows the listener's data, and the variables that must
# not be in its environment block. count and version can be wrong on purpose.
def host_input(token, vars = {}, listener: NO_LISTENER, count: vars.size, version: 2)
  rest = [token].pack("H*") + [listener.bytesize].pack("N") + listener + [count].pack("N")
  vars.each do |k, v|
    rest << [k.bytesize].pack("N") << k.b << [v.bytesize].pack("N") << v.b
  end
  "modrbs".b + [version, rest.bytesize].pack("nN") + rest
end

# Where the listener isn't what is tested: data of the right size, all zero.
NO_LISTENER = (windows? ? "\0" * 628 : "").b.freeze # sizeof(WSAPROTOCOL_INFOW)

# The listening socket a host is given, as its supervisor will make it: it lives
# on when a host ends, for the next one. On Windows modrb_host_test holds it and
# makes the data each host opens its own copy from; on Linux a host gets it as
# fd 3.
class Listener
  attr_reader :path

  def initialize(path, backlog)
    @path = path
    if windows?
      @in, @out, @waiter = Open3.popen2(CLIENT, path, backlog.to_s, "listener")
      line = @out.gets.to_s.strip
      raise "listener: #{line}" unless line == "LISTENING"
    else
      @server = UNIXServer.new(path)
      @server.listen(backlog)
    end
  end

  def fds
    windows? ? {} : { 3 => @server }
  end

  def data(pid, kind = "listener")
    return "".b unless windows?
    @in.puts("#{kind} #{pid}")
    @in.flush
    line = @out.gets.to_s.strip
    raise "listener: #{line}" unless line =~ /\A\h{1256}\z/
    [line].pack("H*")
  end

  def close
    @server&.close
    @in&.close
    @waiter&.value
    @out&.close
  end
end

# A modrb_host process under test: its socket, pid, captured stderr and scratch
# dir. The host's own environment (env) and extra arguments (argv) are given at
# start; the app reads env (e.g. MODRB_HOST_TEST_FILE), so it belongs to the
# host, not to the client. #scenario runs the wire client against the socket and
# returns [ok, last line, seconds]; the client bounds itself with its own socket
# timeout, set from the limit.
class Host
  attr_reader :dir, :sock, :errlog, :token, :pid, :spool, :ready
  # RubyInputMemory in each REQUEST, in bytes; nil: the client's default.
  attr_accessor :memory

  # listener: one that several hosts share, with their token; without it the
  # host gets its own.
  def initialize(host_bin, app, spool: nil, listener: nil, token: nil)
    @host_bin = host_bin
    @app = app
    @spool = spool
    @dir = Dir.mktmpdir("modrb-host")
    @shared = listener
    @sock = listener ? listener.path : File.join(@dir, "h.sock")
    @errlog = File.join(@dir, "host.err")
    @report = File.join(@dir, "report")
    @token = token || SecureRandom.hex(32)
  end

  # Write the token and vars, hold stdin open (the supervisor's behaviour), and
  # wait for READY on the control channel. On Linux nothing is written before the
  # host has asked for it with one byte; a block given runs just before that
  # write. input: other bytes instead, and close: true closes stdin after them.
  # fds (Linux) and data (Windows, called with the pid) replace the listener; err
  # is another place for stderr; only: true gives it env and not this process's
  # environment. Returns the pid, or nil if READY did not come.
  def start(env, argv, ready_limit, vars: {}, input: nil, close: false, fds: nil,
            data: nil, err: @errlog, only: false)
    e = (only ? {} : ENV.to_h).merge("MODRB_HOST_REPORT" => @report).merge(env)
    argv = Array(argv)
    # The backlog is the host's --max-conns, 8 without it.
    at = argv.index("--max-conns")
    @listener = @shared || Listener.new(@sock, at ? argv[at + 1].to_i : 8)
    args = [@host_bin, @app, *argv]
    args += ["--spool-dir", @spool] if @spool
    sin_r, sin_w = IO.pipe
    sout_r, sout_w = IO.pipe
    @pid = Process.spawn(e, *args, { in: sin_r, out: sout_w, err: err, unsetenv_others: only }.merge(fds || @listener.fds))
    sin_r.close
    sout_w.close
    @sin = sin_w.binmode # kept open: written to once, then held
    @sout = sout_r

    q = Queue.new
    t = Thread.new do
      q << begin
        if windows? || @sout.read(1) == ">"
          yield if block_given?
          @sin.write(input || host_input(@token, vars, listener: (data || @listener.method(:data)).call(@pid)))
          close ? @sin.close : @sin.flush
          @sout.gets
        end
      rescue StandardError # it is gone, and with it the pipe
        nil
      end
    end
    t.join(ready_limit)
    line = q.empty? ? nil : q.pop
    t.kill if t.alive?
    @ready = line.to_s.strip
    @pid = line.to_s.split[1]&.to_i if line.to_s.start_with?("READY ")
    line.to_s.start_with?("READY ") ? @pid : nil
  end

  # The client's environment.
  def client_env(env = {})
    ENV.to_h.merge(@memory ? { "MODRB_HOST_INPUT_MEMORY" => @memory.to_s } : {}).merge(env)
  end

  # Run one client scenario. env is merged into the client's environment.
  def scenario(scen, limit: nil, env: {})
    limit ||= $options[:req]
    e = client_env(env)
    e["MODRB_HOST_TIMEOUT_MS"] = ((limit + 5) * 1000).to_s
    e["MODRB_HOST_SLOW_PAUSE"] = $options[:slow_pause].to_s if $options[:slow_pause]
    t0 = monotonic
    begin
      out, status = Open3.capture2(e, CLIENT, @sock, @token, scen)
      dt = monotonic - t0
      last = out.strip.split("\n").last.to_s
      [status.success? && out.include?("PASS"), last, dt]
    rescue StandardError => e
      [false, "client error: #{e.message}", monotonic - t0]
    end
  end

  def stderr
    File.exist?(@errlog) ? File.read(@errlog) : ""
  end

  # What the app says about its own process, from the route /fds or /env. Raises
  # when it did not answer: what it cannot confirm must never read as fine.
  def app_report(route)
    FileUtils.rm_f(@report)
    ok, detail, = scenario("get", env: { "MODRB_HOST_PATH" => route })
    raise "#{route}: #{detail}" unless ok
    File.readlines(@report, chomp: true)
  end

  # Count the host's open fds pointing into its spool dir (POSIX only: there the
  # spool file is unlinked at creation, so a leak shows as an open fd). Returns
  # nil on Windows, where there is no /proc.
  def spool_fd_count
    return nil if windows?
    raise "spool_fd_count: no spool dir" if @spool.nil?
    app_report("/fds").count { |target| target.start_with?(@spool) }
  end

  # The host's open-fd count (Linux, /proc) or handle count (Windows, via
  # Get-Process): the pool-freeclean test watches this for growth across many
  # connections. Raises when it cannot read it - a leak it cannot confirm must
  # never read as flat.
  def open_resource_count
    raise "open_resource_count: no host pid" if @pid.nil?
    if windows?
      out, st = Open3.capture2("powershell", "-NoProfile", "-Command",
                               "(Get-Process -Id #{@pid}).HandleCount")
      raise "open_resource_count: Get-Process exit #{st.exitstatus}" unless st.success?
      out.strip.to_i
    else
      app_report("/fds").size - 1 # without the socket of this request
    end
  end

  # The host's private memory in bytes, as { name => bytes }: the committed
  # private bytes on Windows; on Linux both the private writable mappings
  # (VmData, which counts a leaked buffer nobody wrote to) and the anonymous
  # pages in use (RssAnon). Raises when it cannot read it.
  def private_memory
    raise "private_memory: no host pid" if @pid.nil?
    if windows?
      out, st = Open3.capture2("powershell", "-NoProfile", "-Command",
                               "(Get-Process -Id #{@pid}).PrivateMemorySize64")
      raise "private_memory: Get-Process exit #{st.exitstatus}" unless
        st.success? && out.strip.to_i.positive?
      { "private" => out.strip.to_i }
    else
      txt = File.read("/proc/#{@pid}/status")
      %w[VmData RssAnon].to_h do |k|
        kb = txt[/^#{k}:\s+(\d+) kB/, 1] or raise "private_memory: no #{k}"
        [k, kb.to_i * 1024]
      end
    end
  end

  # How many of the host's Thread handles belong to threads that have exited
  # (Windows, finding 51).
  def dead_thread_handles
    script = File.expand_path("../rails/check/thread-handles.ps1", __dir__)
    out, st = Open3.capture2e("powershell", "-NoProfile", "-ExecutionPolicy",
                              "Bypass", "-File", script, "-ProcessId", @pid.to_s)
    m = out.strip.match(/\A(\d+) (\d+)\z/)
    raise "dead_thread_handles: #{out.strip[0, 200]}" unless st.success? && m
    { all: m[1].to_i, dead: m[2].to_i }
  end

  # Close stdin and wait for a clean stop. Returns [exit code or nil, killed?,
  # control-channel text]. stdout (@sout) is left open until cleanup: the host
  # writes STOPPED to it on the way out, and closing it early would SIGPIPE that
  # write. close_stdin: false waits for a host that stops for another reason.
  # A host ended by a signal gives "signal N" for the code.
  def stop(limit = 30, close_stdin: true)
    @sin&.close if close_stdin
    killed = false
    code = nil
    begin
      Timeout.timeout(limit) do
        status = Process.wait2(@pid)[1]
        code = status.exitstatus || "signal #{status.termsig}"
      end
      @pid = nil # reaped: cleanup must not signal a pid that may be reused
    rescue Timeout::Error
      killed = true
      begin
        Process.kill("KILL", @pid)
        Process.wait2(@pid)
      rescue StandardError
        nil
      end
    end
    ctrl = nil
    unless killed
      begin
        ctrl = @sout.read
      rescue StandardError
        ctrl = nil
      end
    end
    [killed ? nil : code, killed, ctrl]
  end

  # End it as a crash would, with nothing run on the way out.
  def crash
    Process.kill("KILL", @pid)
    Process.wait2(@pid)
    @pid = nil
  end

  def cleanup
    @listener&.close unless @shared
    @sin&.close
    @sout&.close
    if @pid
      begin
        Process.kill("KILL", @pid)
        Process.wait2(@pid)
      rescue StandardError
        nil
      end
    end
    FileUtils.remove_entry(@dir) if @dir && Dir.exist?(@dir)
  rescue StandardError
    nil
  end
end

# Start a host, run the block against it, then stop it and report the clean
# stop. env/argv configure the host process; spool: gives it a spool dir;
# memory: is its requests' RubyInputMemory.
def with_host(env = {}, argv = [], spool: nil, memory: nil)
  h = Host.new(HOST, APP, spool: spool)
  h.memory = memory
  pid = h.start(env, argv, $options[:ready])
  if pid.nil?
    report("host start", false, "no READY; stderr: #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
    return
  end
  yield h
  code, killed, ctrl = h.stop
  stopped = !killed && !code.nil? && ctrl.to_s.include?("STOPPED #{code}")
  detail = stopped ? "exit #{code.inspect}, STOPPED #{code}" :
                     "exit #{code.inspect}, STOPPED line missing or mismatched (#{ctrl.to_s.strip})"
  report("clean-stop", code == 0 && !killed && stopped, detail)
  h.cleanup
rescue StandardError => e
  report("test error", false, e.message)
  h&.cleanup
end

# Run one scenario and report it. Returns whether it passed.
def check(h, name, scen, limit: nil, env: {})
  ok, detail, = h.scenario(scen, limit: limit, env: env)
  report(name, ok, detail)
  ok
end

MIB = 1024.0 * 1024

# The growth between two private_memory samples: [largest growth in bytes,
# text for the report].
def memory_growth(from, to)
  grown = to.to_h { |k, v| [k, v - from.fetch(k)] }
  text = to.map do |k, v|
    format("%s %.1f -> %.1f MiB (%+.1f)", k, from[k] / MIB, v / MIB, grown[k] / MIB)
  end
  [grown.values.max, text.join(", ")]
end

# The first stderr line that is neither one whole rack.errors log line nor one
# whole app line - i.e. mixed by the two writers sharing fd 2. A rack line is
# "mod_rb: err: ...RKB<i>...RKE<i>" behind the level prefix; an app line is the
# raw "APB<i>...APE<i>" the app wrote to $stderr. Marker lines with anything
# else - two pairs, a pair split, or one source's markers behind the other's
# prefix - are the mixing this test is about. Nil when every marker line is
# whole. Lines without markers (startup notices) are not this test's concern.
# running: the host still writes, and a file read during a write can end in the
# middle of a line, so a last line without its newline is not judged. Once the
# host has stopped, such a line is a mixed one.
def first_mixed_line(txt, running:)
  txt.each_line do |ln|
    ended = ln.end_with?("\n")
    next if running && !ended

    rkb = ln.scan("RKB").size
    rke = ln.scan("RKE").size
    apb = ln.scan("APB").size
    ape = ln.scan("APE").size
    next if rkb.zero? && rke.zero? && apb.zero? && ape.zero?

    whole =
      if rkb.positive? || rke.positive?
        ln.start_with?("mod_rb: err: ") && rkb == 1 && rke == 1 &&
          apb.zero? && ape.zero?
      else
        ln.start_with?("APB") && apb == 1 && ape == 1 &&
          rkb.zero? && rke.zero?
      end
    return ln.chomp unless whole && ended
  end
  nil
end

# A failure's text, with the host's log kept where cleanup does not remove it.
def mixed_text(host, line)
  kept = File.join(Dir.mktmpdir("modrb-log-atomic"), "host.err")
  FileUtils.cp(host.errlog, kept)
  "mixed line: #{line[0, 110]}; log kept: #{kept}"
end

TESTS = []
def test(name, &body); TESTS << [name, body]; end

# A file for /sendfile to point at, shared by the tests that use it.
SENDFILE = File.join(Dir.mktmpdir("modrb-host-fx"), "sendfile.bin")
File.binwrite(SENDFILE, "SENDFILE-CONTENT" * 100)

# --- the tests ---------------------------------------------------------------

test "hello" do
  with_host({ "MODRB_HOST_TEST_FILE" => SENDFILE }) do |h|
    check(h, "get", "get")
    check(h, "echo", "echo")
    check(h, "large", "large")
    check(h, "sendfile", "sendfile")
  end
end

test "raise-before-commit" do
  with_host do |h|
    check(h, "raise", "raise")
    check(h, "healthy-after-raise", "get")
  end
end

test "gone-client" do
  with_host do |h|
    check(h, "disconnect", "disconnect")
    check(h, "healthy-after-disconnect", "get")
  end
end

test "oversized-headers" do
  # One worker: the worker that committed a body it cannot send must be freed,
  # or the next request is never answered.
  with_host({}, ["--threads", "1"]) do |h|
    check(h, "oversized", "oversized")
    check(h, "next-request", "get")
  end
end

test "log-queue-overflow" do
  with_host do |h|
    check(h, "logspam", "logspam")
  end
end

test "spool-leak" do
  Dir.mktmpdir("modrb-host-spool") do |spool|
    with_host(spool: spool, memory: 4096) do |h|
      posix = !windows?
      base = nil
      base_err = nil
      if posix
        begin
          base = h.spool_fd_count
        rescue StandardError => e
          base_err = e.message
        end
      end
      20.times { |i| check(h, "upload-#{i + 1}", "midupload") }
      sleep 0.5
      left = Dir.children(spool)
      report("spool dir", left.empty?, "#{left.size} file(s) left")
      if posix
        if base_err
          report("spool fds", false, "baseline could not be read: #{base_err}")
        else
          begin
            fds = h.spool_fd_count
            report("spool fds", fds - base == 0, "#{fds} open (baseline #{base})")
          rescue StandardError => e
            report("spool fds", false, "could not be read: #{e.message}")
          end
        end
      end
      check(h, "healthy", "get")
    end
  end
end

test "slow-client" do
  pause = $options[:slow_pause] || (windows? ? 75 : 150)
  with_host do |h|
    ok, detail, = h.scenario("slowclient", limit: pause + 45,
                             env: { "MODRB_HOST_SLOW_PAUSE" => pause.to_s })
    report("slow-client", ok, "#{detail} (#{pause}s pause)")
    check(h, "healthy", "get")
  end
end

test "accept-loop" do
  # --max-conns 2, ten clients x four requests at once (forty in all). Pre-fix
  # the accept loop slept a second at the cap even when a slot freed at once,
  # so this cost about twenty seconds; fixed, it wakes per freed slot. Every
  # client must succeed and the whole run must stay well under the pre-fix
  # cost - the bound is what makes the pre-fix host fail this test.
  clients = 10
  per = 4
  bound = 12
  with_host({}, ["--max-conns", "2"]) do |h|
    e = ENV.to_h.merge("MODRB_HOST_REPEAT" => per.to_s,
                       "MODRB_HOST_TIMEOUT_MS" => "65000")
    t0 = monotonic
    codes =
      Array.new(clients) do
        Thread.new do
          _out, status = Open3.capture2(e, CLIENT, h.sock, h.token, "repeat")
          status.exitstatus
        end
      end.map(&:value)
    dt = monotonic - t0
    ok = codes.all? { |c| c == 0 }
    report("accept-loop", ok && dt < bound,
           "#{clients}x#{per} requests in #{format('%.1f', dt)}s " \
           "(bound #{bound}s), exits #{codes.tally.inspect}")
    check(h, "healthy", "get")
  end
end

test "log-level" do
  # 1b: the level is checked at call time. A to_path refusal logs DEBUG; at
  # the default (notice) level that line is filtered - the body still arrives
  # through each and no DEBUG frame reaches the client - while at --log-level
  # debug it does. An X-Sendfile refusal logs ERR, at or below notice, so it
  # arrives either way.
  with_host({ "MODRB_HOST_TEST_FILE" => SENDFILE }) do |h|
    ok, detail, = h.scenario("topath", env: { "MODRB_HOST_EXPECT_DEBUG" => "0" })
    report("log-level default filters DEBUG", ok, detail)
    check(h, "sendfile-noroot ERR arrives", "sendfile-noroot")
  end
  with_host({ "MODRB_HOST_TEST_FILE" => SENDFILE }, ["--log-level", "debug"]) do |h|
    ok, detail, = h.scenario("topath", env: { "MODRB_HOST_EXPECT_DEBUG" => "1" })
    report("log-level debug passes DEBUG", ok, detail)
  end
end

test "log-atomic" do
  # 1c: fd 2 has two writers - modrb_log_error (rack.errors lines, written in
  # three calls before the fix) and the app's own $stderr (Ruby releases the
  # GVL for that write, io.c rb_io_blocking_region_wait). Eight threads at once
  # (--threads 8): four streaming requests writing marked rack.errors lines
  # after their commit, four writing marked $stderr lines in a tight loop,
  # short and ~7000 bytes. Every stderr line must be one whole rack.errors log
  # line or one whole app line. Run up to 60 s; stop at the first mixed line.
  h = Host.new(HOST, APP)
  pid = h.start({}, ["--threads", "8"], $options[:ready])
  if pid.nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
  else
    threads =
      Array.new(8) do |i|
        Thread.new do
          scen = i < 4 ? "stream-errors" : "stderr-spam"
          begin
            Open3.capture2(ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "95000"),
                           CLIENT, h.sock, h.token, scen)
          rescue StandardError
            nil
          end
        end
      end
    mixed = nil
    deadline = monotonic + 60
    while monotonic < deadline
      mixed = first_mixed_line(h.stderr, running: true)
      break if mixed
      break unless threads.any?(&:alive?)
      sleep 0.5
    end
    if mixed
      # Reproduced: stop the run at the first mixed line. Kill the host - the
      # clients' reads then fail and they exit on their own, so join them
      # rather than killing them mid-Open3 (which throws in their reader).
      begin
        Process.kill("KILL", h.pid)
      rescue StandardError
        nil
      end
      threads.each { |t| begin; t.join(5); rescue StandardError; nil; end }
      report("log-atomic", false, mixed_text(h, mixed))
      h.cleanup
    else
      threads.each { |t| begin; t.join(10); rescue StandardError; t.kill; end }
      code, killed, = h.stop
      txt = h.stderr
      n = txt.scan(/RKB\d+|APB\d+/).size
      mixed = first_mixed_line(txt, running: false)
      report("log-atomic", mixed.nil?,
             mixed ? mixed_text(h, mixed) : "no mixed line over the run; #{n} marker lines")
      report("clean-stop", code == 0 && !killed, "exit #{code.inspect}")
      h.cleanup
    end
  end
end

test "stop-in-flight" do
  # The stop path's two faces (HOST_DRAIN_MS = 20 s). A request in flight when
  # the host is stopped is given the grace to finish: one that ends inside 20 s
  # is answered in full and the host exits cleanly (exit 0, STOPPED 0). A client
  # that never reads keeps the host's connection thread blocked on its body
  # write (/large, 320 KiB, over the socket buffer - the same block the
  # slow-client test relies on), so the grace runs out and the host exits
  # STOPPED at ~20 s instead of hanging.
  #
  # Case 1 (graceful): /slow makes the app take a few seconds; the driver stops
  # the host while it is in flight, then the client reads the answer.
  h = Host.new(HOST, APP)
  pid = h.start({}, [], $options[:ready])
  if pid.nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
  else
    cli = Thread.new do
      begin
        Open3.capture2(ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000"),
                       CLIENT, h.sock, h.token, "stop-inflight")
      rescue StandardError
        nil
      end
    end
    sleep 1.0 # let /slow get in flight (the app sleeps 4 s) before the stop
    t0 = monotonic
    code, killed, ctrl = h.stop(30)
    dt = monotonic - t0
    out, status = cli.value
    answered = !out.nil? && status && status.success? && out.include?("PASS")
    clean = !killed && code == 0 && ctrl.to_s.include?("STOPPED 0")
    report("stop-in-flight answered + clean exit",
           answered && clean && dt < 20,
           "client #{answered ? 'answered' : 'no answer'}, exit #{code.inspect}, " \
           "killed #{killed}, #{format('%.1f', dt)}s, ctrl #{ctrl.to_s.strip}")
    h.cleanup
  end

  # Case 2 (never reads): /large to a client that never reads and holds the
  # socket open; the host's body write blocks, the grace runs out, and the host
  # exits STOPPED at ~20 s. The client is spawned as its own process so the
  # driver can kill it once the host has exited - it never reads, so it would
  # otherwise sleep out its bounded wait and linger.
  h = Host.new(HOST, APP)
  pid = h.start({}, [], $options[:ready])
  if pid.nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
  else
    cli_log = File.open(File.join(h.dir, "noread.out"), "wb")
    cli_pid = Process.spawn(ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000"),
                            CLIENT, h.sock, h.token, "stop-noread",
                            out: cli_log, err: cli_log)
    sleep 1.0 # let the request get in flight and the host block on its write
    t0 = monotonic
    code, killed, ctrl = h.stop(40)
    dt = monotonic - t0
    # ~20 s is the discriminator: an early exit means the write never blocked
    # and the grace was never exercised. The drain's own CRIT line confirms it.
    crit = h.stderr.include?("still running after")
    report("stop-in-flight never-reads exits STOPPED at ~20 s",
           !killed && dt >= 15 && ctrl.to_s.include?("STOPPED"),
           "exit #{code.inspect}, killed #{killed}, #{format('%.1f', dt)}s, " \
           "ctrl #{ctrl.to_s.strip}, drain CRIT #{crit}")
    begin
      Process.kill("KILL", cli_pid)
      Process.wait2(cli_pid)
    rescue StandardError
      nil
    end
    cli_log.close
    h.cleanup
  end
end

test "stop-queued" do
  # The stop path must not abandon work it has already taken. Requests that are
  # accepted - including ones still queued for a worker - are served during the
  # 20 s drain, and the host exits cleanly after them. --threads 2 with four
  # /slow clients (MODRB_HOST_SLOW_SECS=3): two are answered at once and two
  # wait in the queue; the driver stops the host while all four are taken, and
  # every one must still get its answer before the host exits 0. The pass
  # condition is exactly that: the accepted requests are served during the
  # window, and the exit is clean (not the drain's give-up path).
  h = Host.new(HOST, APP)
  pid = h.start({ "MODRB_HOST_SLOW_SECS" => "3" }, ["--threads", "2"],
                $options[:ready])
  if pid.nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
  else
    clients =
      Array.new(4) do
        Thread.new do
          begin
            Open3.capture2(ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000"),
                           CLIENT, h.sock, h.token, "stop-inflight")
          rescue StandardError
            nil
          end
        end
      end
    sleep 2.0 # let all four connect and be taken (two running, two queued)
    t0 = monotonic
    code, killed, ctrl = h.stop(30)
    dt = monotonic - t0
    outs = clients.map(&:value)
    served =
      outs.count { |o| o && o[1] && o[1].success? && o[0].include?("PASS") }
    clean = !killed && code == 0 && ctrl.to_s.include?("STOPPED 0")
    report("stop-queued served during drain + clean exit",
           served == 4 && clean && dt < 20,
           "#{served}/4 accepted requests served during the window, " \
           "exit #{code.inspect}, killed #{killed}, #{format('%.1f', dt)}s, " \
           "ctrl #{ctrl.to_s.strip}")
    h.cleanup
  end
end

# Values that look like nothing else, so finding one anywhere means it leaked.
MARK = "MARK#{SecureRandom.hex(8)}"

test "input" do
  # RubyPassEnv's variables come through stdin with the token. The app must see
  # each byte for byte, and none may be in the environment block the process was
  # started with, on its command line or in its log. Fake values only.
  vars = {
    "MODRB_T_SPACES" => "  #{MARK} two  spaces ",
    "MODRB_T_QUOTES" => "#{MARK} \"double\" 'single' `back` \\ $HOME %PATH% ${X}",
    "MODRB_T_LINES" => "#{MARK}\nsecond\r\nthird\n",
    "MODRB_T_UTF8" => "#{MARK} \u00e9 \u4e2d \u{1f511}",
    "MODRB_T_CONTROL" => "#{MARK}\x01\x1a\x7f=;#",
    "MODRB_T_LONG" => MARK + "x" * 30_000,
    "MODRB_T_BOTH" => "#{MARK} from stdin"
  }
  vars["MODRB_T_BYTES"] = "#{MARK}\xff\xfe".b unless windows? # there UTF-16
  # More than a pipe holds at once.
  600.times { |i| vars["MODRB_T_N#{i}"] = "#{MARK} #{i} ".ljust(1000, ".") }
  plain = "in the block #{SecureRandom.hex(4)}"
  h = Host.new(HOST, APP)
  before = nil
  pid = h.start({ "MODRB_T_PLAIN" => plain, "MODRB_T_BOTH" => plain }, [],
                $options[:ready], vars: vars) do
    # Asked for, nothing written yet: from here on no other process of this
    # user may read its memory or its environment (Linux).
    next if windows?
    before = begin
      File.binread("/proc/#{h.pid}/environ")
      "readable"
    rescue Errno::EACCES
      "refused"
    end
  end
  if pid.nil?
    report("input", false, "no READY; stderr: #{h.stderr.lines.last.to_s.strip[0, 200]}")
    h.cleanup
    next
  end
  unless windows?
    if Process.uid.zero?
      puts "SKIP input: /proc closed before anything is sent : root reads it anyway"
    else
      report("input: /proc closed before anything is sent", before == "refused", before.to_s)
    end
  end
  begin
    lines = h.app_report("/env").map { |l| l.split(" ", 2) }
  rescue StandardError => e
    report("input", false, e.message)
    h.cleanup
    next
  end
  seen = lines.filter_map { |k, v| v.split(" ", 2).map { |x| [x.to_s].pack("H*") } if k == "var" }.to_h
  vars.reject { |k, _| k.start_with?("MODRB_T_N") }.each do |k, v|
    report("input: #{k}", seen[k] == v.b, "#{seen[k]&.bytesize.inspect} of #{v.bytesize} bytes")
  end
  many = vars.count { |k, v| k.start_with?("MODRB_T_N") && seen[k] == v.b }
  report("input: 600 more", many == 600, many.to_s)
  report("input: one from the block", seen["MODRB_T_PLAIN"] == plain, seen["MODRB_T_PLAIN"].inspect)

  cmdline =
    if windows?
      Open3.capture2("powershell", "-NoProfile", "-Command",
                     "(Get-CimInstance Win32_Process -Filter 'ProcessId=#{pid}').CommandLine")[0]
    else
      File.binread("/proc/#{pid}/cmdline")
    end
  report("input: not on the command line",
         cmdline.include?("app.rb") && !cmdline.include?(MARK) && !cmdline.include?(h.token),
         "#{cmdline.bytesize} bytes")
  unless windows?
    block = [lines.assoc("block")[1]].pack("H*")
    report("input: not in the environment block",
           block.include?(plain) && !block.include?(MARK) && !block.include?(h.token),
           "#{block.bytesize} bytes, the plain one there #{block.include?(plain)}")
  end
  report("input: not in the log", !h.stderr.include?(MARK) && !h.stderr.include?(h.token))
  code, killed, = h.stop
  report("input: clean stop", code == 0 && !killed, "exit #{code.inspect}")
  h.cleanup
end

test "input-rubyopt" do
  # Set before Ruby starts, so Ruby itself reads it, whichever way it came.
  Dir.mktmpdir("modrb-host-opt") do |dir|
    File.write(File.join(dir, "opt.rb"), "$modrb_host_rubyopt = 'loaded'\n")
    opt = { "RUBYOPT" => "-r#{dir}/opt.rb" }
    { "the environment block" => [opt, {}], "stdin" => [{}, opt] }.each do |way, (env, vars)|
      h = Host.new(HOST, APP)
      if h.start(env, [], $options[:ready], vars: vars).nil?
        report("input-rubyopt through #{way}", false, "no READY; #{h.stderr.lines.last.to_s.strip[0, 200]}")
      else
        got = begin
          h.app_report("/env").grep(/^rubyopt /)
        rescue StandardError => e
          e.message
        end
        report("input-rubyopt through #{way}", got == ["rubyopt loaded"], got.inspect)
        h.stop
      end
      h.cleanup
    end
  end
end

test "input-refused" do
  # Input that is cut short or malformed: exit 1, one line with the reason and
  # never a name or value, no READY. Where the input is complete stdin stays
  # open, so its closing can't be what ends the host.
  tok = SecureRandom.hex(32)
  name = "MODRB_T_#{MARK}"
  one = { name => MARK }
  good = host_input(tok, one)
  head = ->(len) { "modrbs".b + [2, len].pack("nN") }
  at = 52 + NO_LISTENER.bytesize # where the first name's length is
  early = "it ends early"
  bad = "it is malformed"
  cases = {
    "nothing" => ["", early, true],
    "part of the header" => [good[0, 7], early, true],
    "the header only" => [good[0, 12], early, true],
    "part of the token" => [good[0, 30], early, true],
    "all but the last byte" => [good[0..-2], early, true],
    "a token line, as before" => ["#{tok}\n", "it is not startup input"],
    "another version" => [host_input(tok, one, version: 1), "it has another version"],
    "a length over the limit" => [head.call(1024 * 1024 + 1), "it is too large"],
    "the largest length" => [head.call(2**32 - 1), "it is too large"],
    "no room for a token" => [head.call(39) + "t" * 39, bad],
    "listener data past the end" => [good.dup.tap { |s| s[44, 4] = [good.bytesize].pack("N") }, bad],
    "the largest listener length" => [good.dup.tap { |s| s[44, 4] = "\xff".b * 4 }, bad],
    "more listener data than there is" => [host_input(tok, one, listener: "x".b * 1025), bad],
    "one variable too few" => [host_input(tok, one, count: 2), bad],
    "bytes left over" => [host_input(tok, one, count: 0), bad],
    "the largest count" => [host_input(tok, one, count: 2**32 - 1), bad],
    "a name past the end" => [good.dup.tap { |s| s[at, 4] = [good.bytesize].pack("N") }, bad],
    "the largest name length" => [good.dup.tap { |s| s[at, 4] = "\xff".b * 4 }, bad],
    "the largest value length" =>
      [good.dup.tap { |s| s[at + 4 + name.bytesize, 4] = "\xff".b * 4 }, bad],
    "an empty name" => [host_input(tok, { "" => MARK }), bad],
    "a name with =" => [host_input(tok, { "#{name}=X" => MARK }), bad],
    "a name with NUL" => [host_input(tok, { "#{name}\0" => MARK }), bad],
    "an empty value" => [host_input(tok, { name => "" }), bad],
    "a value with NUL" => [host_input(tok, { name => "#{MARK}\0x" }), bad],
    "bad after a good one" => [host_input(tok, { "#{name}_1" => MARK, "" => MARK }), bad]
  }
  if windows?
    cases["a value that isn't UTF-8"] = [host_input(tok, { name => "#{MARK}\xff".b }), "not valid UTF-8"]
    cases["a value over Windows' limit"] =
      [host_input(tok, { name => MARK.ljust(32_767, "x") }), "longer than Windows allows"]
  end
  cases.each do |what, (input, reason, close)|
    h = Host.new(HOST, APP)
    ready = h.start({}, [], $options[:ready], input: input, close: close || false)
    if ready
      report("input-refused: #{what}", false, "it started, READY sent")
      h.stop
    else
      code, killed, ctrl = h.stop(30, close_stdin: false)
      err = h.stderr
      report("input-refused: #{what}",
             !killed && code == 1 && !ctrl.to_s.include?("READY") &&
               err.lines.size == 1 && err.include?(reason) &&
               !err.include?(MARK) && !err.include?(tok),
             "exit #{code.inspect}, killed #{killed}, #{err.lines.size} line(s): " \
             "#{err.lines.first.to_s.strip[0, 160]}")
    end
    h.cleanup
  end
end

test "environ" do
  # The environment mod_rb built for a vhost's app (test/config/app_process.rb),
  # and nothing else but the report file's name: the host starts, serves, and
  # the app sees each value.
  given = File.binread($options[:environ]).force_encoding("UTF-8").split("\0").to_h { |e| e.split("=", 2) }
  h = Host.new(HOST, APP)
  if h.start(given, [], $options[:ready], only: true).nil?
    report("environ: starts", false, "no READY; stderr: #{h.stderr.lines.last.to_s.strip[0, 200]}")
    h.cleanup
    next
  end
  report("environ: starts", true)
  check(h, "environ: serves", "get")
  seen = h.app_report("/env").filter_map { |l| l.split[1, 2].map { |x| [x].pack("H*").force_encoding("UTF-8") } if l.start_with?("var ") }.to_h
  wrong = given.reject { |k, v| seen[k] == v || (windows? && seen.any? { |n, x| n.casecmp?(k) && x == v }) }
  report("environ: the app sees each value", wrong.empty?, "#{given.size - wrong.size} of #{given.size} #{wrong.keys.join(" ")}")
  report("environ: nothing of this process's own", ENV.keys.none? { |k| k.start_with?("MODRB_T_") && seen.key?(k) },
         "added by Ruby or the system: #{seen.keys.reject { |k| given.keys.any? { |g| g.casecmp?(k) } }.join(" ")}")
  code, killed, = h.stop
  report("environ: clean stop", code == 0 && !killed, "exit #{code.inspect}")
  h.cleanup
end

test "listener-turns" do
  # Three hosts in turn on one listener. Requests made while none runs wait for
  # the next one, also after a crash and across a host whose app doesn't load,
  # and the socket file is there throughout.
  Dir.mktmpdir("modrb-listener") do |dir|
    listener = Listener.new(File.join(dir, "l.sock"), 8)
    token = SecureRandom.hex(32)
    ask = lambda do
      e = ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000")
      Array.new(5) { Thread.new { Open3.capture2(e, CLIENT, listener.path, token, "get")[1].success? } }
        .tap { sleep 1 }
    end
    there = ->(after) { report("listener-turns: socket file after #{after}", File.exist?(listener.path)) }
    waiting = []
    hosts = lambda do |name, env = {}, &ending|
      h = Host.new(HOST, APP, listener: listener, token: token)
      up = h.start(env, [], $options[:ready])
      if up
        report("listener-turns: #{name} answers what waited", waiting.all?(&:value),
               "#{waiting.count(&:value)} of #{waiting.size}")
        check(h, "listener-turns: #{name} serves", "get")
      end
      ending.call(h, up)
      h.cleanup
    end
    hosts.call("the first") do |h, up|
      code, = h.stop
      report("listener-turns: the first exits", up && code == 0, "exit #{code.inspect}; #{h.stderr.lines.last.to_s.strip[0, 160]}")
    end
    there.call("a normal exit")
    waiting = ask.call
    hosts.call("the second") do |h, up|
      report("listener-turns: the second starts", !up.nil?, h.ready)
      h.crash if up
    end
    there.call("a crash")
    waiting = ask.call
    hosts.call("one that fails to load", { "MODRB_HOST_FAIL_LOAD" => "1" }) do |h, up|
      code, = h.stop(30, close_stdin: false)
      report("listener-turns: one that fails to load", up.nil? && code == 1 && h.stderr.include?("told to fail"),
             "exit #{code.inspect}")
    end
    there.call("a failed load")
    report("listener-turns: they still wait", waiting.all?(&:alive?), "#{waiting.count(&:alive?)} of 5")
    hosts.call("the third") do |h, up|
      code, = h.stop
      report("listener-turns: the third exits", up && code == 0, "exit #{code.inspect}")
    end
    there.call("the last exit")
    listener.close
  end
end

test "listener-made" do
  # wire_sock.c's own listener at fd 3 (Linux; on Windows every test uses it).
  next if windows?

  Dir.mktmpdir("modrb-listener") do |dir|
    path = File.join(dir, "l.sock")
    h = Host.new(HOST, APP, listener: Struct.new(:path).new(path))
    sin_r, sin_w = IO.pipe
    sout_r, sout_w = IO.pipe
    pid = Process.spawn(CLIENT, path, "8", "exec", HOST, APP, in: sin_r, out: sout_w, err: h.errlog)
    sin_r.close
    sout_w.close
    asked = sout_r.read(1) == ">"
    sin_w.binmode.write(host_input(h.token)) if asked
    up = asked && sout_r.gets.to_s.start_with?("READY ")
    ok, detail, = h.scenario("get") if up
    report("listener-made by host_sock_listen", up && ok, detail || h.stderr.lines.last.to_s.strip)
    sin_w.close
    code = Process.wait2(pid)[1].exitstatus
    report("listener-made: file left alone", up && code == 0 && File.exist?(path), "exit #{code.inspect}")
    h.cleanup
  end
end

test "listener-child" do
  # A program the app starts must not hold the listener. It outlives the host;
  # once the listener's maker has closed it too, nothing may be listening.
  Dir.mktmpdir("modrb-listener") do |dir|
    listener = Listener.new(File.join(dir, "l.sock"), 8)
    h = Host.new(HOST, APP, listener: listener)
    if h.start({ "MODRB_HOST_RUBY" => RbConfig.ruby }, [], $options[:ready]).nil?
      report("listener-child", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
      listener.close
    else
      child = h.app_report("/child").first.to_i
      connects = -> { h.scenario("connect", limit: 5).first }
      before = connects.call
      h.crash
      listener.close
      after = connects.call
      alive = windows? ? `tasklist /NH /FI "PID eq #{child}"`.include?(child.to_s) : File.exist?("/proc/#{child}")
      report("listener-child: a child of the app doesn't hold it", before && !after && alive,
             "listening before #{before}, after #{after}; the child runs #{alive}")
      Process.kill("KILL", child)
    end
    h.cleanup
  end
end

test "listener-refused" do
  # No listener, or something else in its place: exit 1, one line with the
  # reason, no READY. On Linux nothing secret is asked for either.
  Dir.mktmpdir("modrb-listener") do |dir|
    path = File.join(dir, "l.sock")
    listener = Listener.new(path, 8)
    missing = "it is missing"
    not_sock = "it is not a socket"
    not_listening = "it is not listening"
    not_unix = "it is not an AF_UNIX socket"
    open = []
    cases =
      if windows?
        me = Process.pid
        { "missing" => [->(_) { "".b }, missing],
          "data cut short" => [->(pid) { listener.data(pid)[0..-2] }, "its data is not valid"],
          "zeros" => [->(_) { NO_LISTENER }, "its data is not valid"],
          "noise" => [->(_) { "\xab".b * 628 }, "its data is not valid"],
          "made for another process" => [->(_) { listener.data(me) }, not_sock],
          "not listening" => [->(pid) { listener.data(pid, "bound") }, not_listening],
          "a TCP listener" => [->(pid) { listener.data(pid, "tcp") }, not_unix] }
      else
        bound = Socket.new(:UNIX, :STREAM)
        bound.bind(Addrinfo.unix(File.join(dir, "b.sock")))
        open = [bound, *UNIXSocket.pair, TCPServer.new("127.0.0.1", 0), File.open(File::NULL)]
        { "closed" => [:close, missing], "not listening" => [open[0], not_listening],
          "a connected socket" => [open[1], not_listening], "a TCP listener" => [open[3], not_unix],
          "a file" => [open[4], not_sock] }
      end
    cases.each do |what, (given, reason)|
      h = Host.new(HOST, APP, listener: listener)
      up = h.start({}, [], $options[:ready], **(windows? ? { data: given } : { fds: { 3 => given } }))
      code, killed, ctrl = h.stop(30, close_stdin: !up.nil?)
      err = h.stderr
      report("listener-refused: #{what}",
             up.nil? && !killed && code == 1 && ctrl.to_s.empty? && err.lines.size == 1 &&
               err.include?("listener") && err.include?(reason),
             "exit #{code.inspect}, killed #{killed}, READY #{!up.nil?}, #{err.lines.size} line(s): " \
             "#{err.lines.first.to_s.strip[0, 160]}")
      h.cleanup
    end
    open.each(&:close)
    listener.close
  end
end

test "ready-version" do
  # READY carries the build's version and revision. The client is from the same
  # build and says what they must be.
  want = Open3.capture2(CLIENT, "-", "-", "version")[0].strip
  with_host do |h|
    report("ready-version", want.match?(/\A\d+\.\d+\.\d+\S* \S+\z/) && h.ready == "READY #{h.pid} #{want}",
           "#{h.ready.inspect}, the build is #{want.inspect}")
  end
end

test "watchdog" do
  # A host that can't stop ends itself, here after 2 s instead of 30 (the test
  # build): exit 43 and one line. Also when that line can't be written, and when
  # it never got as far as serving.
  bin = HOST.sub(/modrb_host(\.exe)?\z/, 'modrb_host_fail\1')
  limit = { "MODRB_HOST_TEST_STOP_MS" => "2000" }
  sleeps = limit.merge("MODRB_HOST_AT_EXIT" => "sleep")
  Dir.mktmpdir("modrb-watchdog") do |dir|
    slow = File.join(dir, "slow.rb")
    File.write(slow, "sleep\n")
    ways = [["at_exit never returns", APP, sleeps, :stdin],
            ["the log is full", APP, limit.merge("MODRB_HOST_AT_EXIT" => "stderr"), :stdin],
            ["the app never loads", slow, limit, :stdin],
            ["a failed load whose at_exit never returns", APP, sleeps.merge("MODRB_HOST_FAIL_LOAD" => "1"), :self]]
    ways << ["at_exit never returns, TERM", APP, sleeps, :term] unless windows?
    ways.each do |what, app, env, stop|
      h = Host.new(bin, app)
      full = what.include?("full")
      err_r, err_w = IO.pipe if full
      loads = app == APP && stop != :self
      up = h.start(env, [], loads ? $options[:ready] : 3, **(full ? { err: err_w } : {}))
      if loads && up.nil?
        report("watchdog: #{what}", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
      else
        t0 = monotonic
        Process.kill("TERM", h.pid) if stop == :term
        code, killed, = h.stop(10, close_stdin: stop == :stdin)
        took = monotonic - t0
        lines = h.stderr.lines.grep(/not stopped 2 s after/)
        report("watchdog: #{what}",
               !killed && code == 43 && (full || lines.size == 1) && took < 6 && (stop == :self || took > 1.9),
               "exit #{code.inspect}, killed #{killed}, #{format('%.1f', took)} s, " \
               "#{lines.size} line(s): #{lines.first.to_s.strip}")
      end
      [err_r, err_w].compact.each(&:close)
      h.cleanup
    end
  end
end

test "many-conns" do
  # Parallel requests beyond the thread count and the connection cap: ten
  # clients at once, each a /large response, against the default --threads 4 and
  # --max-conns 8. Six are over the cap (they wait in the backlog) and all ten
  # are over the worker count (they queue), yet every request must be served -
  # none lost, none serialized into failure.
  clients = 10
  with_host do |h|
    e = ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000")
    codes =
      Array.new(clients) do
        Thread.new do
          _out, status = Open3.capture2(e, CLIENT, h.sock, h.token, "large")
          status.exitstatus
        end
      end.map(&:value)
    served = codes.count { |c| c == 0 }
    report("many-conns all served", served == clients,
           "#{served}/#{clients} clients served, exits #{codes.tally.inspect}")
    check(h, "healthy", "get")
  end
end

test "timeout" do
  # RubyTimeout: /slow's app sleeps longer than this request's timeout, so the
  # supervisor enforces the deadline mid-request - ModRb::Timeout is raised into
  # the worker before the app commits - and the answer is a FAIL, not a
  # head/body. MODRB_HOST_REQ_TIMEOUT sets the REQUEST's timeout (seconds); the
  # host's MODRB_HOST_SLOW_SECS makes /slow outlast it. A healthy request after
  # shows the worker is free again.
  with_host({ "MODRB_HOST_SLOW_SECS" => "5" }) do |h|
    ok, detail, = h.scenario("timeout", env: { "MODRB_HOST_REQ_TIMEOUT" => "2" })
    report("timeout FAILs mid-request", ok, detail)
    check(h, "healthy", "get")
  end
end

test "frame-out-of-order" do
  # A frame out of sequence - a BODY_END where the host expects its REQUEST -
  # is refused: the host closes that connection without a response, no crash and
  # no hang. The client's read ends, and the host still serves the next request.
  with_host do |h|
    ok, detail, = h.scenario("out-of-order")
    report("frame out of order closed", ok, detail)
    check(h, "healthy", "get")
  end
end

test "truncated-frame" do
  # A frame whose header declares more payload than is sent, then a hang-up: the
  # host's read ends mid-frame, so it closes that connection without a response -
  # no crash and no hang. The host must still serve the next request.
  with_host do |h|
    ok, detail, = h.scenario("truncated-frame")
    report("truncated frame handled", ok, detail)
    check(h, "healthy", "get")
  end
end

test "connect-close" do
  # A client that connects and hangs up at once, sending nothing: the host's
  # HELLO read ends with the peer closed, before the token is checked. The host
  # must take that as the end of the connection, never as a frame: there is no
  # payload to decode. Fifty of them, because a read of unset memory may not
  # crash every time. The host must survive all fifty, serve a normal request
  # after, and stop cleanly.
  with_host do |h|
    ok, detail, = h.scenario("connect-close")
    report("connect-close x50", ok, detail)
    check(h, "healthy", "get")
  end
end

test "silent-body" do
  # A client that goes silent in the middle of a body, past the host's 60 s
  # socket timeout: the timed-out read must end the connection, and must not be
  # taken for another piece of the body. Slow - it runs the 60 s timeout. The
  # host must serve a normal request after it and stop cleanly.
  with_host do |h|
    ok, detail, = h.scenario("silent-body", limit: 90)
    report("silent-body survived", ok, detail)
    check(h, "healthy", "get")
  end
end

# A request with a 1 s budget that no worker takes: answered with one warning
# (level 4) and FAIL 503.
BUDGET_SPENT = {
  "MODRB_HOST_REQ_TIMEOUT" => "1", "MODRB_HOST_WANT_LEVEL" => "4",
  "MODRB_HOST_WANT_LOG" => "mod_rb: no Ruby worker took the request within its budget"
}.freeze

test "timeout-while-queued" do
  # --threads 1: a slow request (/slow, 5 s) occupies the one worker; a second
  # request with a 1 s budget queues behind it. Its connection thread waits only
  # as long as the budget: at about 1 s the request is still unclaimed, so the
  # thread abandons it and answers FAIL 503 itself, while the worker is still
  # busy. The time is the check: an answer that comes only when the worker frees
  # (about 4 s later) means nothing abandoned the request. The time includes the
  # client's own start.
  with_host({ "MODRB_HOST_SLOW_SECS" => "5" }, ["--threads", "1"]) do |h|
    slow = Thread.new do
      begin
        Open3.capture2(ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000"),
                       CLIENT, h.sock, h.token, "stop-inflight")
      rescue StandardError
        nil
      end
    end
    sleep 1.0 # let the slow request be claimed by the one worker
    ok, detail, dt = h.scenario("budget-exhausted", env: BUDGET_SPENT)
    report("timeout-while-queued LOG, then FAIL 503 at ~1 s", ok && dt.between?(0.9, 2.5),
           "#{format('%.2f', dt)}s (want 0.9-2.5); #{detail}")
    slow.join
    check(h, "healthy", "get")
  end
end

test "nul-in-request" do
  # A REQUEST carrying an embedded NUL - in path_info, and in a header value
  # (a var) - is refused: the host closes the connection without a response.
  # Both are refused and the host stays healthy.
  with_host do |h|
    %w[path var].each do |where|
      ok, detail, = h.scenario("nul-request",
                               env: { "MODRB_HOST_NUL_WHERE" => where })
      report("nul-in-request (#{where}) refused", ok, detail)
    end
    check(h, "healthy", "get")
  end
end

test "pool-freeclean" do
  # 2,000 connections in sequence (the repeat scenario makes its own connection
  # per request): the host must free each connection's pool and socket. The
  # open-fd (Linux) / handle (Windows) count must stay at its baseline, and the
  # private memory must grow less than 50 MiB between the first 200 and all
  # 2,000: a pool holds two 1 MiB frame buffers and no fd, so a leaked one shows
  # only in the memory.
  with_host do |h|
    base = h.open_resource_count
    e1 = ENV.to_h.merge("MODRB_HOST_REPEAT" => "200",
                        "MODRB_HOST_TIMEOUT_MS" => "60000")
    _o1, s1 = Open3.capture2(e1, CLIENT, h.sock, h.token, "repeat")
    mid = h.open_resource_count
    mem_mid = h.private_memory
    e2 = ENV.to_h.merge("MODRB_HOST_REPEAT" => "1800",
                        "MODRB_HOST_TIMEOUT_MS" => "120000")
    _o2, s2 = Open3.capture2(e2, CLIENT, h.sock, h.token, "repeat")
    fin = h.open_resource_count
    ok = s1.success? && s2.success? && (mid - base).abs <= 16 &&
         (fin - base).abs <= 16
    report("pool-freeclean no growth", ok,
           "base #{base}, after 200 #{mid}, after 2000 #{fin}, " \
           "repeat exits #{s1.exitstatus}/#{s2.exitstatus}")
    grown, text = memory_growth(mem_mid, h.private_memory)
    report_memory("pool-freeclean memory", grown, "after 200 -> after 2000: #{text}")
    check(h, "healthy", "get")
  end
end

test "log-escape" do
  # The to_path of /logescape carries a newline, a quote, a backslash and bytes
  # over 0x7f. The FILE_OPEN is refused and the host logs it at DEBUG with the
  # path escaped exactly as ap_escape_logitem does; the escaped text must appear
  # verbatim (a raw newline or quote would end or fake the line).
  with_host({}, ["--log-level", "debug"]) do |h|
    e = ENV.to_h.merge("MODRB_HOST_TIMEOUT_MS" => "60000")
    out, status = Open3.capture2(e, CLIENT, h.sock, h.token, "logescape")
    served = status.success? && out.include?("PASS")
    report("logescape served", served, out.strip.split("\n").last.to_s)
    expected = [0x2F, 0x70, 0x5C, 0x6E, 0x5C, 0x22, 0x5C, 0x5C,
                0x5C, 0x78, 0x63, 0x33, 0x5C, 0x78, 0x61, 0x39].pack("C*")
    has = out.include?(expected)
    report("log-escape exact text", has,
           has ? "escaped path present" : "escaped path missing")
    check(h, "healthy", "get")
  end
end

test "log-level-startup" do
  # --log-level filters the host's own startup notices (modrb_log_error). At
  # emerg they are suppressed - the host still readies and serves; at debug they
  # appear. (Moved from the old smoke scripts.)
  with_host({}, ["--log-level", "emerg"]) do |h|
    check(h, "serves at emerg", "get")
    suppressed =
      !h.stderr.include?("loaded app") && !h.stderr.include?("worker threads")
    report("log-level emerg suppresses notices", suppressed,
           "notices present: #{!suppressed}")
  end
  with_host({}, ["--log-level", "debug"]) do |h|
    shown = h.stderr.include?("loaded app")
    report("log-level debug shows notices", shown, "'loaded app' present: #{shown}")
  end
end

test "held-us" do
  # held_us shortens the budget: /slow takes 3 s and RubyTimeout is 4 s, so it
  # fits; with 3 s already held by httpd only 1 s is left, and the app is
  # stopped then.
  with_host({ "MODRB_HOST_SLOW_SECS" => "3" }) do |h|
    ok, detail, dt = h.scenario("stop-inflight",
                                env: { "MODRB_HOST_REQ_TIMEOUT" => "4" })
    report("held-us none: answered", ok, "#{format('%.2f', dt)}s; #{detail}")
    ok, detail, dt = h.scenario("held", env: { "MODRB_HOST_REQ_TIMEOUT" => "4",
                                               "MODRB_HOST_HELD_MS" => "3000" })
    report("held-us 3 s: FAIL 500 at ~1 s", ok && dt.between?(0.9, 2.5),
           "#{format('%.2f', dt)}s (want 0.9-2.5); #{detail}")
    check(h, "healthy", "get")
  end
end

test "working" do
  # A worker that RubyTimeout can't stop: WORKING once, 1 s after it, so that
  # httpd goes on waiting; the answer comes when the worker is done. Not for an
  # ordinary timeout, without a RubyTimeout, or once the response has started
  # (the client refuses it after HEAD).
  with_host({ "MODRB_HOST_SLOW_SECS" => "4" }) do |h|
    run = lambda do |name, path, env, &want|
      out, st = Open3.capture2(h.client_env({ "MODRB_HOST_TIMEOUT_MS" => "30000", "MODRB_HOST_PATH" => path }.merge(env)),
                               CLIENT, h.sock, h.token, "working")
      m = out.match(/WORKING (\d+) after (\d+) ms, FAIL (\d+), status (\d+), the end after (\d+) ms/)
      report("working: #{name}", st.success? && m && want.call(*m.captures.map(&:to_i)), out.strip.lines.first(2).map(&:strip).join(" | "))
    end
    run.call("a worker that can't be stopped: once, then its answer", "/stuck", { "MODRB_HOST_REQ_TIMEOUT" => "1" }) do |n, at, fail, _, fin|
      n == 1 && at.between?(1900, 2900) && fail == 500 && fin >= 3900
    end
    run.call("the time httpd held the request counts", "/stuck", { "MODRB_HOST_REQ_TIMEOUT" => "3", "MODRB_HOST_HELD_MS" => "2500" }) do |n, at, fail, _, fin|
      n == 1 && at.between?(1400, 2400) && fail == 500 && fin >= 3900
    end
    run.call("an ordinary timeout: none", "/slow", { "MODRB_HOST_REQ_TIMEOUT" => "1" }) { |n, _, fail, _, fin| n.zero? && fail == 500 && fin < 2500 }
    run.call("no RubyTimeout: none", "/stuck", { "MODRB_HOST_REQ_TIMEOUT" => "0" }) { |n, _, _, status, _| n.zero? && status == 200 }
    run.call("a response that has started: none", "/idle-steps", { "MODRB_HOST_REQ_TIMEOUT" => "1" }) { |n, _, _, status, _| n.zero? && status == 200 }
    check(h, "healthy", "get")
  end
end

test "idle-timeout" do
  # RubyIdleTimeout 1 s: a 10 s gap between two chunks ends the response broken
  # at about 1 s; five chunks 0.6 s apart, 2.4 s in all, arrive complete.
  with_host do |h|
    env = { "MODRB_HOST_IDLE_TIMEOUT" => "1" }
    ok, detail, dt = h.scenario("idle-gap", env: env)
    report("idle-timeout END BROKEN at ~1 s", ok && dt.between?(0.9, 2.5),
           "#{format('%.2f', dt)}s (want 0.9-2.5); #{detail}")
    check(h, "idle-timeout gaps under the limit", "idle-steps", env: env)
    check(h, "healthy", "get")
  end
end

test "spool" do
  # A 3 MiB body, 4096 bytes of which may stay in memory. Half way through, the spool file
  # must exist (on Linux it has no name, so an open fd shows it); the app then
  # reads the body back, and the client compares every byte. Nothing is left.
  # Then the same body to the same host, whose REQUEST now allows 4 MiB: no file.
  Dir.mktmpdir("modrb-host-spool") do |spool|
    with_host(spool: spool, memory: 4096) do |h|
      count = -> { windows? ? Dir.children(spool).size : h.spool_fd_count }
      base = count.call
      up = Thread.new { h.scenario("spool") }
      sleep 1.5
      during = count.call
      ok, detail, = up.value
      report("spool file during the upload", during - base == 1,
             "#{during - base} (want 1)")
      report("spool read back", ok, detail)
      sleep 0.5
      report("spool file gone after", count.call == base && Dir.children(spool).empty?,
             "#{count.call - base} open, #{Dir.children(spool).size} file(s)")
      h.memory = 4 * 1024 * 1024
      up = Thread.new { h.scenario("spool") }
      sleep 1.5
      during = count.call
      ok, detail, = up.value
      report("spool: a request with a higher RubyInputMemory: in memory", ok && during == base,
             "#{during - base} file(s) (want 0); #{detail}")
    end
  end
end

# Let nobody create files in dir, or allow it again. On Windows a deny entry
# for Everyone (S-1-1-0) on adding files; the owner can still remove it.
def dir_writable(dir, yes)
  if windows?
    path = dir.tr("/", "\\")
    args = yes ? ["/remove:d", "*S-1-1-0"] : ["/deny", "*S-1-1-0:(WD,AD)"]
    out, st = Open3.capture2e("icacls", path, *args)
    raise "icacls: #{out.strip}" unless st.success?
  else
    File.chmod(yes ? 0o700 : 0o500, dir)
  end
  blocked = begin
    File.write(File.join(dir, "probe"), "")
    File.delete(File.join(dir, "probe"))
    false
  rescue SystemCallError
    true
  end
  raise "dir_writable: #{dir} is #{blocked ? 'not ' : ''}writable" if blocked == yes
end

test "spool-fail" do
  # A body that cannot be spooled: LOG with the reason, then FAIL 500, and the
  # host goes on serving. First with no spool directory at all, then with one
  # that stops being writable after it has been used, and is given back.
  with_host(memory: 4096) do |h|
    ok, detail, = h.scenario("spool-fail", env: { "MODRB_HOST_WANT_LOG" =>
      "larger than RubyInputMemory and no spool directory is usable" })
    report("spool-fail no spool dir: LOG and FAIL 500", ok, detail)
    check(h, "healthy", "get")
  end
  Dir.mktmpdir("modrb-host-spool") do |spool|
    with_host(spool: spool, memory: 4096) do |h|
      check(h, "spool-fail before: spooled", "spool")
      dir_writable(spool, false)
      begin
        out, st = Open3.capture2(
          h.client_env("MODRB_HOST_TIMEOUT_MS" => "30000", "MODRB_HOST_WANT_LOG" =>
            "could not spool the request body to #{spool}"),
          CLIENT, h.sock, h.token, "spool-fail"
        )
        status = out[/the reason 1, status (\d+)/, 1].to_i
        report("spool-fail not writable: LOG and FAIL 500",
               st.success? && status.positive?,
               "apr_status #{status}; #{out.lines.last.to_s.strip}")
        check(h, "healthy", "get")
      ensure
        dir_writable(spool, true)
      end
      check(h, "spool-fail writable again: spooled", "spool")
    end
  end
end

test "close-seen" do
  with_host do |h|
    check(h, "close-seen 5,000 times", "close-seen", limit: 120)
  end
end

test "abort-exit" do
  # An exception that reaches Ruby's main thread ends the VM; the host then
  # stops by itself (stdin stays open) with MODRB_HOST_EXIT_ABORT, 42, and says
  # so on the control channel.
  h = Host.new(HOST, APP)
  if h.start({}, [], $options[:ready]).nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
  else
    check(h, "abort-exit request answered", "abort")
    code, killed, ctrl = h.stop(30, close_stdin: false)
    report("abort-exit code and STOPPED", !killed && code == 42 &&
           ctrl.to_s.lines.last.to_s.strip == "STOPPED 42",
           "exit #{code.inspect}, killed #{killed}, ctrl #{ctrl.to_s.strip}")
    report("abort-exit socket file left alone", File.exist?(h.sock))
  end
  h.cleanup
end

test "failed-load" do
  # An app that does not exist and one that raises: exit 1, the reason on
  # stderr, no READY, the socket file left alone. stdin stays open, so nothing
  # else can be what ends the host.
  Dir.mktmpdir("modrb-host-load") do |dir|
    bad = File.join(dir, "raises.rb")
    File.write(bad, "raise \"boom while loading\"\n")
    { "missing" => [File.join(dir, "no-such-app.rb"), "no-such-app.rb"],
      "raises" => [bad, "boom while loading"] }.each do |name, (app, why)|
      h = Host.new(HOST, app)
      ready = h.start({}, [], $options[:ready])
      code, killed, ctrl = h.stop(30, close_stdin: false)
      reason = h.stderr.lines.find { |l| l.start_with?("mod_rb: err:") && l.include?(why) }
      report("failed-load (#{name})",
             ready.nil? && !killed && code == 1 && !reason.nil? &&
               !ctrl.to_s.include?("READY") && File.exist?(h.sock),
             "exit #{code.inspect}, READY #{!ready.nil?}, socket file there " \
             "#{File.exist?(h.sock)}, logged: #{reason.to_s.strip.split(": ", 4).last.to_s[0, 160]}")
      h.cleanup
    end
  end
end

test "signals" do
  if windows?
    # Ctrl+C goes to every process on a console, so the host gets a console of
    # its own: Start-Process gives a second copy of this script a new, hidden
    # one, and only that copy and its host are on it. "Ignore Ctrl+C" is
    # inherited from a parent that has it set, and the event is then never
    # delivered, so it is cleared first (SetConsoleCtrlHandler(NULL, FALSE)).
    Dir.mktmpdir("modrb-host-ctrl") do |dir|
      res = File.join(dir, "result")
      script = File.join(dir, "ctrl-c.ps1")
      q = ->(s) { "'" + s.gsub("'", "''") + "'" }
      args = [File.expand_path(__FILE__), HOST, CLIENT, APP, "--ctrl-c", res]
      File.write(script, <<~PS)
        $def = '[DllImport("kernel32.dll")] public static extern bool ' +
               'SetConsoleCtrlHandler(System.IntPtr h, bool add);'
        Add-Type -Namespace ModRb -Name Console -MemberDefinition $def
        [void][ModRb.Console]::SetConsoleCtrlHandler([IntPtr]::Zero, $false)
        $p = Start-Process #{q.call(RbConfig.ruby)} -WindowStyle Hidden -PassThru `
          -ArgumentList #{args.map { |a| q.call("\"#{a}\"") }.join(", ")}
        if (-not $p.WaitForExit(90000)) { $p.Kill(); exit 9 }
      PS
      _out, st = Open3.capture2e("powershell", "-NoProfile", "-ExecutionPolicy",
                                 "Bypass", "-File", script)
      text = File.exist?(res) ? File.read(res).strip : "no result (exit #{st.exitstatus})"
      report("signals Ctrl+C stops cleanly", text == "exit 0, ctrl STOPPED 0", text)
    end
  else
    # INT and TERM stop the host; the rest of the set is blocked in every
    # thread and must neither end it nor disturb a request.
    with_host do |h|
      %w[HUP QUIT ALRM USR1 USR2 WINCH].each do |sig|
        Process.kill(sig, h.pid)
        sleep 0.3
        check(h, "signals #{sig} ignored", "get")
      end
    end
    %w[INT TERM].each do |sig|
      h = Host.new(HOST, APP)
      if h.start({}, [], $options[:ready]).nil?
        report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
      else
        check(h, "signals before #{sig}", "get")
        Process.kill(sig, h.pid)
        code, killed, ctrl = h.stop(30, close_stdin: false)
        report("signals #{sig} stops cleanly",
               !killed && code == 0 && ctrl.to_s.strip == "STOPPED 0",
               "exit #{code.inspect}, killed #{killed}, ctrl #{ctrl.to_s.strip}")
      end
      h.cleanup
    end
  end
end

test "queue-full" do
  # The queue holds --max-conns entries, and an abandoned request leaves its
  # entry there until a worker takes it. One worker, kept busy; three requests
  # with a 1 s budget, one after another, are abandoned and fill the queue of
  # three; the next, with a 10 s budget, must be refused at once. That the
  # refusal is immediate is what tells it from an abandon.
  with_host({ "MODRB_HOST_SLOW_SECS" => "8" },
            ["--threads", "1", "--max-conns", "3"]) do |h|
    slow = Thread.new { h.scenario("stop-inflight") }
    sleep 1.0
    3.times do |i|
      ok, detail, dt = h.scenario("budget-exhausted", env: BUDGET_SPENT)
      report("queue-full abandoned #{i + 1}", ok && dt.between?(0.9, 2.5),
             "#{format('%.2f', dt)}s; #{detail}")
    end
    ok, detail, dt = h.scenario("budget-exhausted",
                                env: { "MODRB_HOST_REQ_TIMEOUT" => "10",
                                       "MODRB_HOST_WANT_LOG" => "mod_rb: request queue full" })
    report("queue-full LOG, then FAIL 503 at once", ok && dt < 0.8,
           "#{format('%.2f', dt)}s (want under 0.8); #{detail}")
    ok, detail, = slow.value
    report("queue-full slow request answered", ok, detail)
    check(h, "healthy", "get")
  end
end

test "refused" do
  # A refusal with a reason: the one worker is killed 11 times, one more than
  # the replacements allowed in 60 s, so none is alive. Each request then gets
  # its 503, and the host's own log says why once, counting the rest when it
  # stops.
  h = Host.new(HOST, APP)
  if h.start({}, ["--threads", "1"], $options[:ready]).nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
    next
  end
  11.times do |i|
    ok, detail, = h.scenario("kill")
    report("refused: kill #{i + 1}", ok, detail) unless ok
    limit = monotonic + 10
    sleep 0.05 while i < 10 && monotonic < limit &&
                     h.stderr.scan("started a replacement for worker").size <= i
  end
  sleep 0.05 until h.stderr.include?("deferred") || (limit ||= monotonic + 10) < monotonic
  3.times { |i| check(h, "refused 503 #{i + 1}", "budget-exhausted") }
  line = /refused 1 request\(s\) with 503: no live Ruby worker/
  report("refused logged once", h.stderr.scan(line).size == 1,
         h.stderr.lines.grep(/refused/).map(&:strip).join(" | "))
  code, = h.stop
  report("refused rest counted at the stop",
         code == 0 && h.stderr.match?(/refused 2 more request\(s\) with 503/),
         "exit #{code}; #{h.stderr.lines.grep(/more request/).last.to_s.strip}")
  h.cleanup
end

test "accept-fail" do
  # Out of file descriptors (Linux; prlimit is util-linux's): the listener stays
  # readable but accept fails. The host must wait, not spin, log it once, and
  # serve again once descriptors are free.
  next if windows?

  with_host({}, ["--max-conns", "64"]) do |h|
    n = h.open_resource_count + 4
    out, st = Open3.capture2e("prlimit", "--pid", h.pid.to_s, "--nofile=#{n}:#{n}")
    raise "prlimit: #{out.strip}" unless st.success?
    held = Array.new(8) { sleep 0.05; UNIXSocket.new(h.sock) } # 4 fit
    cpu = -> { File.read("/proc/#{h.pid}/stat").split(") ", 2)[1].split.values_at(11, 12).sum(&:to_i) }
    sleep 0.5
    from = cpu.call
    sleep 3
    share = (cpu.call - from) * 100.0 / Etc.sysconf(Etc::SC_CLK_TCK) / 3
    lines = h.stderr.lines.grep(/cannot accept/)
    report("accept-fail CPU stays low", share < 10, format("%.0f %% of a core", share))
    report("accept-fail logged once", lines.size == 1, "#{lines.size}: #{lines.first.to_s.strip}")
    held.each(&:close)
    check(h, "accept-fail serves again", "get", limit: 15)
    # A second shortage is a new one: it is logged again.
    held = Array.new(8) { sleep 0.05; UNIXSocket.new(h.sock) }
    sleep 0.5
    lines = h.stderr.lines.grep(/cannot accept/)
    report("accept-fail a second time, logged again", lines.size == 2, lines.size.to_s)
    held.each(&:close) # with_host then stops it
  end
end

test "thread-fail" do
  # Finding 52: a thread that cannot be created. Without the one that watches
  # stdin the host would never see its supervisor go; without the watchdog a
  # stop could take for ever; without the signal thread INT and TERM, which are
  # blocked, would do nothing. So none of them may start: exit 1, the reason on
  # stderr, no READY. stdin stays open, so nothing else can be what ends the
  # host.
  bin = HOST.sub(/modrb_host(\.exe)?\z/, 'modrb_host_fail\1')
  unless bin != HOST && File.exist?(bin)
    report("thread-fail", false, "no #{bin}")
    next
  end
  need = { "host_stdin_thread" => "stdin", "host_watchdog_thread" => "a stop" }
  need["host_sigwait_thread"] = "signals" unless windows?
  need.each do |func, what|
    h = Host.new(bin, APP)
    ready = h.start({ "MODRB_HOST_TEST_FAIL" => "#{func}=1" }, [], $options[:ready])
    if ready
      report("thread-fail #{what}: refuses to start", false, "it started, READY sent")
    else
      code, killed, ctrl = h.stop(30, close_stdin: false)
      line = h.stderr.lines.grep(/mod_rb host: could not start the thread/)
      report("thread-fail #{what}: refuses to start",
             !killed && code == 1 && !ctrl.to_s.include?("READY") &&
               line.size == 1 && line[0].include?(what),
             "exit #{code.inspect}, killed #{killed}, " \
             "stderr: #{line.first.to_s.strip}")
    end
    h.cleanup
  end

  # A connection's thread: that connection is closed, and logged once until a
  # thread starts again; the next failure is a new one.
  h = Host.new(bin, APP)
  if h.start({ "MODRB_HOST_TEST_FAIL" => "host_conn_entry=11011" }, [], $options[:ready]).nil?
    report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    h.cleanup
    next
  end
  logged = -> { h.stderr.lines.grep(/cannot start a thread for a connection/) }
  steps = Array.new(6) do
    ok, = h.scenario("get", limit: 10)
    [ok, logged.call.size]
  end
  report("thread-fail connection: closed, the next ones served",
         steps.map(&:first) == [false, false, true, false, false, true],
         "served: #{steps.map(&:first).inspect}")
  report("thread-fail connection: logged once each time it starts",
         steps.map(&:last) == [1, 1, 1, 2, 2, 2] &&
           logged.call.all? { |l| l.start_with?("mod_rb: err: ") },
         "lines after each: #{steps.map(&:last).inspect}; #{logged.call.first.to_s.strip}")
  code, killed, = h.stop
  report("thread-fail connection: clean stop", code == 0 && !killed, "exit #{code.inspect}")
  h.cleanup
end

test "buffers" do
  # A connection's two frame buffers start at 16 KiB and grow to the size of a
  # frame that needs more. The test build writes each large allocation down, so
  # what was allocated is compared as well as the answer. The length is checked
  # before anything is allocated, and before a HELLO's token nothing may grow.
  bin = HOST.sub(/modrb_host(\.exe)?\z/, 'modrb_host_fail\1')
  unless bin != HOST && File.exist?(bin)
    report("buffers", false, "no #{bin}")
    next
  end
  first = 16 * 1024
  most = 8 + 1024 * 1024
  start = lambda do |env, &body|
    h = Host.new(bin, APP)
    # The largest body stays in memory: spooling isn't what is tested here.
    h.memory = 4 * 1024 * 1024
    if h.start(env, [], $options[:ready]).nil?
      report("host start", false, "no READY; #{h.stderr.lines.last.to_s.strip}")
    else
      body.call(h)
      code, killed, = h.stop
      report("buffers clean stop", code == 0 && !killed, "exit #{code.inspect}")
    end
    h.cleanup
  end
  allocs = ->(h) { h.stderr.scan(/^TEST alloc (\d+)/).flatten.map(&:to_i) }
  run = lambda do |h, name, scen, size, want, type = 0|
    before = allocs.call(h).size
    ok, detail, = h.scenario(scen, env: { "MODRB_HOST_FRAME" => size.to_s,
                                          "MODRB_HOST_FRAME_TYPE" => type.to_s })
    got = allocs.call(h).drop(before)
    report("buffers #{name}", ok && got == want,
           "allocated #{got.inspect}#{" not #{want.inspect}" if got != want}; #{detail}")
  end

  start.call({ "MODRB_HOST_TEST_ALLOC" => "1" }) do |h|
    %w[body request head file].each do |kind|
      [first, first + 1, most].each do |size|
        run.call(h, "#{kind} frame of #{size}", "frame-#{kind}", size,
                 [first, first] + (size > first ? [size] : []))
      end
    end
    [most - 7, 2**32 - 1].each do |len|
      run.call(h, "length #{len}, over the limit", "raw-after-hello", len, [first, first], 2)
    end
    # Types 1 and 2 are HELLO and REQUEST; a HELLO's payload is 40 bytes.
    [[1, 41], [1, most - 8], [2, most - 8]].each do |type, len|
      run.call(h, "first frame of type #{type} with length #{len}", "raw-first",
               len, [first, first], type)
    end
    check(h, "buffers healthy", "get")
  end

  # No memory for a larger buffer: that request fails with the reason logged,
  # and the next one is served.
  start.call({ "MODRB_HOST_TEST_ALLOC_MAX" => "100000" }) do |h|
    %w[body head file request].each do |kind|
      ok, detail, = h.scenario("frame-#{kind}", env: { "MODRB_HOST_FRAME" => "200000",
                                                       "MODRB_HOST_WANT_LOG" => "mod_rb: no memory for" })
      lines = h.stderr.lines.grep(/no memory for/)
      # A REQUEST can't be answered, so its reason is in the process's own log.
      ok &&= lines.size == (kind == "request" ? 1 : 0)
      report("buffers can't grow: #{kind}", ok, "#{detail} #{lines.first.to_s.strip}")
      check(h, "buffers after that, the next request", "get")
    end
  end

  # Not even the first ones: the connection is closed, the process lives on.
  start.call({ "MODRB_HOST_TEST_ALLOC_MAX" => "10000" }) do |h|
    served = Array.new(2) { h.scenario("get", limit: 10).first }
    lines = h.stderr.lines.grep(/no memory for/)
    report("buffers none at all", served == [false, false] && lines.size == 2,
           "served #{served.inspect}; #{lines.size} line(s): #{lines.first.to_s.strip}")
  end
end

test "file-open-gone" do
  # The client leaves while the one worker waits for its FILE_OPEN answer. A
  # kill or a timeout cannot end that wait, so the connection thread must answer
  # it with an error; if it does not, the worker is lost and the next request
  # gets nothing.
  with_host({ "MODRB_HOST_TEST_FILE" => SENDFILE }, ["--threads", "1"]) do |h|
    %w[/sendfile /topath].each do |route|
      3.times do |i|
        check(h, "file-open-gone #{route} #{i + 1}", "file-open-gone",
              env: { "MODRB_HOST_FILE_PATH" => route }, limit: 10)
        ok, detail, dt = h.scenario("budget-exhausted", limit: 10,
                                    env: { "MODRB_HOST_REQ_TIMEOUT" => "3" })
        # That scenario passes on a 503: here it must not get one.
        report("file-open-gone #{route} #{i + 1}: the worker is free",
               !ok && detail.include?("status=200") && dt < 2,
               "#{format('%.2f', dt)}s; #{detail[/\(.*/]}")
      end
    end
    check(h, "healthy", "sendfile")
  end
end

test "poll-error" do
  with_host do |h|
    check(h, "poll-error is an error, not a timeout", "poll-error")
    check(h, "healthy", "get")
  end
end

test "spool-startup" do
  # What the spool message calls the startup lines: the directory, or that there
  # is none, or that it cannot be used.
  start = ->(spool) do
    text = nil
    with_host(spool: spool, memory: 4096) do |h|
      text = h.stderr
      ok, detail, = h.scenario(spool && Dir.exist?(spool) ? "spool" : "spool-fail",
                               env: { "MODRB_HOST_WANT_LOG" => "no spool directory is usable" })
      report("spool-startup body over the limit", ok, detail)
    end
    text.lines.grep(/spool/).map(&:strip)
  end
  Dir.mktmpdir("modrb-host-spool") do |dir|
    l = start.call(dir)
    report("spool-startup the directory", l.size == 1 && l[0].include?("notice") &&
           l[0].include?("large request bodies are spooled to #{dir}"), l.join(" | "))
    l = start.call(File.join(dir, "missing"))
    report("spool-startup not usable", l.size == 1 && l[0].include?("err") &&
           l[0].include?("cannot create files in the spool directory #{dir}/missing"), l.join(" | "))
  end
  l = start.call(nil)
  report("spool-startup none", l.size == 1 && l[0].include?("warning") &&
         l[0].include?("no spool directory"), l.join(" | "))
end

test "flush-first" do
  with_host do |h|
    check(h, "flush-first HEAD before the body", "flush-first")
    check(h, "healthy", "get")
  end
end

test "raise-after-commit" do
  with_host do |h|
    check(h, "raise-after-commit END BROKEN", "raise-late")
    check(h, "healthy", "get")
  end
end

test "rack-errors" do
  with_host do |h|
    check(h, "rack-errors intact in LOG frames", "rack-errors")
  end
end

test "kill-worker" do
  # Workers that kill themselves mid-request, before and after the commit: each
  # request is answered, each worker replaced. On Windows no handle to an
  # exited thread may remain (finding 51). Eight, because replacements are
  # limited to 10 in 60 s.
  with_host do |h|
    base = windows? ? h.dead_thread_handles : nil
    8.times do |i|
      check(h, "kill-worker #{i + 1}", i.even? ? "kill" : "kill-late")
      limit = monotonic + 10
      sleep 0.05 while h.stderr.scan("started a replacement for worker").size <= i &&
                       monotonic < limit
    end
    n = h.stderr.scan("started a replacement for worker").size
    report("kill-worker replaced", n == 8, "#{n} of 8")
    if windows?
      sleep 1
      now = h.dead_thread_handles
      report("kill-worker handles to exited threads", now[:dead].zero?,
             "#{now[:dead]} (before #{base[:dead]}); Thread handles " \
             "#{base[:all]} -> #{now[:all]}")
    end
    check(h, "healthy", "get")
  end
end

# --- the load tests (--load SECS) --------------------------------------------

LOAD_KEYS = %w[total ok 503 bad dropped again get large upload file topath].freeze

# Run the load clients for secs, and meanwhile kill a worker every few seconds
# (every is a Range to draw the pause from). Returns [totals, problems, kills,
# kills answered].
def run_load(h, secs, rng, every)
  Dir.mktmpdir("modrb-host-out") do |dir|
    outs = Array.new($options[:clients]) { |i| File.join(dir, i.to_s) }
    pids = outs.map do |o|
      e = h.client_env("MODRB_HOST_LOAD_SECS" => secs.to_s,
                         "MODRB_HOST_SEED" => rng.rand(1..2**48).to_s,
                         "MODRB_HOST_TIMEOUT_MS" => "60000")
      Process.spawn(e, CLIENT, h.sock, h.token, "load", out: o, err: o)
    end
    problems = []
    kills = 0
    answered = 0
    fin = monotonic + secs
    loop do
      nap = rng.rand(every)
      break if monotonic + nap >= fin
      sleep nap
      ok, detail, = h.scenario(rng.rand(2).zero? ? "kill" : "kill-late", limit: 60)
      kills += 1
      ok ? answered += 1 : problems << "kill: #{detail}"
    end
    hang = fin + 90
    pids.each_with_index do |pid, i|
      sleep 0.1 until (done = Process.wait2(pid, Process::WNOHANG)) || monotonic > hang
      if done.nil?
        Process.kill("KILL", pid)
        Process.wait2(pid)
        problems << "client #{i} hung"
      elsif !done[1].success?
        problems << "client #{i}: #{File.read(outs[i]).lines.grep(/BAD|FAIL/).first.to_s.strip}"
      end
    end
    sums = Hash.new(0)
    outs.each do |o|
      File.read(o)[/^LOAD (.*)$/, 1].to_s.scan(/(\S+)=(\d+)/) { |k, v| sums[k] += v.to_i }
    end
    [sums, problems, kills, answered]
  end
end

def report_load(name, sums, problems, kills, answered)
  whole = sums["total"].positive? && sums["bad"].zero? &&
          sums["ok"] + sums["503"] == sums["total"]
  report(name, problems.empty? && whole && kills.positive? && kills == answered,
         LOAD_KEYS.map { |k| "#{k} #{sums[k]}" }.join(", ") +
         "; #{answered}/#{kills} kills answered" +
         (problems.empty? ? "" : "; #{problems.first(4).join(' | ')}"))
end

# A crash or a sanitizer report on the host's stderr.
def report_no_crash(h)
  line = h.stderr.each_line.find { |l| l =~ /\[BUG\]|AddressSanitizer|runtime error:/ }
  report("load no crash report", line.nil?, line.to_s.strip[0, 160])
end

def with_load_host
  seed = $options[:seed] || Random.new_seed % 2**32
  puts "seed #{seed} (#{$options[:clients]} clients)"
  Dir.mktmpdir("modrb-host-spool") do |spool|
    with_host({ "MODRB_HOST_TEST_FILE" => SENDFILE }, spool: spool, memory: 65_536) { |h| yield h, Random.new(seed) }
  end
end

# Long enough for 40 kills at 6.2-6.8 s apart, which stays under 10 in 60 s.
LOAD_WARM = 290

# The shortest measured part on Linux when memory is checked. At about 700 MiB
# in use, glibc's heaps alone move both figures by 50 to 90 MiB, which over 300 s
# failed builds that don't leak. A longer run doesn't add to that, but a leak
# grows with it: 64 bytes a request come to several hundred MiB.
LOAD_LINUX = 900

test "load" do
  # First a warm-up of its own, with at least 40 workers killed: glibc keeps
  # freed memory in per-thread heaps, and takes about that many before it levels
  # off. Then everything is quiet and the handles (or fds) and memory are
  # counted; the load runs for --load seconds (on Linux at least LOAD_LINUX, for
  # the memory check) with a worker killed every 7-9 s; they are counted again.
  secs = $options[:load]
  secs = [secs, LOAD_LINUX].max if !windows? && $options[:memory]
  with_load_host do |h, rng|
    warm = run_load(h, LOAD_WARM, rng, 6.2..6.8)
    report_load("load warm-up", *warm)
    report("load warm-up kills", warm[2] >= 40, "#{warm[2]} (at least 40)")
    sleep 3
    res = h.open_resource_count
    mem = h.private_memory
    report_load("load", *run_load(h, [secs, 10].max, rng, 7.0..9.0))
    sleep 3
    fin = h.open_resource_count
    slack = windows? ? 16 : 2
    report("load #{windows? ? 'handles' : 'fds'}", fin - res <= slack,
           "#{res} -> #{fin} (at most +#{slack})")
    now = h.private_memory
    # On Linux both figures must grow past the limit: a leak raises both. Alone,
    # each moves by itself: RssAnon by 100 MiB and more as glibc returns freed
    # pages and takes them again, VmData by the 8 MiB stacks it keeps for reuse.
    grown = now.map { |k, v| v - mem.fetch(k) }.min
    report_memory("load memory", grown, memory_growth(mem, now)[1])
    if windows?
      dead = h.dead_thread_handles[:dead]
      report("load handles to exited threads", dead.zero?, dead.to_s)
    end
    report("load replacements not deferred", !h.stderr.include?("deferred"))
    report_no_crash(h)
    check(h, "healthy", "get")
  end
end

test "load-over" do
  # Over the limit: a kill every 0.2-0.6 s uses up the 10 replacements and then
  # the workers. Requests now get 503s, still one complete answer each, and
  # once the window has passed the host serves again.
  with_load_host do |h, rng|
    sums, *rest = run_load(h, [$options[:load] / 5, 30].max, rng, 0.2..0.6)
    report_load("load-over", sums, *rest)
    report("load-over 503s seen", sums["503"].positive?, sums["503"].to_s)
    report("load-over replacements deferred", h.stderr.include?("deferred"))
    report("load-over refusals logged", h.stderr.match?(/refused \d+ request\(s\) with 503: no live Ruby worker/))
    t0 = monotonic
    ok = false
    ok, = h.scenario("get") while !ok && monotonic - t0 < 90 && (sleep(1) || true)
    report("load-over serves again", ok, "#{format('%.0f', monotonic - t0)}s after the load")
    report_no_crash(h)
  end
end

# --- run ---------------------------------------------------------------------

if $options[:ctrl_c]
  got = false
  trap("INT") { got = true } # this process is on the console too
  h = Host.new(HOST, APP)
  text =
    if h.start({}, [], $options[:ready]).nil?
      "no READY; #{h.stderr.lines.last.to_s.strip}"
    elsif !h.scenario("get").first
      "the host did not answer before Ctrl+C"
    else
      Process.kill("INT", 0) # Windows: CTRL_C_EVENT for this console
      code, killed, ctrl = h.stop(30, close_stdin: false)
      if !got
        "Ctrl+C was not delivered on this console; nothing tested"
      elsif killed
        "the host did not stop"
      else
        "exit #{code}, ctrl #{ctrl.to_s.strip}"
      end
    end
  File.write($options[:ctrl_c], text)
  h.cleanup
  FileUtils.remove_entry(File.dirname(SENDFILE))
  exit 0
end

TESTS.reject! { |name, _| name.start_with?("load") } unless $options[:load]
TESTS.reject! { |name, _| name == "environ" } unless $options[:environ]

run = TESTS.select { |name, _| $options[:only].nil? || name =~ $options[:only] }
abort "rows.rb: --only #{$options[:only].source.inspect} matched no test" if run.empty?
run.each { |name, body| body.call }

FileUtils.remove_entry(File.dirname(SENDFILE))
puts($fails.zero? ? "ALL PASS" : "#{$fails} FAILED")
exit($fails.zero? ? 0 : 1)
