# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# What modrb_watch's tests (rows.rb) need on Linux, and the rows for what only
# Linux has: the descriptors, signals, sessions and /proc.

require "fiddle"

STAND_IN = ["/bin/sh", File.expand_path("stand_in.sh", __dir__)].freeze
BASE_ENV = { "PATH" => ENV["PATH"], "ASAN_OPTIONS" => ENV["ASAN_OPTIONS"] }.freeze
NO_LISTENER = ""
OTHER_ENDS = { "kill SEGV" => /signal \d+/, "kill KILL" => /signal 9\b/ }.freeze
OTHER_HOSTS = { "something else than the question" => ["other"] }.freeze
NO_SUCH_HOST = "/no/such/modrb_host"
NOT_RUN = /can't run/
NO_DIR = /can't change/
KIDS = 2
KIDS_ARE = "a daemonized and a setsid child"

def alive?(pid)
  File.read("/proc/#{pid}/stat").split(") ").last[0] != "Z"
rescue SystemCallError
  false
end

LIBC = Fiddle.dlopen(nil)
def libc(name, args, ret = Fiddle::TYPE_INT)
  Fiddle::Function.new(LIBC[name], args, ret)
end
MEMFD = libc("memfd_create", [Fiddle::TYPE_VOIDP, Fiddle::TYPE_INT])
MMAP = libc("mmap", [Fiddle::TYPE_VOIDP, Fiddle::TYPE_LONG, Fiddle::TYPE_INT, Fiddle::TYPE_INT, Fiddle::TYPE_INT, Fiddle::TYPE_LONG], Fiddle::TYPE_VOIDP)

# The state word, as httpd's parent and children have it: a memfd without a
# name in the file system, read here through a read-only mapping of a second,
# read-only descriptor. history: [[time, value], ...], each change.
class State
  attr_reader :rw, :history

  def initialize
    @rw = File.for_fd(MEMFD.call("modrb_state", 1), "r+")
    @rw.truncate(4)
    @rw.pwrite([STARTING].pack("L"), 0)
    @ro = File.open("/proc/self/fd/#{@rw.fileno}", "r")
    @map = MMAP.call(nil, 4, 1, 1, @ro.fileno, 0)
    @history = [[now, read]]
    @thread = Thread.new do
      loop do
        v = read
        @history << [now, v] if v != @history.last[1]
        sleep 0.0005
      end
    end
  end

  def read = @map[0, 4].unpack1("L")
  def value = @history.last[1] # as last seen by the thread
  def values = @history.map(&:last)
  def close = @thread.kill
end

class Watch
  def open
    @listener = UNIXServer.new(@sock)
    @listener.listen(8)
    @gen_r, @gen = IO.pipe
    @ours, @theirs = UNIXSocket.pair
  end

  # Only the process that is to be the parent may call it.
  def spawn(parent: $$, fds: {}, err: [@log, "a"])
    @pid = Process.spawn(@env, @bin, "--name", @name, "--parent", parent.to_s, "--version", @build[0], "--revision", @build[1], *@options, "--", *@program,
                         { in: @theirs, out: File::NULL, err: err, 3 => @listener, 4 => @gen_r, 5 => @state.rw,
                           unsetenv_others: true, close_others: true }.merge(fds))
  end

  def asked?(limit = 5) = !!(@ours.wait_readable(limit) && @ours.read_nonblock(1, exception: false) == ">")
  def give(bytes = input(@token, @vars), only = bytes.bytesize) = @ours.write(bytes[0, only])

  def hang_up
    @theirs.close
    @ours.close
  end

  def retire = @gen.close
  def retired? = @gen.closed?
  def stop_host = Process.kill("TERM", host)
  def close = [@listener, @gen, @ours].each { |io| io.close unless io.closed? }

  def start(**)
    @spawned = $$
    spawn(**)
    @theirs.close
    @gen_r.close
    raise "it didn't ask for its input: #{log}" unless asked?
    give
    self
  end
end

# A pipe as httpd has it for a log program: a write waits.
def log_pipe = IO.pipe.each { |io| io.nonblock = false }

# The version and revision the real modrb_host says.
BUILD = Dir.mktmpdir do |dir|
  UNIXServer.open("#{dir}/s") do |l|
    i_r, i_w = IO.pipe
    o_r, o_w = IO.pipe
    pid = Process.spawn({ "MODRB_T_DIR" => dir }, HOST, APP, in: i_r, out: o_w, err: File::NULL, 3 => l)
    o_w.close
    raise "modrb_host doesn't start" unless o_r.read(1) == ">"
    i_w.write(input(SecureRandom.hex(32)))
    line = o_r.gets.to_s.split
    i_w.close
    Process.wait(pid)
    line[2, 2]
  end
end

def platform_tests
  test "start" do
    pass, plain = fake("pass"), "plain é"
    leak = File.open(File::NULL)
    watch(env: { "PLAIN" => plain }, vars: { "SECRET" => pass, "MULTI" => "#{pass}\nline two " }) do |w|
      w.start(fds: { 9 => leak })
      report("start: starting, then ready", w.ready? && w.state.values == [STARTING, READY], w.state.values.inspect)
      report("start: the app answers", w.get)
      w.get("/report")
      vars = w.read("report").grep(/^var /).to_h { |l| l.split[1, 2] }
      sha = ->(s) { Digest::SHA1.hexdigest(s) }
      report("start: a RubyPassEnv value arrives", vars["SECRET"] == sha.(pass) && vars["MULTI"] == sha.("#{pass}\nline two "))
      report("start: the environment it was given, and nothing else", vars["PLAIN"] == sha.(plain) && !vars.key?("HOME"), vars.keys.join(" "))
      fds = w.read("report").grep(/^fd /)
      report("start: no state word, generation pipe or stray descriptor in the app",
             fds.none? { |f| f.include?("memfd") || f =~ /^fd 9 / } && fds.none? { |f| f.include?("pipe:[#{w.gen.stat.ino}]") }, fds.join(", ")[0, 300])
      # modrb_host blocks some itself, but never CHLD (17), PIPE (13) and TSTP (20)
      mask = w.read("report").grep(/^SigBlk/).first.to_s.split.last.to_s.hex
      report("start: the watcher's blocked signals aren't the app's", mask != 0 && [17, 13, 20].none? { |s| mask[s - 1] == 1 }, mask.to_s(16))
      pid, ppid, sid = w.read("starts").last.split
      report("start: the watcher's child, in a session of its own", ppid.to_i == w.pid && sid == pid)
      report("start: one line, with the app's name", w.lines.size == 1 && w.lines(/pid #{pid}\b/).size == 1, w.lines.map(&:last).join(" | "))
      w.gen.close
      report("start: the generation ends: exit 0", w.exit_code == 0, w.status.inspect)
      report("start: the app is gone", !alive?(pid))
      report("start: one more line, the app's end", w.lines.size == 2 && w.lines(/asked to stop/).size == 1, w.lines.map(&:last).join(" | "))
    end
  end

  # Nobody may open this pipe again, as one that root made.
  test "log-fallback" do
    watch(program: ["ready", *BUILD]) do |w|
      r, log = log_pipe
      File.for_fd(log.fileno, autoclose: false).chmod(0)
      w.start(err: log)
      up = w.ready?(5)
      w.retire
      code = w.exit_code(6)
      log.close
      lines = r.read.lines
      report("log-fallback: the watcher can't open the pipe for itself: one line says why, and the others come too",
             up && code == 0 && lines.grep(/\[rb:warn\].*can't open the log's pipe for itself: Permission denied/).size == 1 && lines.size == 3, lines.join(" | "))
    end
  end

  # Syslog, whose daemon is this process here (the test build's
  # MODRB_WATCH_TEST_SYSLOG): one that takes nothing, and one that goes and
  # comes back. test/applog/rows.rb has the real one.
  test "syslog" do
    dir = Dir.mktmpdir("modrb-syslog")
    path = File.join(dir, "log")
    daemon = -> { Socket.new(:UNIX, :DGRAM).tap { |s| s.bind(Socket.sockaddr_un(path)) } }
    all = lambda do |s, limit = 0.5|
      got = []
      got << s.recv(65_536) while s.wait_readable(limit)
      got.grep_v(/\Afiller/)
    end
    to = { delays: 1000, env: { "MODRB_WATCH_TEST_SYSLOG" => path }, more: ["--syslog", (19 << 3).to_s, "--syslog-tag", "my\ntag"] }

    watch(**to) do |w|
      log = daemon.call
      w.start
      w.ready?
      head = /\A<(\d+)>\w{3} [ \d]\d \d\d:\d\d:\d\d my\?tag\[(\d+)\]: \[rb:(\w+)\] \[pid (\d+)\] mod_rb: vhost app a\.test: /
      first = all.(log)
      m = first.first.to_s.match(head)
      host = first.grep(/my\?tag\[#{w.host}\]: \[rb:notice\] \[pid #{w.host}\] mod_rb: loaded app/)
      report("syslog: modrb_host's lines, with its pid", host.size == 1, host.inspect)
      report("syslog: an entry: facility and level, time, tag, pid, and httpd's format without the time", m && m.captures == [(19 << 3 | 5).to_s, w.pid.to_s, "notice", w.pid.to_s] && first.none? { |l| l.end_with?("\n") } && w.log.empty?, first.first.inspect)

      other = Socket.new(:UNIX, :DGRAM)
      other.connect(Socket.sockaddr_un(path))
      nil while other.sendmsg_nonblock("filler", exception: false) != :wait_writable
      status = -> { File.read("/proc/#{w.pid}/status").scan(/^(\w+):\s+(\d+)/).to_h["voluntary_ctxt_switches"].to_i }
      old = w.host
      w.cmd("exit 1")
      again = wait_for(5) { w.host != old && w.state.value == READY }
      report("syslog: a full one: an app that ends is started again", again && w.get)
      sleep 0.5
      a = status.call
      sleep 2
      report("syslog: a full one: the watcher sleeps", status.call - a <= 2, "#{status.call - a} wakeups in 2 s")
      late = all.(log)
      report("syslog: and when it has room again, the lines come", late.grep(/code 1\b/).size == 1 && late.grep(/started modrb_host/).size == 1 && late.grep(/lost/).empty?, "#{late.size} lines")
      other.close

      log.close
      File.delete(path)
      old = w.host
      w.cmd("exit 2")
      again = wait_for(5) { w.host != old && w.state.value == READY }
      report("syslog: no daemon: an app that ends is started again", again && w.get)
      log = daemon.call
      sleep 1.1
      w.retire
      code = w.exit_code
      last = all.(log)
      report("syslog: a new daemon: it is found, and one line says how many are lost", code == 0 && last.grep(/asked to stop/).size == 1 && last.grep(/\[rb:warn\].* \d+ lines are lost/).size == 1, last.join(" | "))
      log.close
    end
    FileUtils.rm_rf(dir)
  end

  test "chain" do
    # The stand-in looks for them as its first act, a few ms after its start.
    watch(program: %w[chain]) do |w|
      w.start
      looked = wait_for(20) { w.read("alive").include?("checked") }
      report("children: 40 levels, each with its own session: none left when the next one starts",
             looked && w.read("chain").size == 40 && w.read("alive") == ["checked"], "#{w.read('chain').size} made, #{w.read('alive').size - 1} alive")
    end
  end

  test "signals" do
    watch do |w|
      w.start
      w.ready?
      %w[HUP USR1 USR2 WINCH PIPE].each { |s| Process.kill(s, w.pid) }
      sleep 0.3
      report("generation: httpd's other signals don't touch it", alive?(w.pid) && w.get)
      Process.kill("TERM", w.pid)
      report("generation: TERM stops it like the end of the generation", w.exit_code == 0 && !alive?(w.host), w.status.inspect)
    end
  end

  # --- the parent, and the watcher itself ---------------------------------------------

  test "parent" do
    watch do |w|
      r, wr = IO.pipe
      middle = fork do
        wr.puts(w.spawn)
        wr.flush
        sleep
      end
      w.pid = r.gets.to_i
      w.asked?
      w.give
      w.ready?
      host = w.host
      up = w.get && alive?(w.pid) && alive?(host)
      report("parent: runs under it", up)
      Process.kill("KILL", middle)
      Process.wait(middle)
      report("parent: killed: the watcher and the app end", up && wait_for(5) { !alive?(w.pid) && !alive?(host) })
      w.pid = nil
    end
    watch do |w|
      w.spawn(parent: 1)
      report("parent: a wrong parent pid: leaves at once, asks for nothing", w.exit_code(2) == 1 && !w.asked?(0.1), w.status.inspect)
    end
    # An app that stops by itself would end because its stdin closes.
    watch(plan: ["hang"]) do |w|
      w.start
      w.ready?
      host = w.host
      up = alive?(host)
      Process.kill("KILL", w.pid)
      report("parent: the watcher killed with -9: the app dies with it", up && wait_for(2) { !alive?(host) })
    end
  end

  # --- secrets --------------------------------------------------------------------------------

  test "secrets" do
    v = fake("secret")
    watch(program: ["dump", *BUILD], vars: { "SECRET_NAME" => v }, env: { "PLAIN" => "x" }) do |w|
      w.spawn
      asked = w.asked?
      # Before anything secret is sent
      seen = File.binread("/proc/#{w.pid}/environ") rescue $!.class
      report("secrets: the watcher is closed to others before it asks", asked && alive?(w.pid) && seen == Errno::EACCES, seen.to_s[0, 60])
      cmdline = File.binread("/proc/#{w.pid}/cmdline")
      w.give
      w.ready?(5)
      environ = File.binread(File.join(w.dir, "environ"))
      shown = [cmdline, environ, File.binread(File.join(w.dir, "cmdline")), w.log].join
      secrets = [v, "SECRET_NAME", w.token, [w.token].pack("H*")]
      report("secrets: none in modrb_host's environment block or either command line, nor the log", environ.include?("PLAIN=x") && secrets.none? { |s| shown.b.include?(s.b) })
      report("secrets: the block is what the watcher was given", environ.split("\0").map { |e| e[/\A[^=]+/] }.reject { |n| n =~ /ASAN|TEST/ }.sort == %w[MODRB_T_DIR PATH PLAIN], environ.split("\0").map { |e| e[/\A[^=]+/] }.join(" "))
      fds = Dir.children("/proc/#{w.pid}/fd") rescue $!.class
      report("secrets: its descriptors are closed to others", fds == Errno::EACCES, fds.to_s[0, 60])
    end
  end

  # --- cost ------------------------------------------------------------------------------------

  test "idle" do
    watch(vars: { "A" => fake("idle") }) do |w|
      w.start
      w.ready?
      sleep 0.5
      status = -> { File.read("/proc/#{w.pid}/status").scan(/^(\w+):\s+(\d+)/).to_h.transform_values(&:to_i) }
      a = status.call
      sleep 3
      b = status.call
      report("idle: it sleeps", a["voluntary_ctxt_switches"] == b["voluntary_ctxt_switches"], "#{b['voluntary_ctxt_switches'] - a['voluntary_ctxt_switches']} wakeups in 3 s")
      text = "resident #{b['VmRSS']} KiB, of it private #{b['RssAnon']} KiB; private writable address space #{b['VmData']} KiB"
      ENV["ASAN_OPTIONS"] ? puts("SKIP idle: memory : with AddressSanitizer; #{text}") : report("idle: memory", b["RssAnon"] < 512, text)
    end
  end
end
