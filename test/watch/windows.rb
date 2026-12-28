# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# What modrb_watch's tests (rows.rb) need on Windows, and the rows for what only
# Windows has: the messages of httpd's parent, httpd's children, the job object
# and the handles.
#
# --middle FILE (internal), with a plan and "child" or "" after the four programs:
# be httpd's parent in a process of its own, which a row then kills.

require "rbconfig"
require_relative "win32"

STAND_IN = [RbConfig.ruby, File.expand_path("stand_in.rb", __dir__)].freeze
# modrb_host needs the directories of the APR and Ruby DLLs, as mod_rb gives it.
BASE_ENV = %w[SystemRoot PATH TEMP TMP USERPROFILE].to_h { |n| [n, ENV[n]] }.freeze
NO_LISTENER = ("\0" * 628).b.freeze # sizeof(WSAPROTOCOL_INFOW)
OTHER_ENDS = { "crash" => /code 0xC0000005\b/, "kill KILL" => /code \d+\b/ }.freeze
OTHER_HOSTS = {}.freeze
NO_SUCH_HOST = "C:\\no such\\modrb_host.exe"
NOT_RUN = /can't start modrb_host: .*error \d+: C:\\no such\\modrb_host.exe/
NO_DIR = /can't start modrb_host: .*error 267: \/no\/such\/dir/
KIDS = 3
KIDS_ARE = "a detached one, one in a new process group and one of cmd's"

# "Ignore Ctrl+C" is inherited, and whoever started this may have set it.
Win32.SetConsoleCtrlHandler(nil, 0)

def alive?(pid) = Win32.alive?(pid)

# The state word, as httpd's parent has it: a mapping without a name. history:
# [[time, value], ...], each change.
class State
  attr_reader :handle, :history

  def initialize
    @handle = Win32.CreateFileMappingW(-1, nil, 4, 0, 4096, nil)
    @map = Win32.MapViewOfFile(@handle, 2, 0, 0, 4)
    @map[0, 4] = [STARTING].pack("L")
    @history = [[now, read]]
    @thread = Thread.new do
      loop do
        v = read
        @history << [now, v] if v != @history.last[1]
        sleep 0.001
      end
    end
  end

  def read = @map[0, 4].unpack1("L")
  def value = @history.last[1]
  def values = @history.map(&:last)

  def close
    @thread.kill
    Win32.CloseHandle(@handle)
  end
end

def message(type, body = "".b, length: body.bytesize) = type.b + [length].pack("N") + body.b

class Watch
  attr_reader :process

  # modrb_host_test holds the listener and makes the data for each process.
  def open
    @ask, @answers, @holder = Open3.popen2(CLIENT, @sock, "8", "listener")
    raise "no listener" unless @answers.gets.to_s.strip == "LISTENING"
    @theirs, @ours = IO.pipe
    @ours.binmode
    @ours.sync = true
    @children = []
  end

  def data(pid = @pid, kind = "listener")
    @ask.puts("#{kind} #{pid}")
    @ask.flush
    line = @answers.gets.to_s.strip
    raise "listener: #{line}" unless line =~ /\A\h{1256}\z/
    [line].pack("H*")
  end

  def spawn(err: [@log, "a"])
    @pid = Process.spawn(@env, @bin, "--name", @name, "--version", @build[0], "--revision", @build[1], *@options, "--", *@program,
                         in: @theirs, out: File::NULL, err: err, unsetenv_others: true)
    @process = Win32.OpenProcess(0x1fffff, 0, @pid) # all access, as its parent has
    @theirs.close
    @pid
  end

  def asked?(_limit = 0) = true # nothing asks here

  # A handle of this process in the watcher's, as a message has it.
  def there(handle, access: nil) = [Win32.duplicate(Win32::SELF, handle, @process, access: access)].pack("q>")

  def say(bytes) = @ours.write(bytes)
  def state_there = there(@state.handle, access: 6) # FILE_MAP_WRITE | FILE_MAP_READ

  # The first message, or its first bytes only.
  def give(bytes = input(@token, @vars, listener: data), only = nil)
    all = message("S", state_there + bytes)
    say(only ? all[0, only] : all)
  end

  def start(**)
    spawn(**)
    give
    self
  end

  # In the place of an httpd child: a process that the watcher is told of.
  def child
    @children << pid = Process.spawn("ping -n 3000 127.0.0.1", out: File::NULL)
    h = Win32.OpenProcess(Win32::SYNCHRONIZE, 0, pid)
    say(message("C", there(h, access: Win32::SYNCHRONIZE)))
    Win32.CloseHandle(h)
    pid
  end

  def end_child(pid)
    Process.kill("KILL", pid)
    Process.wait(pid)
  end

  def retire
    @retired = true
    say(message("R"))
  rescue Errno::EPIPE, Errno::EINVAL
    nil # it is gone
  end

  def retired? = @retired
  def hang_up = (@retired = true; @ours.close)

  # Ctrl+C on modrb_host's console, by a process that has none to lose.
  def stop_host = system(RbConfig.ruby, "-r", File.expand_path("win32", __dir__), "-e", "exit Win32.ctrl_c(#{host})") || raise("no Ctrl+C")

  def close
    @children.each { |pid| Process.kill("KILL", pid) if alive?(pid) }
    [@theirs, @ours, @ask].each { |io| io.close unless io.closed? }
    @holder.value
    @answers.close
    Win32.CloseHandle(@process) if @process
    # Files are gone a moment after what had them open.
    wait_for(5) { Dir.children(@dir).each { |f| File.delete(File.join(@dir, f)) }.any? || true rescue nil }
  end

  def handle_count
    n = "\0" * 4
    Win32.GetProcessHandleCount(@process, n)
    n.unpack1("L")
  end
end

def command_line(pid)
  `powershell -NoProfile -Command "[Console]::OutputEncoding=[Text.Encoding]::UTF8; (Get-CimInstance Win32_Process -Filter 'ProcessId=#{pid}').CommandLine"`.force_encoding("UTF-8").strip
end

# A pipe as httpd has it for a log program: without FILE_FLAG_OVERLAPPED, which
# IO.pipe's have. With that, writers that share a handle wake each other.
def log_pipe
  open = Fiddle::Function.new(Fiddle.dlopen("ucrtbase.dll")["_open_osfhandle"], [Fiddle::TYPE_LONG_LONG, Fiddle::TYPE_INT], Fiddle::TYPE_INT)
  r, w = "\0" * 8, "\0" * 8
  raise "CreatePipe" if Win32.CreatePipe(r, w, nil, 0).zero?
  [[r, "rb"], [w, "wb"]].map { |h, mode| IO.for_fd(open.call(h.unpack1("q"), 0x8000), mode, sync: true) } # _O_BINARY
end

BUILD = Open3.capture2(CLIENT, "-", "-", "version").first.split.last(2)

if $middle
  w = Watch.new(plan: [ARGV[4]])
  w.start
  w.ready?
  child = ARGV[5] == "child" ? w.child : 0
  File.write($middle, [w.pid, w.host, child, w.sock, w.token, w.dir].join("\n"))
  sleep
end

def platform_tests
  test "start" do
    pass, plain = fake("pass"), "plain \u00fc"
    watch(env: { "PLAIN" => plain }, vars: { "SECRET" => pass, "MULTI" => "#{pass}\nline two \u00fc" }) do |w|
      w.start
      report("start: starting, then ready", w.ready? && w.state.values == [STARTING, READY], w.state.values.inspect)
      report("start: the app answers", w.get)
      w.get("/report")
      vars = w.read("report").grep(/^var /).to_h { |l| l.split[1, 2] }
      sha = ->(s) { Digest::SHA1.hexdigest(s) }
      report("start: a RubyPassEnv value arrives", vars["SECRET"] == sha.(pass) && vars["MULTI"] == sha.("#{pass}\nline two \u00fc"))
      # Windows sets the first, and Ruby the other two as it starts.
      given = [*BASE_ENV.keys, "PLAIN", "MODRB_T_DIR", "SECRET", "MULTI"].map(&:upcase)
      report("start: the environment it was given, and nothing else", vars["PLAIN"] == sha.(plain) && (vars.keys.map(&:upcase) - given - %w[NUMBER_OF_PROCESSORS HOME USER]).empty?, vars.keys.join(" "))
      pid, ppid = w.read("starts").last.split
      report("start: the watcher's child", ppid.to_i == w.pid)
      report("start: one line, with the app's name", w.lines.size == 1 && w.lines(/pid #{pid}\b/).size == 1, w.lines.map(&:last).join(" | "))
      w.retire
      report("start: the generation ends: exit 0", w.exit_code == 0, w.status.inspect)
      report("start: the app is gone", !alive?(pid))
      report("start: one more line, the app's end", w.lines.size == 2 && w.lines(/asked to stop/).size == 1, w.lines.map(&:last).join(" | "))
    end
    dir = Dir.mktmpdir("modrb \u00fc")
    watch(program: ["ready", *BUILD], args: ["a b", "", "q\"uote", "back\\", "\\\"both\\\\"], dir: dir) do |w|
      w.start
      w.ready?(10)
      text = w.lines.map(&:last).join(" | ")
      got = Win32.arguments(command_line(w.host))
      want = Win32.arguments(command_line(w.pid))
      want = want.drop(want.index("--") + 1) + ["--control", got.last]
      report("start: arguments with blanks, quotes and backslashes", w.state.value == READY && got == want && got.last(7).first(3) == ["a b", "", "q\"uote"], "#{got.last(7).inspect} #{text}")
    end
    FileUtils.rm_rf(dir)
  end

  test "job" do
    watch do |w|
      w.start
      w.ready?
      w.cmd("breakaway")
      wait_for(5) { w.read("breakaway").any? }
      report("job: a child that asks to break away is refused (access denied)", w.read("breakaway") == ["-5"], w.read("breakaway").inspect)
    end
    # The watcher killed: nothing is asked to stop, so only the job ends them.
    watch(plan: ["hang;children"]) do |w|
      w.start
      w.ready?
      all = [w.host, *w.read("children")]
      up = all.size == 1 + KIDS && all.all? { |p| alive?(p) }
      Process.kill("KILL", w.pid)
      report("job: the watcher killed: the app and all it started die with it", up && wait_for(2) { all.none? { |p| alive?(p) } }, all.inspect)
      report("job: the watcher killed: its last state stays", w.state.value == READY)
    end
  end

  test "handles" do
    stray = Win32.CreateEventW([24, 0, 1].pack("Lx4qLx4"), 1, 0, nil)
    watch(program: ["handles"]) do |w|
      w.start
      w.child
      wait_for(10) { w.read("starts").any? && File.exist?(File.join(w.dir, "up")) }
      app = Win32.OpenProcess(0x1fffff, 0, w.host)
      kinds = %w[File Section Process Thread Job Event Mutant Semaphore]
      list = lambda do |process|
        Win32.handles(process).filter_map do |h, _|
          mine = Win32.duplicate(process, h, Win32::SELF) or next
          kind = Win32.type(mine)
          kinds.include?(kind) ? [kind, mine] : (Win32.CloseHandle(mine); nil)
        end
      end
      a, b = list.(w.process), list.(app)
      shared = b.select { |_, h| a.any? { |_, o| Win32.CompareObjectHandles(h, o) != 0 } }.map(&:first)
      # Its ends of the pipes are closed in the watcher; the log is only there.
      report("handles: the app shares its copy of the listener with the watcher, and nothing else, not the log", shared == %w[File], "#{shared.inspect} of #{a.size} and #{b.size}")
      report("handles: one the watcher was given by accident isn't the app's either",
             a.any? { |_, h| Win32.CompareObjectHandles(h, stray) != 0 } && b.none? { |_, h| Win32.CompareObjectHandles(h, stray) != 0 })
      (a + b).each { |_, h| Win32.CloseHandle(h) }
      Win32.CloseHandle(app)
    end
    Win32.CloseHandle(stray)
  end

  test "httpd-children" do
    watch do |w|
      w.start
      w.ready?
      one, two = w.child, w.child
      w.retire
      sleep 1
      report("httpd-children: retired: the app answers while they live", w.get && w.state.value == READY)
      w.end_child(two)
      sleep 1
      report("httpd-children: retired: and while one of them lives", w.get && alive?(w.pid))
      w.end_child(one)
      report("httpd-children: the last one ends: the app stops, exit 0", w.exit_code == 0 && !alive?(w.host) && w.lines(/code 0 after it was asked/).size == 1, w.lines.map(&:last).join(" | "))
    end
    watch do |w|
      w.start
      w.ready?
      w.end_child(w.child)
      sleep 0.5
      report("httpd-children: the only one ends, the generation isn't retired: the app stays", w.get)
      a = w.handle_count
      10.times { w.end_child(w.child) }
      sleep 0.2
      report("httpd-children: no handle is kept of those that ended", w.handle_count < a + 5, "#{a}, then #{w.handle_count} after 10 more")
      w.child
      w.cmd("exit 1")
      w.retire
      back = wait_for(20) { w.read("starts").size == 2 && w.state.value == READY }
      report("httpd-children: retired: an app that ends is started again while one lives", back && w.get)
    end
  end

  test "parent" do
    run = lambda do |plan, child, &body|
      file = File.join(Dir.mktmpdir("modrb-middle"), "up")
      middle = Process.spawn(RbConfig.ruby, $0, WATCH, WATCH_TEST, HOST, CLIENT, "--middle", file, plan, child, out: File::NULL)
      begin
        wait_for(30) { File.exist?(file) && File.readlines(file).size == 6 }
        pid, host, kid, sock, token, dir = File.readlines(file, chomp: true)
        $fakes << token
        get = -> { Open3.capture2({ "MODRB_HOST_TIMEOUT_MS" => "5000" }, CLIENT, sock, token, "get").first.include?("PASS") }
        up = get.call && alive?(pid) && alive?(host)
        Process.kill("KILL", middle)
        Process.wait(middle)
        body.call(up, pid, host, kid.to_i, get, -> { File.read(File.join(dir, "log")) })
        report("parent: no secret in the log", !File.read(File.join(dir, "log")).include?(token))
      ensure
        [pid, host, kid].compact.each { |p| Process.kill("KILL", p.to_i) if alive?(p) }
        FileUtils.rm_rf([dir, File.dirname(file)].compact)
      end
    end
    run.call("ok", "") do |up, pid, host, _, _, log|
      gone = wait_for(5) { !alive?(pid) && !alive?(host) }
      report("parent: killed, no httpd child: the watcher and the app end, in order", up && gone && log.call.include?("code 0 after it was asked"), log.call.lines.last.to_s.strip)
    end
    run.call("ok", "child") do |up, pid, host, kid, get, log|
      sleep 3
      report("parent: killed while an httpd child lives: the app still answers it", up && alive?(kid) && alive?(pid) && get.call)
      Process.kill("KILL", kid) if alive?(kid)
      gone = wait_for(5) { !alive?(pid) && !alive?(host) }
      report("parent: and when that child ends, they end, in order", gone && log.call.include?("code 0 after it was asked"), log.call.lines.last.to_s.strip)
    end
  end

  test "messages" do
    first = { "of an unknown type" => ->(w) { message("X") }, "a child" => ->(w) { message("C", w.there(w.state.handle)) }, "the generation's end" => ->(w) { message("R") },
              "too large" => ->(w) { message("S", "x", length: 8 + 12 + INPUT_MAX + 1) }, "too short" => ->(w) { message("S", "x" * 59) }, "that is empty" => ->(w) { message("S") },
              "with a state that is no handle" => ->(w) { message("S", [0x7ffffff0].pack("q>") + input(w.token, listener: w.data)) },
              "with the state of another kind" => ->(w) { message("S", w.there(w.process) + input(w.token, listener: w.data)) },
              "longer than its input" => ->(w) { message("S", w.state_there + input(w.token, listener: w.data) + "x") },
              "with a listener of zeros" => ->(w) { message("S", w.state_there + input(w.token)) },
              "with a listener for another process" => ->(w) { message("S", w.state_there + input(w.token, listener: w.data($$))) },
              "with a socket that doesn't listen" => ->(w) { message("S", w.state_there + input(w.token, listener: w.data(w.pid, "bound"))) },
              "with a TCP socket" => ->(w) { message("S", w.state_there + input(w.token, listener: w.data(w.pid, "tcp"))) } }
    first.each do |what, bytes|
      watch do |w|
        w.spawn
        w.say(bytes.call(w))
        report("messages: a first one #{what}: refused, exit 1", w.exit_code(5) == 1 && w.read("starts").empty? && w.lines(/input is refused/).size == 1, "#{w.status.inspect} #{w.lines.map(&:last).join(' | ')}")
      end
    end
    watch do |w|
      w.spawn
      whole = message("S", w.state_there + input(w.token, listener: w.data)) + message("C", w.there(Win32::SELF))
      whole.each_char.with_index { |c, i| w.say(c); sleep 0.001 if (i % 50).zero? }
      report("messages: byte by byte", w.ready? && w.get && w.lines.size == 1, w.lines.map(&:last).join(" | "))
    end

    later = { "of an unknown type" => message("X"), "of type 0" => message("\0"), "that claims 4 GiB" => message("C", length: 0xffffffff), "a child without a handle" => message("C"),
              "a child, a byte too short" => message("C", "\0" * 7), "a child, a byte too long" => message("C", "\0" * 9), "a child, handle 0" => message("C", "\0" * 8),
              "a child, no such handle" => message("C", [0x7ffffff0].pack("q>")), "a child, the watcher's pseudo handle" => message("C", [-1].pack("q>")),
              "the generation's end, with something" => message("R", "x"), "a second first one" => message("S", "x" * 700) }
    later.each do |what, bytes|
      watch(program: ["ready", *BUILD]) do |w|
        w.start
        w.ready?
        w.say(bytes)
        w.instance_variable_set(:@retired, true)
        code = w.exit_code(5)
        report("messages: later, #{what}: refused, the app is stopped, exit 1", code == 1 && !alive?(w.host) && w.lines(/message .*is refused/).size == 1 && w.lines(/asked to stop/).size == 1,
               "#{w.status.inspect} #{w.lines.drop(1).map(&:last).join(' | ')}")
      end
    end
    watch(program: ["ready", *BUILD]) do |w|
      w.start
      w.ready?
      w.say(message("C", "\0" * 8)[0, 9])
      w.hang_up
      report("messages: later, cut off: refused, the app is stopped, exit 1", w.exit_code(5) == 1 && !alive?(w.host) && w.lines(/is refused: it ends early/).size == 1, w.lines.map(&:last).join(" | "))
    end
    watch do |w|
      w.start
      w.ready?
      kid = w.child
      w.say(message("X"))
      sleep 1
      up = w.get && alive?(w.pid)
      w.end_child(kid)
      report("messages: later, with an httpd child: the app answers it until it ends", up && w.exit_code(5) == 1 && !alive?(w.host))
    end
    watch(program: ["ready", *BUILD]) do |w|
      w.start
      w.ready?
      kid = w.child
      w.retire
      w.say(message("C", w.there(w.process)))
      refused = wait_for(3) { w.lines(/does not belong here/).size == 1 }
      w.end_child(kid)
      report("messages: a child after the generation's end: refused, exit 1", refused && w.exit_code(5) == 1)
    end
  end

  test "secrets" do
    v = fake("secret")
    watch(program: ["dump", *BUILD], vars: { "SECRET_NAME" => v }, env: { "PLAIN" => "x" }) do |w|
      w.start
      up = w.ready?(10)
      cmdline = command_line(w.pid)
      environ = w.read("environ").join("\n")
      shown = [cmdline, environ, w.read("cmdline").join, w.log].join
      secrets = [v, "SECRET_NAME", w.token]
      report("secrets: none in modrb_host's environment block or either command line, nor the log", up && environ.include?("PLAIN=x") && cmdline.include?("--name") && secrets.none? { |s| shown.include?(s) })
      names = environ.lines(chomp: true).map { |e| e[/\A[^=]+/] }.compact
      report("secrets: the block is what the watcher was given", (names.map(&:upcase) - %w[NUMBER_OF_PROCESSORS HOME USER]).sort == [*BASE_ENV.keys, "MODRB_T_DIR", "PLAIN"].map(&:upcase).sort, names.join(" "))
      files = Dir.children(w.dir) - %w[size environ cmdline console]
      report("secrets: none in a file", files.none? { |f| t = File.binread(File.join(w.dir, f)) rescue ""; secrets.any? { |s| t.include?(s) } }, files.join(" "))
      report("start: a console of its own, not the watcher's", w.read("console").include?(w.host.to_s) && !w.read("console").include?(w.pid.to_s), w.read("console").join(" "))
    end
  end

  test "idle" do
    watch(vars: { "A" => fake("idle") }) do |w|
      w.start
      w.ready?
      sleep 0.5
      cycles = -> { c = "\0" * 8; Win32.QueryProcessCycleTime(w.process, c); c.unpack1("Q") }
      a = cycles.call
      sleep 3
      b = cycles.call
      report("idle: it sleeps", a == b, "#{b - a} processor cycles in 3 s")
      m = [80].pack("L").ljust(80, "\0")
      Win32.GetProcessMemoryInfo(w.process, m, 80)
      resident, private = m[16, 8].unpack1("Q") / 1024, m[72, 8].unpack1("Q") / 1024
      report("idle: memory", private < 4096, "resident #{resident} KiB, private #{private} KiB; #{w.handle_count} handles")
    end
    # The window is 60 ms there, so no failure is ever the sixth.
    watch(program: ["exit", *BUILD], delays: 10_000) do |w|
      w.start
      wait_for(60) { w.read("starts").size >= 10 }
      a = w.handle_count
      wait_for(120) { w.read("starts").size >= 60 }
      counts = Array.new(20) { sleep 0.02; w.handle_count }
      report("idle: no handle is lost in 50 restarts", w.read("starts").size >= 60 && counts.min <= a, "#{a} after 10 starts, #{counts.min} to #{counts.max} after #{w.read('starts').size}")
    end
  end
end
