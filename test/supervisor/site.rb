# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# What the supervisor's tests share (rows.rb, windows.rb, root.rb, and
# test/handoff/rows.rb): an httpd
# with vhost apps, its processes, and what the handler modrb-test-app of the
# test build (test/config/mod_rb_test.c) says about them.

require "etc"
require "fileutils"
require "securerandom"
require_relative "../config/harness"
require_relative "../watch/win32" if WINDOWS

BUILD = File.dirname(MODULE)
EXE = WINDOWS ? ".exe" : ""
CLIENT = File.join(BUILD, "modrb_host_test#{EXE}")
APP_RB = File.expand_path("../watch/app.rb", __dir__)
RUN = File.join(DIR, "mod_rb") # the sockets' directory
STARTING, READY, FAILED, WAITING = 1, 2, 3, 4
MIB = 1024 * 1024

def now
  Process.clock_gettime(Process::CLOCK_MONOTONIC)
end

# Like harness.rb's wait_for, but gives nil after the limit.
def within(limit)
  t = now
  until (r = yield)
    return nil if now - t > limit

    sleep 0.05
  end
  r
end

# --- processes ----------------------------------------------------------------

Proc_ = Struct.new(:pid, :name, :ppid)

def processes
  return Win32.processes.map { |pid, name, ppid| Proc_.new(pid, name.delete_suffix(".exe"), ppid) } if WINDOWS

  Dir.children("/proc").grep(/\A\d+\z/).filter_map do |p|
    s = File.binread("/proc/#{p}/stat")
    name = s[/\((.*)\)/m, 1]
    state, ppid = s[s.rindex(")") + 2..].split
    Proc_.new(p.to_i, name, ppid.to_i) unless state == "Z"
  rescue SystemCallError
    nil
  end
end

def alive?(pid)
  return Win32.alive?(pid) if WINDOWS

  processes.any? { |p| p.pid == pid }
end

# How long ago it started, in seconds; nil if it is gone.
def age(pid)
  return Win32.age(pid) if WINDOWS

  s = File.binread("/proc/#{pid}/stat")
  ticks = s[s.rindex(")") + 2..].split[19].to_f
  File.read("/proc/uptime").to_f - ticks / Etc.sysconf(Etc::SC_CLK_TCK)
rescue SystemCallError
  nil
end

def command(pid)
  return Win32.command(pid) if WINDOWS

  File.binread("/proc/#{pid}/cmdline").split("\0")
rescue SystemCallError
  []
end

# {"a.test" => [pids]}: the watchers of this httpd.
def watchers(parent)
  processes.select { |p| p.ppid == parent && p.name == "modrb_watch" }
           .group_by { |p| command(p.pid).each_cons(2).find { |k, _| k == "--name" }.to_a[1].to_s[/\A[^:]*/] }
           .transform_values { |l| l.map(&:pid) }
end

def sockets
  Dir.exist?(RUN) ? Dir.children(RUN).grep(/\Aapp-/).sort : []
end

# --- an httpd with vhost apps -----------------------------------------------------

# A directory with the module and its two programs; watch: what stands in for
# modrb_watch, a file of the build or a script's text.
def programs(name, mod: TEST_MODULE, watch: "modrb_watch")
  dir = File.join(DIR, "modules-#{name}")
  return File.join(dir, File.basename(mod)) if Dir.exist?(dir)

  Dir.mkdir(dir)
  FileUtils.cp([mod, File.join(BUILD, "modrb_host#{EXE}")], dir)
  to = File.join(dir, "modrb_watch#{EXE}")
  watch.include?("\n") ? File.write(to, watch) : FileUtils.cp(File.join(BUILD, watch + EXE), to)
  File.chmod(0o755, to)
  File.join(dir, File.basename(mod))
end

MAIN = write("main.rb", <<~'RUBY')
  lambda do |env|
    case env["PATH_INFO"]
    when "/sleep" then sleep env["QUERY_STRING"].to_f
    when "/abort" then Thread.new { sleep 0.2; Thread.main.raise("told to abort") }
    when "/crash" then require("fiddle") && Fiddle::Function.new(Fiddle.dlopen("ucrtbase.dll")["abort"], [], Fiddle::TYPE_VOID).call
    end
    [200, { "content-type" => "text/plain" }, ["main app"]]
  end
RUBY

# A vhost's app as the test sees it: its directory (test/watch/app.rb).
class App
  attr_reader :name, :dir

  class << self
    attr_accessor :owner # who the apps run as, with a root parent
  end

  def initialize(name, plan: [], file: APP_RB)
    @name = name
    @file = file
    @dir = Dir.mktmpdir("app", DIR)
    File.write(File.join(@dir, "plan"), plan.map { |l| "#{l}\n" }.join)
    FileUtils.chown_R(App.owner, nil, @dir) if App.owner
  end

  def read(file) = (File.readlines(File.join(@dir, file), chomp: true) rescue [])
  def starts = read("starts").map(&:to_i)
  def host = starts.last.to_i

  def cmd(text)
    File.write(File.join(@dir, "cmd.new"), text)
    File.rename(File.join(@dir, "cmd.new"), File.join(@dir, "cmd"))
  end

  def vhost(*lines)
    plain(@name, "RubyApp \"#{@file}\"", "RubyEnv MODRB_T_DIR \"#{@dir}\"", *lines,
          "<Location />", "Require all granted", "RubyHandler On", "</Location>",
          "<Location /modrb-test>", "RubyHandler Off", "SetHandler modrb-test-app", "</Location>")
  end
end

# What one httpd child had of an app when it was asked.
View = Struct.new(:text) do
  def [](key) = text[/^#{key} (.*)$/, 1]
  def state = self["state"].to_i
  def path = self["path"]
  def token = self["token"]

  # Ask the app itself, over its socket.
  def get(path = "/get", timeout: 20)
    out, = Open3.capture2e({ "MODRB_HOST_PATH" => path, "MODRB_HOST_TIMEOUT_MS" => (timeout * 1000).to_s }, CLIENT, self.path.to_s, token.to_s, "get")
    out.include?("PASS")
  end
end

# The httpd, and what the tests ask of it.
class Site
  attr_reader :r

  def initialize(running)
    @r = running
  end

  def pid = r.pid

  def view(app, wait: nil)
    x = r.get(app.name, "/modrb-test#{"?#{wait}" if wait}")
    v = View.new(x&.body.to_s)
    $values[v.token] ||= "the token of #{app.name}" if v.token
    v
  end

  def state(app) = view(app).state
  def ready?(app, limit = 30) = within(limit) { (v = view(app)).state == READY && v.get && v }
  def failed?(app, limit = 30) = !!within(limit) { state(app) == FAILED }
  def main?(limit = 30) = !!within(limit) { r.get("main.test", "/")&.body == "main app" }
  def log = r.text
  def watcher(app) = watchers(pid)[app.name].to_a.last
  def lines(app, match = //) = log.lines.select { |l| l.include?("vhost app #{app.name}") && l =~ match }
  def up? = alive?(pid)

  # The other apps, asked again and again while the block runs: how many
  # answers, and how many failures.
  def answering(*apps)
    good = bad = 0
    stop = false
    views = apps.to_h { |a| [a, view(a)] }
    t = Thread.new do
      until stop
        [r.get("main.test", "/")&.body == "main app", *views.values.map(&:get)].each { |ok| ok ? good += 1 : bad += 1 }
        sleep 0.05
      end
    end
    yield
    stop = true
    t.join
    [good >= 1 + apps.size && bad.zero?, "#{good} answers, #{bad} failures"]
  end
end

MAIN_LINES = "RubyApp \"#{MAIN}\"\nRubyThreads 4\n<Location />\nRequire all granted\nRubyHandler On\n</Location>\n"

def config(vhosts, main: MAIN_LINES)
  main + plain("main.test") + vhosts
end

$sites = 0
def site(vhosts, env: {}, mod: programs("real"), main: MAIN_LINES, fds: {}, args: [])
  $sites += 1
  running("site#{$sites}", config(vhosts, main: main), env: env, mod: mod, fds: fds, args: args) do |r|
    s = Site.new(r)
    yield s
  ensure
    leak = leaks(r.text)
    report("no secret in the log", false, leak.join(", ")) unless leak.empty?
  end
end

# After an httpd has ended: nothing of it may be left. What is, is named, with its
# pid and age.
def nothing_left(name, pids, sockets_too: true, limit: 3)
  left = nil
  ok = within(limit) { (left = processes.select { |p| pids.include?(p.pid) }).empty? }
  names = left.map { |p| "#{p.name} #{p.pid}, #{age(p.pid)&.round(1) || '?'} s old" }
  files = sockets_too ? sockets : []
  report("#{name}: no process#{' or socket file' if sockets_too} is left", ok && files.empty? && !pids.empty?,
         ok ? files.join(", ") : "#{left.size} of #{pids.size} processes after #{limit} s: #{names.join('; ')}")
end

# Every process of an app or a watcher that this httpd has now.
def of(site)
  all = processes
  w = all.select { |p| p.ppid == site.pid && p.name == "modrb_watch" }.map(&:pid)
  w + all.select { |p| w.include?(p.ppid) }.map(&:pid)
end

def sha(text) = Digest::SHA1.hexdigest(text)
