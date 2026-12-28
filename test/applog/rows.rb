# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The log lines of virtual hosts' apps (per-vhost apps, finding 8), on Windows
# and Linux: a real httpd, whose ErrorLog files are read. Arguments:
# harness.rb's. The app is app.rb here, which is also the main config's app, so
# that the lines of the two can be compared. On Linux
# test/supervisor/linux-supervisor.sh --rows applog builds and runs it.

require "digest/sha1"
require "rbconfig"
require "socket"
require_relative "../supervisor/site"

APPLOG_RB = File.join(__dir__, "app.rb")
LOGGER = File.join(__dir__, "logger.rb")

$main_app = App.new("main.test", file: APPLOG_RB)
MAIN_TOO = "RubyApp \"#{APPLOG_RB}\"\nRubyEnv MODRB_T_DIR \"#{$main_app.dir}\"\nRubyThreads 4\n<Location />\nRequire all granted\nRubyHandler On\n</Location>\n"

def app(name = "a.test", **kw) = App.new(name, file: APPLOG_RB, **kw)

# An ErrorLog of its own: the file's path, and the line for it.
def file_log(name)
  path = File.join(DIR, "#{name}-#{SecureRandom.hex(3)}.log")
  [path, "ErrorLog \"#{path}\""]
end

def piped_log(name, go: nil)
  path = File.join(DIR, "#{name}-#{SecureRandom.hex(3)}.log")
  words = [RbConfig.ruby, LOGGER, path, *go].map { |w| "\\\"#{w}\\\"" }.join(" ")
  [path, "ErrorLog \"|#{words}\""]
end

Entry = Struct.new(:level, :pid, :text)

# The entries of a log that have mod_rb's format, and the lines that haven't.
def entries(path)
  text = File.exist?(path) ? File.binread(path) : "".b
  text.lines(chomp: true).map do |l|
    l =~ /\A\[\w{3} \w{3} \d\d \d\d:\d\d:\d\d\.\d{6} \d{4}\] \[rb:(\w+)\] \[pid (\d+)(?::tid \d+)?\] (.*)\z/n ? Entry.new($1, $2.to_i, $3) : l
  end
end

def said(path, stream = nil)
  entries(path).grep(Entry).select { |e| e.text.start_with?("mod_rb #{stream || 'std'}") }
end

def post(site, host, path, body = "", timeout: 30)
  Net::HTTP.start("127.0.0.1", site.r.port, read_timeout: timeout) do |h|
    h.max_retries = 0
    h.post(path, body, "Host" => host, "Content-Type" => "application/octet-stream")
  end
rescue SystemCallError, IOError, Timeout::Error
  nil
end

# Wait until the text is in the log.
def comes(path, text, limit = 10) = !!within(limit) { File.exist?(path) && File.binread(path).include?(text) }

# The site, once every app answers. Its logs are searched for secrets.
def apps(vhosts, *all, main: MAIN_TOO, **kw)
  secret = fake("secret")
  vhosts = "Define SRC #{secret}\n#{vhosts.gsub('</VirtualHost>', "RubyPassEnv KEY SRC\n</VirtualHost>")}"
  site(vhosts, main: main, **kw) do |s|
    up = all.all? { |a| s.ready?(a, 60) } && within(60) { post(s, "main.test", "/")&.code == "200" }
    tokens = all.map { |a| s.view(a).token }
    up ? yield(s) : report("the apps answer", false, s.log.lines.last(3).join(" "))
    logs = Dir.glob(File.join(DIR, "*.log")).to_h { |f| [File.basename(f), File.binread(f)] }
    found = logs.select { |_, t| [secret, *tokens].compact.any? { |v| t.include?(v) } }.keys
    report("no secret in any log", false, found.join(", ")) unless found.empty?
  end
end

# --- whose log --------------------------------------------------------------------

test "own" do
  a, b, c = app, app("b.test"), app("c.test")
  (log_a, own_a), (log_b, own_b) = file_log("a"), file_log("b")
  apps(a.vhost(own_a) + b.vhost(own_b) + c.vhost, a, b, c) do |s|
    [a, b, c].each { |x| %w[stdout stderr].each { |io| post(s, x.name, "/#{io}", "#{io} of #{x.name}\n") } }
    main = s.r.files.last
    where = { a => log_a, b => log_b, c => main }
    where.each { |x, log| comes(log, "stderr of #{x.name}") }
    where.each do |x, log|
      mine = %w[stdout stderr].map { |io| Entry.new("notice", x.host, "mod_rb #{io}: #{io} of #{x.name}") }
      others = where.values - [log]
      report("own: #{x.name}'s output is in its virtual host's log#{' (the main one)' if x == c}, and in no other", said(log).select { |e| mine.include?(e) }.size == 2 && others.none? { |o| File.binread(o).include?("of #{x.name}") }, said(log).map(&:to_a).inspect[0, 300])
      started = "vhost app #{x.name}"
      report("own: #{x.name}: and so is its watcher's line", entries(log).grep(Entry).count { |e| e.text.include?(started) && e.text.include?("started modrb_host, pid #{x.host}") } == 1 && others.none? { |o| File.binread(o).include?("#{started}:") && File.binread(o).include?("started modrb_host, pid #{x.host}") })
    end
    report("own: every line has httpd's default format", [log_a, log_b].all? { |l| entries(l).grep(String).empty? && !entries(l).empty? }, entries(log_a).grep(String).first.to_s[0, 200])
  end
end

test "lines" do
  a = app(plan: ["ok", "raise"])
  log, own = file_log("a")
  apps(a.vhost(own), a) do |s|
    dead = s.watcher(a)
    a.cmd("exit 7")
    comes(log, "code 7") && within(20) { a.starts.size == 3 } && s.ready?(a)
    got = entries(log).grep(Entry)
    failed = got.select { |e| e.text.include?("told to fail") }
    report("lines: modrb_host's own, an app that can't be loaded: its level and pid, in the virtual host's log", failed.any? && failed.all? { |e| %w[error crit].include?(e.level) && e.pid == a.starts[1] && !e.text.start_with?("mod_rb std") }, failed.map(&:to_a).inspect[0, 300])
    report("lines: and not in the main log", !s.log.include?("told to fail") && !s.log.include?("code 7"))
    unless WINDOWS
      Process.kill(:KILL, dead)
      report("lines: httpd's parent's, a watcher that ended", within(15) { entries(log).grep(Entry).any? { |e| e.pid == s.pid && e.level == "error" && e.text.include?("starting it again") } } && !s.log.include?("starting it again"), entries(log).grep(Entry).select { |e| e.pid == s.pid }.map(&:to_a).last.inspect)
    end
  end
end

# --- the text ---------------------------------------------------------------------------

test "text" do
  a = app
  log, own = file_log("a")
  apps(a.vhost(own), a) do |s|
    { "a line" => "hello", "several" => "one\ntwo\n\nfour", "CR LF" => "one\r\ntwo\r", "tabs and control characters" => "a\tb\e[31mred\a\b\v\f\x01\x7f\rback", "a backslash and quotes" => 'C:\new "q" \'s\'',
      "UTF-8" => "gr\u00fc\u00dfe \u{1f600}", "bytes that are no text" => "\x80\xff\xfe".b, "a NUL" => "a\0b", "a long one" => "y" * 20_000, "just as long as a piece" => "z" * 7680 }.each_with_index do |(what, text), i|
      pair = [["main.test", s.r.files.last], ["a.test", log]].map do |host, file|
        n = said(file).size
        %w[stdout stderr].each do |io|
          post(s, host, "/#{io}", text.b + "\nend #{io} #{i}\n")
          comes(file, "end #{io} #{i}")
        end
        said(file).drop(n)
      end
      main, mine = pair.map { |l| l.map { |e| [e.level, e.text] } }
      report("text: #{what}: as from the main config's app", main == mine && mine.size >= 4, main == mine ? "#{mine.size} entries" : "#{main.inspect[0, 200]} | #{mine.inspect[0, 200]}")
    end
    post(s, a.name, "/stdout", "\x01" * 20_000 + "\nend of all\n")
    comes(log, "end of all")
    report("text: 20,000 control characters: in pieces, none is lost", File.binread(log).scan("\\x01").size == 20_000 + 2 && File.binread(log).lines.all? { |l| l.bytesize <= 8192 }, File.binread(log).scan("\\x01").size.to_s)
  end
end

test "last" do
  a = app
  log, own = file_log("a")
  apps(a.vhost(own), a) do |s|
    %w[exit kill].each do |how|
      pid = a.host
      post(s, a.name, "/last/#{how}")
      comes(log, "modrb_host, pid #{pid}, ended")
      all = entries(log).grep(Entry)
      mine = all.select { |e| e.pid == pid }
      want = [*Array.new(200) { |i| "last #{i}" }, "no end"]
      got = %w[stdout stderr].map { |io| mine.map(&:text).grep(/\Amod_rb #{io}: /n).map { |t| t.delete_prefix("mod_rb #{io}: ") } }
      report("last: #{how}: all it wrote before its end is there, the line without an end too", got == [want, want], got.map(&:size).inspect)
      ended = all.index { |e| e.text.include?("modrb_host, pid #{pid}, ended") }
      report("last: #{how}: and stands before the line about its end", ended && ended > all.rindex { |e| e.pid == pid }.to_i)
      within(20) { a.host != pid } && s.ready?(a)
    end
  end
end

test "child" do
  a = app
  log, own = file_log("a")
  apps(a.vhost(own), a) do |s|
    post(s, a.name, "/child")
    comes(log, "stderr: a child")
    got = said(log).select { |e| e.text.end_with?("a child") }
    report("child: the output of a process it started, with the app's pid", got.map(&:text).sort == ["mod_rb stderr: a child", "mod_rb stdout: a child"] && got.all? { |e| e.pid == a.host }, got.map(&:to_a).inspect)
    unless WINDOWS # there test/watch/windows.rb looks at the handles
      post(s, a.name, "/report")
      fds = within(5) { r = a.read("report"); r.grep(/^fd /) if r.any? }.to_a
      report("child: the app has no descriptor of the log", fds.any? && fds.grep(/^fd [12] pipe:/).size == 2 && fds.none? { |f| f.include?(".log") }, fds.join(", ")[0, 200])
    end
  end
end

# --- the level -----------------------------------------------------------------------------

test "level" do
  # LogLevel, RubyOutputLevel, and the level of its lines; nil: none
  all = { ["warn", nil] => "notice", ["warn", "info"] => nil, ["warn", "error"] => "error", ["debug", "debug"] => "debug", ["error rb:info", "info"] => "info", ["info rb:error", "warn"] => nil, ["trace8", "trace3"] => "trace3" }
  rows = all.each_with_index.map { |((limit, level), want), i| [app("l#{i}.test"), *file_log("l#{i}"), limit, level, want] }
  vhosts = rows.map { |a, _, own, limit, level, _| a.vhost(own, "LogLevel #{limit}", *("RubyOutputLevel #{level}" if level)) }.join
  apps(vhosts, *rows.map(&:first)) do |s|
    rows.each do |a, log, _, limit, level, want|
      post(s, a.name, "/stdout", "of a level\n")
      want ? comes(log, "of a level") : sleep(0.5)
      got = said(log).map(&:level)
      report("level: LogLevel #{limit}, RubyOutputLevel #{level || 'not set'}: #{want || 'nothing'}", got == [*want], got.inspect)
    end
  end
end

# modrb_host's own notices (finding 57): httpd writes one to a file whatever
# LogLevel says; syslog has none of them then (below).
NOTICES = ["mod_rb: loaded app from", "mod_rb: 4 worker threads"].freeze

test "notices" do
  rows = %w[warn error rb:info].each_with_index.map { |level, i| [app("n#{i}.test"), *file_log("n#{i}"), level] }
  apps(rows.map { |a, _, own, level| a.vhost(own, "LogLevel #{level}", "RubyThreads 4") }.join, *rows.map(&:first), main: "LogLevel warn\n#{MAIN_TOO}") do |s|
    main = entries(s.r.files.last).grep(Entry)
    report("notices: LogLevel warn: the main config's app has its notices in its log file", NOTICES.all? { |n| main.any? { |e| e.level == "notice" && e.text.start_with?(n) } })
    rows.each do |a, log, _, level|
      comes(log, NOTICES.last)
      got = entries(log).grep(Entry).select { |e| e.pid == a.host }
      report("notices: LogLevel #{level}: and so has a virtual host's app, once each", NOTICES.all? { |n| got.count { |e| e.level == "notice" && e.text.start_with?(n) } == 1 } && got.all? { |e| e.level == "notice" }, got.map(&:to_a).inspect[0, 300])
    end
  end
end

# --- a log program ------------------------------------------------------------------------------

test "piped" do
  a = app
  log, own = piped_log("a")
  apps(a.vhost(own), a) do |s|
    post(s, a.name, "/stdout", "#{'w' * 20_000}\n#{"\x02" * 5000}\nend of it\n")
    report("piped: its lines come to its log program", comes(log, "end of it") && comes(log, "started modrb_host"))
    text = File.binread(log)
    report("piped: in entries of at most 4,096 bytes, and nothing is lost", text.scan(/stdout: (w+)$/).flatten.sum(&:size) == 20_000 && text.scan("\\x02").size == 5000 && text.lines.all? { |l| l.bytesize <= 4096 } && entries(log).grep(String).empty?, "#{text.lines.map(&:bytesize).max} bytes at most, #{text.scan(/stdout: (w+)$/).flatten.map(&:size).inspect} in the pieces of the first line")
    unless WINDOWS
      flags = Dir.children("/proc/#{s.pid}/fd").filter_map { |fd| File.read("/proc/#{s.pid}/fdinfo/#{fd}")[/^flags:\s+(\d+)/, 1].to_i(8) if File.readlink("/proc/#{s.pid}/fd/#{fd}").start_with?("pipe:") } rescue []
      report("piped: httpd's own end of the pipe still waits (no O_NONBLOCK), and nothing had to be said about the watcher's", !text.include?("can't open the log's pipe") && flags.any? { |f| (f & 0o4001) == 1 }, flags.map { |f| f.to_s(8) }.join(" "))
    end
  end
end

test "hang" do
  a, b = app, app("b.test")
  go = File.join(DIR, "go-#{SecureRandom.hex(3)}")
  log, own = piped_log("a", go: go)
  all = nil
  apps(a.vhost(own) + b.vhost, a, b) do |s|
    post(s, a.name, "/flood")
    sleep 2
    report("hang: a log program that reads nothing: the app answers what writes nothing, and so do the others", s.view(a).get && s.view(b).get && post(s, "main.test", "/")&.code == "200")
    t = now
    a.cmd("exit 1")
    up = within(25) { a.starts.size == 2 } && s.ready?(a, 10)
    report("hang: the app ends: it is started again at once", up && now - t < 6, "#{(now - t).round(1)} s")
    post(s, a.name, "/flood")
    sleep 3 # what the first one left has its time
    all = of(s)
    File.write(go, "")
    report("hang: once it reads, the lines of the ends are there, and one says that output was lost", comes(log, "code 1", 15) && comes(log, "is lost", 15), entries(log).grep(Entry).reject { |e| e.text.start_with?("mod_rb std") }.map(&:text).join(" | ")[0, 400])
    report("hang: and the app's output goes on", within(10) { said(log).any? { |e| e.pid == a.host } })
  end
  nothing_left("hang", all) if all
end

# httpd ends a virtual host's log program as it starts the next one.
test "gone" do
  a = app
  log, own = piped_log("a")
  apps(a.vhost(own), a) do |s|
    old = a.host
    asked = Thread.new { t = now; [post(s, a.name, "/late", timeout: 40)&.body, now - t] }
    sleep 0.7
    s.r.restart
    body, took = asked.value
    report("gone: a graceful restart: a request to the old app that writes 500 KB afterwards isn't held up", body == old.to_s && took < 12, "#{body.inspect}, #{took.round(1)} s")
    up = within(30) { a.host != old } && s.ready?(a)
    post(s, a.name, "/stdout", "to the new one\n")
    report("gone: the new app's lines come to the new log program", up && comes(log, "to the new one") && said(log).last.pid == a.host)
    report("gone: the old app ends", within(20) { !alive?(old) })
  end
end

# --- syslog -----------------------------------------------------------------------

unless WINDOWS # httpd takes "syslog" as a file's name there
  require "json"

  # What the journal has with this tag: [facility, priority, pid, text].
  def journal(tag)
    out, = Open3.capture2("journalctl", "--no-pager", "--all", "-o", "json", "--since", "-10min", "SYSLOG_IDENTIFIER=#{tag}")
    out.lines.map { |l| JSON.parse(l) }.map { |j| [j["SYSLOG_FACILITY"].to_i, j["PRIORITY"].to_i, j["SYSLOG_PID"].to_i, j["MESSAGE"].to_s] }
  end

  def in_journal(tag, text, limit = 10) = !!within(limit) { journal(tag).any? { |e| e[3].include?(text) } }

  test "syslog" do
    next puts("SKIP syslog : no /dev/log or no journalctl here") unless File.socket?("/dev/log") && system("journalctl -n 0", out: File::NULL, err: File::NULL)

    id = SecureRandom.hex(4)
    tags = %w[a b c d].to_h { |n| [n, "modrb-#{n}-#{id}"] }
    a, b, c, d = app, app("b.test"), app("c.test"), app("d.test")
    file, own = file_log("d")
    apps(a.vhost("ErrorLog syslog:local3:#{tags["a"]}", "LogLevel rb:notice", "RubyOutputLevel warn") + b.vhost("ErrorLog syslog::#{tags["b"]}", "LogLevel trace8", "RubyOutputLevel trace3") +
         c.vhost("ErrorLog syslog:daemon:#{tags["c"]}", "LogLevel warn") + d.vhost(own), a, b, c, d) do |s|
      [a, b, c, d].each { |x| %w[stdout stderr].each { |io| post(s, x.name, "/#{io}", "#{io} of #{x.name}\tto syslog\n") } }
      in_journal(tags["a"], "stderr of a.test")
      want = ->(x, facility, priority, level) { %w[stdout stderr].map { |io| [facility, priority, x.host, "[rb:#{level}] [pid #{x.host}] mod_rb #{io}: #{io} of #{x.name}\\tto syslog"] } }
      got = journal(tags["a"])
      report("syslog: facility, tag, level and pid as its virtual host has them, in the journal", got.select { |e| e[3].include?("mod_rb std") }.sort == want.(a, 19, 4, "warn").sort, got.inspect[0, 400])
      report("syslog: its watcher's lines too", got.count { |f, p, pid, t| f == 19 && p == 5 && pid == s.watcher(a) && t.include?("started modrb_host, pid #{a.host}") } == 1)
      in_journal(tags["b"], "stderr of b.test")
      got = journal(tags["b"])
      report("syslog: no facility named: local7; trace3 is debug there", got.select { |e| e[3].include?("mod_rb std") }.sort == want.(b, 23, 7, "trace3").sort, got.inspect[0, 400])

      old = c.host
      c.cmd("exit 5")
      in_journal(tags["c"], "code 5")
      within(20) { c.host != old } && s.ready?(c)
      got = journal(tags["c"])
      report("syslog: LogLevel warn: notices aren't there, other than in a file, errors are", got.map { |e| e[0, 3] }.uniq == [[3, 3, s.watcher(c)]] && got.all? { |e| e[3].include?("[rb:error]") }, got.inspect[0, 400])
      report("syslog: a virtual host with a file isn't in it", comes(file, "stderr of d.test") && tags.values.none? { |t| journal(t).any? { |e| e[3].include?("d.test") } })

      post(s, a.name, "/stdout", "#{'w' * 20_000}\nend of it\n")
      in_journal(tags["a"], "end of it")
      got = journal(tags["a"]).map(&:last)
      report("syslog: a long line: in pieces, and nothing is lost", got.sum { |t| t[/stdout: (w+)\z/, 1].to_s.size } == 20_000 && got.none? { |t| t.include?("lost") }, got.grep(/w{100}/).map(&:size).inspect)
    end
    found = tags.values.flat_map { |t| leaks(journal(t).map(&:last).join("\n")) }
    report("syslog: no token or secret in the journal", found.empty?, found.join(", "))

    e = app("e.test")
    tag = "modrb-e-#{id}"
    apps("ErrorLog syslog:local5:#{tag}\nLogLevel rb:notice\n#{e.vhost}", e) do |s|
      post(s, e.name, "/stdout", "for the main log\n")
      report("syslog: in the main config: for a virtual host without a log of its own", in_journal(tag, "stdout: for the main log") && journal(tag).select { |x| x[3].include?("for the main log") }.map { |x| x[0, 3] } == [[21, 5, e.host]], journal(tag).last.inspect)
    end
  end
end

# Its settings don't change with the main log, whose program is a new one.
if WINDOWS
  test "kept" do
    a = app
    log, own = file_log("a")
    _, main_log = piped_log("main")
    apps("#{main_log}\n#{a.vhost(own)}", a) do |s|
      old = a.host
      child = processes.find { |p| p.ppid == s.pid && p.name == "httpd" }.pid
      Process.kill(:KILL, child)
      up = within(30) { processes.any? { |p| p.ppid == s.pid && p.name == "httpd" && p.pid != child } } && s.ready?(a, 40)
      post(s, a.name, "/stdout", "still here\n")
      report("kept: httpd's child ends, with a piped main log: an app with a log file of its own is kept, and logs", up && a.starts == [old] && comes(log, "still here"), a.starts.inspect)
    end
  end
end

finish
