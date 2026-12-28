# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# How an httpd child ends when the main config's app ends its Ruby VM, or when
# httpd stops, also with an at_exit that never returns, and what it still does
# for others then (src/app_abort.c): a real httpd with one child. Arguments:
# harness.rb's. test/supervisor/linux-supervisor.sh --rows abort builds and runs
# it, under event, prefork and worker; under worker only what differs there.

require "io/wait"
require "socket"
require_relative "../supervisor/site"

ROOT = File.join(DIR, "root")
FileUtils.mkdir_p(File.join(ROOT, "static"))
BIG = WINDOWS ? 400_000_000 : 20_000_000 # Windows takes much of a file into its own buffers
File.binwrite(File.join(ROOT, "static", "big.bin"), "x" * BIG)
File.write(File.join(ROOT, "static", "small.txt"), "small\n")
REFUSE = File.join(DIR, "refuse") # while it is there, the test build refuses connections
ENDING = /ending this child \(pid \d+\)/
EVENT = !WINDOWS && MPM == "event"
THREADED = !WINDOWS && MPM != "prefork" # a child has many connections, and ends itself
WORKER = !WINDOWS && MPM == "worker"

# The first process of it never gets through its at_exit.
HANG = write("hang.rb", "at_exit { File.write('#{DIR}/hung', '') && loop { sleep 60 } unless File.exist?('#{DIR}/hung') }\n" + File.read(MAIN))

def load_modules(*names) = names.map { |n| "LoadModule #{n}_module \"#{File.join(MODULES, "mod_#{n}.so")}\"\n" }.join

# One child, so that there is no doubt whose connection it is.
ONE = "ServerLimit 1\nStartServers 1\n#{THREADED ? "ThreadsPerChild 25\nMaxRequestWorkers 25\nMinSpareThreads 1\nMaxSpareThreads 25" : 'MaxRequestWorkers 1'}\n"
STATIC = "DocumentRoot \"#{ROOT}\"\n<Location /static>\nRubyHandler Off\n</Location>\n"

def main_app(*lines, file: MAIN) = "#{ONE unless WINDOWS}#{MAIN_LINES.sub(MAIN, file)}#{STATIC}#{lines.join("\n")}\n"

def kids(site) = processes.select { |p| p.ppid == site.pid && p.name == "httpd" }.map(&:pid)

# The site, once its app answers, and its child.
def one(*lines, vhosts: "", modules: [], **kw)
  FileUtils.rm_f(File.join(DIR, "hung"))
  site(vhosts, main: load_modules(*modules) + main_app(*lines, **kw), env: { "MODRB_TEST_REFUSE" => REFUSE }) do |s|
    report("the app answers", false, s.log.lines.last(3).join(" ")) or next unless s.main?(60)
    yield s, kids(s).first
  end
end

# --- clients --------------------------------------------------------------------

def connect(site) = TCPSocket.new("127.0.0.1", site.r.port)
def request(path, *head) = ["GET #{path} HTTP/1.1", "Host: main.test", *head].join("\r\n") + "\r\n\r\n"

Got = Struct.new(:bytes, :secs) do
  def whole? = bytes == BIG
  def to_s = "#{bytes} of #{BIG} bytes in #{secs.round(1)} s"
end

# The large file, read in about secs seconds.
def download(site, secs)
  io = Socket.new(:INET, :STREAM)
  io.setsockopt(:SOCKET, :RCVBUF, 65_536)
  io.connect(Socket.sockaddr_in(site.r.port, "127.0.0.1"))
  io.write(request("/static/big.bin", "Connection: close"))
  Thread.new do
    t = now
    raw = 0
    head = nil
    begin
      loop do
        part = io.readpartial(65_536)
        head ||= part.index("\r\n\r\n") + 4
        raw += part.bytesize
        ahead = raw * secs.to_f / BIG - (now - t)
        sleep(ahead) if ahead.positive?
      end
    rescue EOFError, SystemCallError
      nil
    end
    io.close
    Got.new(raw - head.to_i, now - t)
  end
end

# A connection that got an answer and stays open for the next request.
def kept(site, path = "/static/small.txt")
  io = connect(site)
  io.write(request(path))
  text = +""
  text << io.readpartial(4096) until text.end_with?("small\n", "main app")
  io
end

# HTTP/2 without TLS: ask for the paths, each a stream, and read what comes for
# a second.
def h2(site, *paths)
  frame = ->(type, flags, stream, body = "") { [body.bytesize].pack("N")[1..] + [type, flags, stream].pack("CCN") + body.b }
  io = connect(site)
  io.write("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n".b + frame.(4, 0, 0))
  paths.each_with_index { |p, i| io.write(frame.(1, 5, i * 2 + 1, "\x82\x86\x04".b + [p.size].pack("C") + p + "\x01\x09main.test")) }
  got = +"".b
  t = now
  got << io.readpartial(65_536) while now - t < 1 && io.wait_readable(1 - (now - t))
  [io, got.scan(/small\n/n).size]
end

# Until the child has ended, in seconds, from the app's abort on.
def abort_app(site, child, limit = 45)
  t = now
  site.r.get("main.test", "/abort")
  yield if block_given?
  within(limit) { !alive?(child) } && now - t
end

def ending(site) = site.log.lines.grep(ENDING).map { |l| l[/mod_rb: .*/] }.join(" | ")

# --- other connections of that child ----------------------------------------------

test "download" do
  next unless THREADED

  one("KeepAliveTimeout 60") do |s, child|
    d = download(s, 15)
    sleep 1.5
    took = abort_app(s, child)
    got = d.value
    report("download: a slow static one is whole after an abort", got.whole?, got.to_s)
    report("download: the child ends right after it, with nothing cut", took&.between?(5, 25) && !ending(s).include?("cut"), "#{took&.round(1)} s; #{ending(s)}")
    report("download: then a new child serves", s.main?(10) && kids(s) != [child])
  end
end

test "too-long" do
  next unless THREADED

  one do |s, child|
    d = download(s, 60)
    sleep 1.5
    took = abort_app(s, child)
    got = d.value
    report("too-long: one that takes longer than 30 s is cut", !got.whole? && took&.between?(29, 36), "#{got}; the child ended after #{took&.round(1)} s")
    report("too-long: and the log says so", ending(s).include?("with 1 other connection(s) still busy after 30 s; they are cut"), ending(s))
    report("too-long: then a new child serves", s.main?(10))
  end
end

if EVENT # with worker an idle connection keeps a thread, as it always did
  test "idle" do
    one("KeepAliveTimeout 60", "Protocols h2c http/1.1", modules: %w[http2]) do |s, child|
      idle = [kept(s), kept(s, "/")]
      two, streams = h2(s, *["/static/small.txt"] * 5)
      report("idle: HTTP/2: five streams are answered", streams == 5, streams.to_s)
      took = abort_app(s, child)
      report("idle: idle connections, one of HTTP/2 too, don't delay the new child", took && took < 4 && !ending(s).include?("cut") && s.main?(10), "#{took&.round(1)} s; #{ending(s)}")
      [*idle, two].each(&:close)
    end
  end

  # Every way a connection can end. If one of them were left in the count, the
  # child would wait 30 s; if one were taken off twice, it would too, as the
  # count wraps around, or it would miss the download.
  test "count" do
    lines = ["KeepAliveTimeout 1", "Protocols h2c http/1.1", "<Location /back>", "RubyHandler Off", "ProxyPass http://127.0.0.1:8124/static keepalive=On", "</Location>"]
    [false, true].each do |busy|
      one(*lines, modules: %w[http2 proxy proxy_http]) do |s, child|
        Array.new(20) { kept(s) }.each(&:close)                      # by the client, while idle
        late = Array.new(20) { kept(s) }                             # by httpd, while idle
        Array.new(5) { h2(s, "/static/small.txt", "/", "/static/small.txt").first }.each(&:close)
        Array.new(10) { connect(s) }.each(&:close)                   # without a request
        gone = Array.new(5) { connect(s).tap { |io| io.write(request("/static/big.bin")) } } # in the middle of an answer
        sleep 0.3
        gone.each(&:close)
        back = Array.new(5) { s.r.get("main.test", "/back/small.txt")&.code }
        File.write(REFUSE, "")
        refused = Array.new(10) { io = connect(s); io.write(request("/static/small.txt")); (io.read rescue "").to_s.tap { io.close } }
        File.delete(REFUSE)
        ended = late.count { |io| io.wait_readable(5) && io.read.empty? }
        late.each(&:close)
        what = "#{ended} closed by httpd, #{refused.count(&:empty?)} refused, #{back.tally} through the proxy"
        report("count: each kind of connection was there", ended == 20 && refused.all?(&:empty?) && back == ["200"] * 5 && kids(s) == [child], what)
        d = download(s, 12) if busy
        sleep 3.5 # what is closing has its two seconds
        took = abort_app(s, child)
        if busy
          got = d.value
          report("count: after them a download is still seen", got.whole? && took&.between?(3, 20), "#{got}; #{took&.round(1)} s; #{ending(s)}")
        else
          report("count: after them nothing is left in it", took && took < 4 && !ending(s).include?("cut"), "#{took&.round(1)} s; #{ending(s)}")
        end
      end
    end
  end
end

# --- an at_exit that never returns -------------------------------------------------

COUNTED = "counted as an app abort" # what the parent or the next child says of a crash

# The app's aborts as the log counts them.
def aborts(site) = site.log.scan(/the app ended the Ruby VM \(an exception; abort (\d+) of/).flatten.map(&:to_i)

test "hang" do
  one(file: HANG) do |s, child|
    took = nil
    fresh = nil
    t = now
    took = abort_app(s, child) { fresh = Thread.new { sleep 1; within(45) { s.r.get("main.test", "/")&.code == "200" } && now - t } }
    report("hang: an abort: after 30 s a new child serves", fresh.value&.between?(29, 36), "#{fresh.value&.round(1).inspect} s")
    report("hang: and the old one ends", took&.between?(29, 36), "#{took&.round(1).inspect} s")
    report("hang: the log says why", s.log.scan("Ruby has not stopped 30 s after the app ended it").size == 1)
    second = kids(s).last
    took = abort_app(s, second)
    s.main?(10)
    report("hang: one abort was counted, and the next, an ordinary one, is the second", took && took < 8 && aborts(s) == [1, 2] && !s.log.include?(COUNTED), "#{aborts(s).inspect}, #{took&.round(1).inspect} s; #{s.log.lines.grep(/#{COUNTED}/).first}")
  end
end unless WORKER

test "hang-others" do
  one(file: HANG) do |s, child|
    d = nil
    took = abort_app(s, child, 80) { d = download(s, 40) }
    got = d.value
    report("hang-others: a download of 40 s in that child is whole", got.whole? && aborts(s) == [1], got.to_s)
    report("hang-others: then the child ends, with nothing cut", took&.between?(33, 46) && !ending(s).include?("cut") && !s.log.include?(COUNTED), "#{took&.round(1).inspect} s; #{ending(s)}")
    report("hang-others: and a new one serves", s.main?(10))
  end
end

# --- httpd's own stops and restarts ---------------------------------------------------

STOPS = if WINDOWS
          { "stop" => ["shutdown", 28, 36], "restart" => ["restart", 28, 40] }
        else # httpd itself kills after about ten seconds
          { "stop" => [:TERM, 0, 15], "restart" => [:HUP, 0, 15], "graceful restart" => [:USR1, 28, 40], "graceful stop" => [:WINCH, 28, 40] }
        end

# Seconds until the old child, httpd (after a stop) and the old watcher ended.
def stopping(site, app, child, how, stop)
  watcher = site.watcher(app)
  t = now
  WINDOWS ? Win32.httpd_event(site.pid, how) : Process.kill(how, site.pid)
  took = {}
  within(60) do
    took[:child] ||= now - t unless alive?(child)
    took[:watcher] ||= now - t unless alive?(watcher)
    took[:httpd] ||= now - t if stop && (Process.wait(site.pid, Process::WNOHANG) rescue true)
    took.size == (stop ? 3 : 2)
  end
  took
end

STOPS.each do |name, (how, from, to)|
  test "hang-#{name.tr(' ', '-')}" do
    a = App.new("a.test")
    one(file: HANG, vhosts: a.vhost) do |s, child|
      s.ready?(a)
      took = stopping(s, a, child, how, name.end_with?("stop"))
      text = took.map { |k, v| "#{k} #{v.round(1)} s" }.join(", ")
      report("hang: #{name}: the old child ends", took[:child]&.between?(from, to), text)
      report("hang: #{name}: httpd ends", took[:httpd]&.between?(from, to), text) if name.end_with?("stop")
      report("hang: #{name}: a new child serves", s.main?(20)) unless name.end_with?("stop")
      report("hang: #{name}: the watcher from before ends too", took[:watcher] && took[:watcher] < to + 15, text)
      report("hang: #{name}: nothing counted as an abort", !s.log.include?(COUNTED), s.log.lines.grep(/#{COUNTED}/).first.to_s)
    end
  end unless WORKER
end

# --- the ordinary ways ------------------------------------------------------------------

test "ordinary" do
  one do |s, child|
    took = abort_app(s, child)
    report("ordinary: an abort: a new child", took && took < 4 && s.main?(10) && aborts(s) == [1] && !s.log.include?("has not stopped") && !s.log.include?(COUNTED), "TIME abort #{took&.round(2).inspect} s")
  end
  STOPS.each do |name, (how, *)|
    a = App.new("a.test")
    one(vhosts: a.vhost) do |s, child|
      s.ready?(a)
      took = stopping(s, a, child, how, name.end_with?("stop"))
      report("ordinary: #{name}", took.size == (name.end_with?("stop") ? 3 : 2) && took.values.max < 8 && !s.log.include?("has not stopped") && !s.log.include?(COUNTED), "TIME #{name}: #{took.map { |k, v| "#{k} #{v.round(2)} s" }.join(', ')}")
    end
  end
end unless WORKER

finish
