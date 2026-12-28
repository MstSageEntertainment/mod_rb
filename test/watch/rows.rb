# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# modrb_watch's tests (per-vhost apps, finding 6). This process is in the place
# of httpd's parent: it makes the listener and the state word, starts the watcher
# and gives it the startup input. The app runs in the real modrb_host; a stand-in
# (stand_in.sh, stand_in.rb) is there for what that never does. The rows here are
# the same on both platforms; linux.rb and windows.rb have the rest of the class
# Watch and the rows for what only one of them has.
# One line per check, PASS or FAIL; exit 1 on any FAIL. No gems.
#
#   ruby test/watch/rows.rb WATCH WATCH_TEST HOST CLIENT [--only REGEX]
#
# WATCH is the program as installed, WATCH_TEST the same source with a faster
# clock (MODRB_WATCH_TEST_DELAYS and MODRB_WATCH_TEST_WAITS divide the delays
# with their window, and the other limits), HOST modrb_host, CLIENT
# modrb_host_test. Every value is a random fake, and every log is searched for
# all of them.

require "digest/sha1"
require "fileutils"
require "io/nonblock"
require "open3"
require "optparse"
require "rbconfig"
require "securerandom"
require "socket"
require "tmpdir"

only = nil
OptionParser.new do |o|
  o.on("--only REGEX") { |v| only = Regexp.new(v) }
  o.on("--middle FILE") { |v| $middle = v } # internal (windows.rb)
end.parse!
WATCH, WATCH_TEST, HOST, CLIENT = ARGV
abort "usage: ruby rows.rb WATCH WATCH_TEST HOST CLIENT [--only REGEX]" if CLIENT.nil?

APP = File.expand_path("app.rb", __dir__)
STARTING, READY, FAILED, WAITING = 1, 2, 3, 4
INPUT_MAX = 1024 * 1024
$stdout.sync = true
$fails = 0
$fakes = []
$logs = []

WINDOWS = RUBY_PLATFORM.match?(/mswin|mingw/)

def report(name, ok, detail = "")
  puts "#{ok ? 'PASS' : 'FAIL'} #{name}#{" : #{detail}" unless detail.to_s.empty?}"
  $fails += 1 unless ok
end

def fake(what)
  "fake-#{what}-#{SecureRandom.hex(12)}".tap { |v| $fakes << v }
end

def now
  Process.clock_gettime(Process::CLOCK_MONOTONIC)
end

def wait_for(limit)
  t = now
  until (r = yield)
    return nil if now - t > limit
    sleep 0.005
  end
  r
end

def input(token, vars = {}, listener: NO_LISTENER, count: vars.size, version: 2, magic: "modrbs", length: nil, extra: "")
  rest = [token].pack("H*") + [listener.bytesize].pack("N") + listener + [count].pack("N")
  vars.each { |k, v| rest << [k.bytesize].pack("N") << k.b << [v.bytesize].pack("N") << v.b }
  rest << extra
  magic.b + [version, length || rest.bytesize].pack("nN") + rest
end

# One modrb_watch and what its parent holds.
class Watch
  attr_reader :dir, :state, :gen, :status, :token, :sock
  attr_accessor :pid

  def initialize(program: nil, bin: WATCH, name: "a.test", env: {}, vars: {}, plan: [], build: BUILD, delays: nil, waits: nil, dir: nil, args: [], more: [])
    @dir = Dir.mktmpdir("modrb-watch")
    @name = name
    @bin = delays || waits ? WATCH_TEST : bin
    @vars = vars
    @token = SecureRandom.hex(32).tap { |t| $fakes << t }
    @log = File.join(@dir, "log")
    $logs << @log
    File.write(@log, "")
    File.write(File.join(@dir, "plan"), plan.map { |l| "#{l}\n" }.join)
    File.write(File.join(@dir, "size"), input(@token, @vars).bytesize.to_s)
    @build = build
    @program = (program ? [*STAND_IN, @dir, *program] : [HOST, APP, "--threads", "2"]) + args
    @env = { **BASE_ENV, "MODRB_T_DIR" => @dir,
             "MODRB_WATCH_TEST_DELAYS" => delays&.to_s, "MODRB_WATCH_TEST_WAITS" => waits&.to_s }.compact.merge(env)
    @options = [*(dir ? ["--dir", dir] : []), *more]
    @sock = File.join(@dir, "s")
    @state = State.new
    open
  end

  def ready?(limit = 20) = !!wait_for(limit) { @state.value == READY }
  def failed?(limit = 20) = !!wait_for(limit) { @state.value == FAILED }
  def read(name) = (File.readlines(File.join(@dir, name), chomp: true) rescue [])
  def host = read("starts").last.to_s.split.first.to_i
  def cmd(text) = (File.write(File.join(@dir, "cmd.new"), text); File.rename(File.join(@dir, "cmd.new"), File.join(@dir, "cmd")))
  def log = File.read(@log)

  # [[time, level, text], ...] of the watcher's own lines.
  def lines(match = //)
    log.scan(/^\[\w+ \w+ +\d+ (\d+):(\d+):([\d.]+) \d+\] \[rb:(\w+)\] \[pid \d+\] mod_rb: vhost app #{Regexp.escape(@name)}: (.*)$/)
       .map { |h, m, s, level, text| [h.to_i * 3600 + m.to_i * 60 + s.to_f, level, text] }.select { |l| l[2] =~ match }
  end

  def get(path = "/get", timeout: 20)
    out, = Open3.capture2({ "MODRB_HOST_PATH" => path, "MODRB_HOST_TIMEOUT_MS" => (timeout * 1000).to_s }, CLIENT, @sock, @token, "get")
    out.include?("PASS")
  end

  # The watcher's exit status, waited for; nil if it doesn't end.
  def ended(limit = 15)
    @status ||= wait_for(limit) { Process.wait2(@pid, Process::WNOHANG) }&.last
  end

  def exit_code(limit = 15) = ended(limit)&.exitstatus

  def cleanup
    if @pid && !@status
      if retired? || (retire; ended(14).nil?)
        Process.kill("KILL", @pid) rescue nil
        ended(2) rescue nil
      end
    end
    @state.close
    [*read("starts").map { |l| l.split.first }, *read("children"), *read("chain"), *read("chain.new")].each { |p| Process.kill("KILL", p.to_i) if alive?(p) rescue nil }
    text = log
    leaked = $fakes.select { |f| text.include?(f) }
    report("no secret in the log", false, "#{leaked.size} in #{@log}") unless leaked.empty?
    close
    FileUtils.rm_rf(@dir)
  end
end

# What differs: BASE_ENV, the rest of Watch, the version of modrb_host (BUILD).
require_relative(WINDOWS ? "windows" : "linux")

def watch(**options)
  w = Watch.new(**options)
  yield w
rescue StandardError => e
  report("no exception", false, "#{e.class}: #{e.message[0, 300]} #{e.backtrace.first}")
ensure
  w&.cleanup
end

TESTS = []
def test(name, &body) = TESTS << [name, body]

# --- deaths --------------------------------------------------------------------

ENDS = { **OTHER_ENDS, "exit 15" => /code 15\b/, "exit 7" => /code 7\b/, "exit 3" => /code 3\b/, "exit 0" => /code 0\b/, "exit 42" => /code 42\b/,
         "exit 43" => /code 43\b/, "abort" => /code 42\b/ }.freeze

test "deaths" do
  ENDS.each do |command, says|
    watch do |w|
      w.start
      w.ready?
      first = w.host
      w.cmd(command)
      back = wait_for(20) { w.host != first && w.state.value == READY }
      report("deaths: #{command}: back at once, and answers", back && w.get, w.state.values.inspect)
      report("deaths: #{command}: ready, starting, ready", w.state.values == [STARTING, READY, STARTING, READY], w.state.values.inspect)
      l = w.lines
      report("deaths: #{command}: a line each for its end, the restart and the start",
             l.size == 4 && l[1][2] =~ says && l[2][2] =~ /failure 1\b/ && l[3][2] =~ /pid #{w.host}\b/, l.drop(1).map(&:last).join(" | "))
      w.retire
      report("deaths: #{command}: the watcher's own exit is 0", w.exit_code == 0, w.status.inspect)
    end
  end
  watch(plan: ["raise"]) do |w|
    w.start
    report("deaths: a failed load: tried again", w.ready? && w.state.values == [STARTING, READY] && w.read("starts").size == 2, w.state.values.inspect)
    report("deaths: a failed load: said so", w.lines(/before it was ready/).size == 1, w.lines.map(&:last).join(" | "))
  end
  watch(delays: 1000, waits: 1) do |w|
    w.instance_variable_get(:@program)[0] = NO_SUCH_HOST
    w.start
    report("deaths: a program that isn't there: failed after six tries", w.failed? && w.lines(NOT_RUN).size == 6 && w.lines(/^started/).size == (WINDOWS ? 0 : 6), w.lines.last(2).map(&:last).join(" | "))
  end
end

# modrb_host's own watchdog ends a stop after 30 s with 43. Here somebody else
# asked for that stop, so it is a failure.
test "exit-43" do
  watch(plan: ["hang"]) do |w|
    w.start
    w.ready?
    first = w.host
    w.stop_host
    again = wait_for(45) { w.host != first && w.state.value == READY }
    report("exit-43: a stop nobody asked the watcher for counts", again && w.lines(/code 43\b/).size == 1 && w.lines(/\(failure 1\b/).size == 1, w.lines.map(&:last).join(" | "))
  end
  watch(plan: ["at-stop 43"]) do |w|
    w.start
    w.ready?
    w.retire
    report("exit-43: at the generation's end it doesn't", w.exit_code == 0 && w.lines(/code 43\b.*asked to stop/).size == 1 && w.lines(/failure/).empty?, w.lines.map(&:last).join(" | "))
  end
end

# --- delays --------------------------------------------------------------------

DELAYS = [0, 15, 45, 120, 240].freeze

# The time from each end to the next start, from the watcher's own lines.
def gaps(watch)
  last = nil
  watch.lines(/ended|^started/).filter_map do |t, _, text|
    text.start_with?("started") ? (last && t - last).tap { last = nil } : (last = t; nil)
  end
end

test "delays" do
  # 1/20: 0, 0.75, 2.25, 6 and 12 s, six failures in 30 s
  watch(delays: 20, plan: ["raise"] * 20) do |w|
    w.start
    failed = w.failed?(40)
    got = gaps(w)
    want = DELAYS.map { |d| d / 20.0 }
    report("delays: 0, 15, 45, 120 and 240 s", got.size == 5 && got.zip(want).all? { |g, d| g >= d - 0.001 && g < d + 0.25 },
           "at 20 times the speed: #{got.map { |g| g.round(2) }.join(', ')}")
    report("delays: the sixth failure marks it failed", failed && w.read("starts").size == 6 && w.state.values.last == FAILED && w.state.values.count(FAILED) == 1,
           "#{w.read('starts').size} starts, #{w.state.values.inspect}")
    report("delays: \"waiting\" in each delay but the first, \"starting\" in each start", w.state.values == [STARTING, *[WAITING, STARTING] * 4, FAILED], w.state.values.inspect)
    report("delays: the lines say the real delays", w.lines(/\(failure/).map { |l| l[2][/again in (\d+) s/, 1] || "0" } == DELAYS.map(&:to_s),
           w.lines(/\(failure/).map(&:last).join(" | "))
    report("delays: one line for giving up, crit", w.lines(/not started again/).size == 1 && w.lines(/not started again/)[0][1] == "crit")
    sleep 3
    report("delays: failed: no other start, the watcher stays", w.read("starts").size == 6 && alive?(w.pid))
    w.retire
    report("delays: failed: ends with its generation, exit 0", w.exit_code == 0, w.status.inspect)
  end
  # 1/100: the window is 6 s
  watch(delays: 100, plan: %w[raise raise ok raise ok]) do |w|
    w.start
    w.ready?
    sleep 6.2
    w.cmd("exit 1")
    wait_for(20) { w.read("starts").size == 5 && w.state.value == READY }
    n = w.lines(/\(failure/).map { |l| l[2][/failure (\d+)/, 1].to_i }
    report("delays: failures older than the window don't count", n == [1, 2, 1, 2] && gaps(w)[2] < 0.1, "#{n.inspect}, #{gaps(w).map { |g| g.round(2) }.inspect}")
  end
end

# --- what the app started ----------------------------------------------------------

test "children" do
  watch(plan: ["children"]) do |w|
    w.start
    w.ready?
    kids = w.read("children")
    report("children: they run", kids.size == KIDS && kids.all? { |p| alive?(p) }, kids.inspect)
    first = w.host
    w.cmd("exit 1")
    wait_for(20) { w.host != first }
    report("children: #{KIDS_ARE} gone before the next start", kids.none? { |p| alive?(p) })
    w.ready?
    w.cmd("children")
    wait_for(5) { w.read("children").size == 2 * KIDS }
    w.retire
    report("children: and when the generation ends", w.exit_code == 0 && w.read("children").size == 2 * KIDS && w.read("children").none? { |p| alive?(p) }, w.status.inspect)
  end
end

# --- the generation's end -------------------------------------------------------------

test "generation" do
  watch do |w|
    w.start
    w.ready?
    answer = Thread.new { w.get("/slow") }
    sleep 1
    t = now
    w.retire
    ok = answer.value && w.exit_code == 0
    report("generation: a running request finishes, and the app stops by itself", ok && now - t < 6 && w.lines(/code 0 after it was asked/).size == 1,
           "#{(now - t).round(1)} s, #{w.status.inspect}, #{w.lines.last.to_a.last}")
  end
  watch(plan: ["hang;children"]) do |w|
    w.start
    w.ready?
    all = [w.host, *w.read("children")]
    t = now
    w.retire
    code = w.exit_code(20)
    took = now - t
    report("generation: an app that won't stop is ended after 10 s, exit 0", code == 0 && took.between?(10, 11.5), "#{took.round(1)} s, #{w.status.inspect}")
    report("generation: nothing is left of it", all.size == 1 + KIDS && all.none? { |p| alive?(p) })
    report("generation: its line says so", w.lines(/10 s/).size == 1, w.lines.map(&:last).join(" | "))
  end
  { "while the app loads" => ["sleep 60"], "while it waits to start it again" => ["raise", "raise", "raise"] }.each do |what, plan|
    watch(plan: plan) do |w|
      w.start
      wait_for(20) { w.read("starts").size == plan.size.clamp(1, 2) && (plan.size == 1 || w.lines(/in 15 s/).any?) }
      t = now
      w.retire
      code = w.exit_code(20)
      report("generation: ends #{what}", code == 0 && now - t < (plan.size == 1 ? 11.5 : 1), "#{(now - t).round(1)} s, #{w.status.inspect}")
      report("generation: ends #{what}: nothing is left", !alive?(w.host))
    end
  end
end

# --- the startup input ----------------------------------------------------------------

test "input" do
  t = SecureRandom.hex(32).tap { |x| $fakes << x }
  v = fake("input")
  vars = { "KEY" => v }
  whole = input(t, vars)
  { "not startup input" => input(t, vars, magic: "modrbx"), "another version" => input(t, vars, version: 3), "listener data" => input(t, vars, listener: "x" * 8),
    "a count too high" => input(t, vars, count: 2), "a count too low" => input(t, vars.merge("B" => v), count: 1), "a huge count" => input(t, vars, count: 0xffffffff),
    "a name's length past the end" => input(t, {}, count: 1, extra: [0xfffffff0].pack("N") + v), "a value's length past the end" => input(t, {}, count: 1, extra: [1].pack("N") + "K" + [0x7fffffff].pack("N") + v),
    "an empty name" => input(t, { "" => v }), "an empty value" => input(t, { "K" => "" }), "= in a name" => input(t, { "A=B" => v }), "a NUL in a value" => input(t, { "K" => "#{v}\0x" }),
    "bytes left over" => input(t, vars, extra: "x"), "a length below the least" => input(t, vars, length: 39), "a length over 1 MiB" => input(t, vars, length: INPUT_MAX + 1),
    "a length of 4 GiB" => input(t, vars, length: 0xffffffff) }.each do |what, bytes|
    watch do |w|
      w.spawn
      w.asked?
      w.give(bytes)
      report("input: #{what}: refused, exit 1", w.exit_code(3) == 1 && w.read("starts").empty? && w.lines(/input/).size == 1, "#{w.status.inspect} #{w.lines.map(&:last).join(' | ')}")
    end
  end
  [0, 5, 12, 30, whole.bytesize - 1].each do |n|
    watch do |w|
      w.spawn
      asked = w.asked?
      w.give(whole, n)
      w.hang_up
      report("input: cut off after #{n} bytes: refused, exit 1", asked && w.exit_code(3) == 1 && w.read("starts").empty? && w.lines(/input/).size == 1, w.status.inspect)
    end
  end
  watch(waits: 10) do |w|
    w.spawn
    w.asked?
    w.give(whole, 20)
    s = now
    code = w.exit_code(5)
    report("input: a writer that stalls: given up, exit 1", code == 1 && (now - s).between?(0.9, 2) && w.lines(/input/).size == 1, "#{(now - s).round(2)} s at 10 times the speed, #{w.status.inspect}")
  end
  # Windows allows a variable 32,766 characters.
  big = Array.new(32) { |i| ["BIG#{i}", fake("big") + "x" * 32_000] }.to_h
  big["REST"] = "x" * (INPUT_MAX - 1000 - big.sum { |k, v| k.size + v.size + 8 })
  watch(vars: big) do |w|
    w.start
    report("input: nearly 1 MiB arrives", w.ready? && w.get && w.lines.size == 1, w.lines.map(&:last).join(" | "))
  end
end

# --- modrb_host's side --------------------------------------------------------------------

test "version" do
  v, r = BUILD
  { "another version" => ["ready", "9.9.9", r], "another revision" => ["ready", v, "#{r}x"], "a revision cut short" => ["ready", v, r[0..-2]], **OTHER_HOSTS }.each do |what, program|
    watch(program: program) do |w|
      w.start
      failed = w.failed?(5)
      gone = wait_for(3) { !alive?(w.host) }
      sleep 0.5
      report("version: #{what}: failed at once, and ended", failed && gone && w.read("starts").size == 1 && w.state.values == [STARTING, FAILED], "#{w.read('starts').size} starts, #{w.state.values.inspect}")
      report("version: #{what}: one line, crit", w.lines.size == 2 && w.lines[1][1] == "crit", w.lines.map(&:last).join(" | "))
      w.retire
      report("version: #{what}: exit 0 with its generation", w.exit_code == 0, w.status.inspect)
    end
  end
  watch(program: ["ready", v, r]) { |w| w.start; report("version: the right one", w.ready?(5)) }
  watch(program: ["long", v, r]) { |w| w.start; report("version: a very long line before READY", w.ready?(5)) }
end

test "waits" do
  { "never asks for its input" => ["silent", {}], "never reads its input" => ["unread", { "BIG" => fake("unread") + "x" * 300_000 }] }.each do |what, (mode, vars)|
    watch(program: [mode], waits: 30, delays: 1, vars: vars) do |w|
      s = now
      w.start
      again = wait_for(10) { w.read("starts").size == 2 }
      report("waits: a modrb_host that #{what} is ended and counts as a failure", again && (now - s).between?(0.9, 2.5) && w.lines(/30 s/).size == 1 && w.lines(/failure 1\b/).size == 1,
             "#{(now - s).round(2)} s at 30 times the speed; #{w.lines.map(&:last).join(' | ')}")
    end
  end
  watch(waits: 30, plan: ["sleep 4"]) do |w|
    w.start
    sleep 3
    report("waits: an app that takes long to load stays \"starting\"", w.state.values == [STARTING] && w.read("starts").size == 1)
    report("waits: and is then ready", w.ready? && w.read("starts").size == 1 && w.lines.size == 1)
  end
  watch(program: ["partial"], waits: 30) do |w|
    w.start
    sleep 2
    report("waits: half a READY is not ready", w.state.values == [STARTING] && w.read("starts").size == 1)
  end
end

# Another process that writes to a log's pipe, and is stuck there while it is
# full. The watcher must have the pipe before: Ruby's spawn looks at its mode,
# which on Windows waits for such a write.
def other_writer(io)
  Process.spawn(RbConfig.ruby, "-e", "loop { $stdout.syswrite(%(x) * 4096) }", out: io, err: File::NULL).tap { sleep 1 }
end

# Nobody reads the log: lines are lost, the watcher goes on.
test "log" do
  watch(program: ["ready", *BUILD]) do |w|
    r, full = log_pipe
    w.spawn(err: full)
    asked = w.asked?
    other = other_writer(full)
    s = now
    w.give
    up = w.ready?(6)
    w.retire
    report("log: a pipe that is full holds nothing up", asked && up && w.exit_code(6) == 0 && alive?(other), "#{(now - s).round(1)} s, #{w.status.inspect}")
    Process.kill("KILL", other)
    Process.wait(other)
    r.close
  end
  # Room in the pipe is there for a moment only, and the other writer may take it
  # between the watcher's look and its write.
  watch do |w|
    r, full = log_pipe
    w.start(err: full)
    up = w.ready?(10)
    first = w.host
    reader = Thread.new { loop { r.readpartial(4096); sleep 0.02 } rescue nil }
    other = other_writer(full)
    s = now
    w.cmd("exit 1")
    again = wait_for(6) { w.host != first && w.state.value == READY }
    report("log: another writer keeps the pipe full: an app that ends is started again", up && again && w.get, "after #{(now - s).round(1)} s")
    s = now
    w.retire
    report("log: another writer keeps the pipe full: and it stops on time", w.exit_code(8) == 0 && !alive?(w.host), "#{(now - s).round(1)} s, #{w.status.inspect}")
    report("log: the other writer goes on#{", its end still waits" unless WINDOWS}", alive?(other) && (WINDOWS || !full.nonblock?))
    Process.kill("KILL", other)
    Process.wait(other)
    reader.kill
    r.close
  end
  watch(program: ["ready", *BUILD], name: "a\n[forged] line") do |w|
    w.start
    w.ready?(5)
    report("log: a name can't start a line", !w.log.empty? && w.log.lines.all? { |l| l.start_with?("[") && !l.start_with?("[forged]") }, w.log[0, 150])
  end
end

test "dir" do
  dir = Dir.mktmpdir("modrb-cwd")
  watch(dir: dir) do |w|
    w.start
    w.ready?
    w.get("/report")
    report("dir: the app's working directory", w.read("report").include?("cwd #{File.realpath(dir)}"), w.read("report").grep(/^cwd/).join)
  end
  watch(dir: "/no/such/dir", delays: 1000) do |w|
    w.start
    report("dir: one that isn't there: failed after six tries", w.failed?(10) && w.read("starts").empty? && w.lines(NO_DIR).size == 6, w.lines.last.to_a.last)
  end
  Dir.rmdir(dir)
end

platform_tests
TESTS.select! { |name, _| name =~ only } if only
abort "rows.rb: --only matched no test" if TESTS.empty?
TESTS.each { |_, body| body.call }
puts $fails.zero? ? "ALL PASS" : "#{$fails} FAILED"
exit($fails.zero? ? 0 : 1)
