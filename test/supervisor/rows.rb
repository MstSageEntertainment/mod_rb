# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The supervisor's tests (per-vhost apps, finding 6; Linux): a real httpd whose
# parent starts a modrb_watch for each vhost's app, which runs the real
# modrb_host. Arguments: harness.rb's; the programs are taken from MODULE's
# directory, linux-supervisor.sh builds them. The app is test/watch/app.rb,
# steered through a directory of its own. The handler modrb-test-app of the test
# build says what an httpd child has of its vhost's app, with the token, and
# modrb_host_test asks the app over its socket. Requests through httpd:
# test/handoff.

require_relative "site"

# --- the start --------------------------------------------------------------------

test "start" do
  a = App.new("a.test")
  b = App.new("b.test")
  va, vb, plain_a = fake("a"), fake("b"), "plain a"
  lines = a.vhost("Define SRC_A #{va}", "RubyPassEnv KEY SRC_A", "RubyEnv PLAIN \"#{plain_a}\"") +
          b.vhost("Define SRC_B #{vb}", "RubyPassEnv KEY SRC_B")
  ok, out, = check(config(lines), mod: programs("real"))
  sleep 0.5
  report("start: httpd -t starts nothing and makes nothing", ok && a.starts.empty? && b.starts.empty? && !Dir.exist?(RUN), out.lines.last.to_s.strip[0, 200])

  site(lines) do |s|
    up = s.main? && s.ready?(a) && s.ready?(b)
    report("start: two vhosts with the same app, a process each, both answer", up && a.host != b.host && a.host.positive?) or next
    w = watchers(s.pid)
    report("start: one watcher for each, started by httpd's parent", w.keys.sort == %w[a.test b.test] && w.values.all?(&:one?), w.inspect)
    [a, b].each { |x| s.view(x).get("/report") }
    got = [a, b].map { |x| x.read("report").grep(/^var /).to_h { |l| l.split[1, 2] } }
    report("start: each has its own variables", got[0]["KEY"] == sha(va) && got[1]["KEY"] == sha(vb) && got[0]["PLAIN"] == sha(plain_a) && !got[1].key?("PLAIN"))
    report("start: started once", a.starts.size == 1 && b.starts.size == 1 && s.log.scan(/started modrb_host/).size == 2)
    report("start: the working directory is the app's", a.read("report").include?("cwd #{File.dirname(APP_RB)}"))
    said = s.log.scan(/rb:notice.*RubyApp in the <VirtualHost> (\S+) \(\S*:\d+\) runs in a process of its own/).flatten.tally
    report("start: one line for each at httpd's start", said == { "a.test" => 1, "b.test" => 1 }, said.inspect)
    report("start: its requests get its answer", s.r.get("a.test", "/")&.body == "hi")
    va_, vb_ = s.view(a), s.view(b)
    report("start: a token and a socket of its own", va_.token.size == 64 && va_.token != vb_.token && va_.path != vb_.path && sockets.size == 2)
    st = File.stat(va_.path)
    dir = File.stat(RUN)
    report("start: the socket is its owner's only, the directory can only be passed through",
           st.socket? && st.mode & 0o777 == 0o600 && dir.mode & 0o777 == 0o711, "#{(st.mode & 0o777).to_s(8)}, #{(dir.mode & 0o777).to_s(8)}")
  end
  FileUtils.rm_rf(RUN)
  site("") do |s|
    s.main?
    names = processes.select { |p| p.ppid == s.pid }.map(&:name).uniq
    report("start: without a vhost app nothing runs and nothing is made", names == ["httpd"] && !Dir.exist?(RUN) && !s.log.include?("vhost app"), names.inspect)
  end
end

# --- what httpd's children have --------------------------------------------------------

test "children" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    v = s.ready?(a)
    report("children: they can read the state but not write it", v && v["map"] == "r--s" && v["mprotect"] == "Permission denied" && v.text.scan(/^map /).size == 1, v&.text.to_s.lines.grep(/^m/).join.tr("\n", " "))
    report("children: they have no descriptor of the state or the listener", v && !v.text.match?(/^fd /), v&.text.to_s.lines.grep(/^fd/).join.tr("\n", " "))
    s.r.restart
    within(20) { s.view(a).path != v.path }
    v = s.ready?(a)
    report("children: nor of an older generation's", v && !v.text.match?(/^fd /) && v.text.scan(/^map /).size == 1, v&.text.to_s.lines.grep(/^(fd|m)/).join.tr("\n", " "))
  end
end

# --- deaths ------------------------------------------------------------------------------

test "deaths" do
  a = App.new("a.test")
  b = App.new("b.test")
  site(a.vhost + b.vhost) do |s|
    s.main? && s.ready?(a) && s.ready?(b) or next report("deaths", false, "not ready")
    parent = s.pid
    # The second failure waits 15 s
    { "the app killed" => ["kill KILL", 10], "exit!(15)" => ["exit 15", 20] }.each do |what, (command, limit)|
      first = a.host
      ok, text = s.answering(b) do
        a.cmd(command)
        report("deaths: #{what}: a new app#{" at once" if limit == 10}", within(limit) { a.host != first } && s.ready?(a))
      end
      report("deaths: #{what}: httpd lives, the others answer throughout", ok && s.up? && s.pid == parent && b.starts.size == 1, text)
    end
  end
  a = App.new("a.test", plan: ["raise"])
  site(a.vhost + b.vhost) do |s|
    ok, text = s.answering(b) do
      report("deaths: a failed load: tried again", s.ready?(a) && a.starts.size == 2, a.starts.size.to_s)
      a.cmd("exit 7")
      report("deaths: exit!(7): starts again after 15 s", s.lines(a, /ended with exit code 7/).size <= 1 && within(20) { a.starts.size == 3 } && s.ready?(a))
    end if s.main? && s.ready?(b)
    report("deaths: a failed load and exit!(7): httpd lives, the others answer throughout", ok && s.up?, text)
  end
  a = App.new("a.test")
  site(a.vhost + b.vhost) do |s|
    s.main? && s.ready?(a) && s.ready?(b)
    first = a.host
    ok, text = s.answering(b) do
      a.cmd("exit 3")
      report("deaths: exit!(3): back at once", within(10) { a.host != first } && s.ready?(a))
      old = [s.watcher(a), a.host]
      Process.kill(:KILL, old[0])
      # httpd's parent looks for ended children once a second
      report("deaths: the watcher killed: its app ends with it", within(2) { !alive?(old[1]) })
      report("deaths: the watcher killed: another one with a new app", s.ready?(a, 10) && s.watcher(a) != old[0] && a.host != old[1])
      report("deaths: the watcher killed: said so", s.lines(a, /rb:error.*watcher.*#{old[0]}.*failure 1\b/).size == 1, s.lines(a, /watcher/).last.to_s.strip[0, 250])
    end
    report("deaths: exit!(3) and the watcher killed: httpd lives, the others answer throughout", ok && s.up?, text)
    report("deaths: still one socket for each", sockets.size == 2, sockets.join(" "))
  end
end

test "sixth" do
  a = App.new("a.test", plan: ["raise"] * 20)
  b = App.new("b.test")
  fast = programs("fast", watch: "modrb_watch_test")
  site(a.vhost("RubyEnv MODRB_WATCH_TEST_DELAYS 100") + b.vhost, mod: fast) do |s|
    s.main? && s.ready?(b)
    ok, text = s.answering(b) do
      report("sixth: an app that fails six times is failed, seen by httpd's children", s.failed?(a) && a.starts.size == 6, "#{a.starts.size} starts")
    end
    report("sixth: the others answer throughout", ok && s.up?, text)
    report("sixth: one line for it, crit", s.lines(a, /rb:crit/).size == 1, s.lines(a, /rb:crit/).size.to_s)
  end

  a = App.new("a.test")
  site(a.vhost + b.vhost, env: { "MODRB_SUP_TEST_DELAYS" => "1000" }) do |s|
    s.main? && s.ready?(a) && s.ready?(b)
    ok, text = s.answering(b) do
      6.times do |i|
        old = s.watcher(a)
        old or break report("sixth: watcher #{i + 1}", false, "none")
        Process.kill(:KILL, old)
        # Past the first, httpd's own clock decides: it looks every 10 s
        within(25) { (w = s.watcher(a)) && w != old && s.ready?(a) } if i < 5
      end
      report("sixth: a watcher that dies six times: the app is failed", s.failed?(a), s.state(a).to_s)
      delays = s.lines(a, /\(failure \d/).map { |l| l[/in (\d+) s \(failure/, 1] || "0" }
      report("sixth: a watcher that dies: the same delays", delays == %w[0 15 45 120 240], delays.join(", "))
      sleep 11
      report("sixth: no other watcher then, one line, crit", watchers(s.pid)["a.test"].nil? && s.lines(a, /rb:crit/).size == 1 && a.starts.size == 6, "#{a.starts.size} starts")
    end
    report("sixth: a watcher that dies: the others answer throughout", ok && s.up?, text)
  end
end

# The delay itself, at the real speed.
test "delay" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    s.ready?(a)
    Process.kill(:KILL, s.watcher(a).to_i)
    s.ready?(a, 10) && a.starts.size == 2 or next report("delay", false, "not back")
    t = now
    Process.kill(:KILL, s.watcher(a))
    within(5) { s.state(a) == WAITING }
    seen = s.state(a)
    back = within(35) { a.starts.size == 3 }
    took = now - t
    report("delay: the second death: \"waiting\" for 15 s, up to 10 s more until httpd looks", seen == WAITING && back && took.between?(14.9, 28), "#{took.round(1)} s")
  end
end

# --- generations ------------------------------------------------------------------------------

LOST = "long lost child"

test "graceful" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a) or next report("graceful", false, "not ready")
    gone = of(s)
    # An httpd child of the old generation is busy, and the old app has a request
    held = Thread.new { s.view(a, wait: 9) }
    asked = Thread.new { sleep 1; old.get("/slow") }
    sleep 1.3
    s.r.restart
    fresh = within(20) { (v = s.view(a)).path != old.path && s.ready?(a) }
    report("graceful: a new process, socket and token beside the old ones", fresh && fresh.path != old.path && fresh.token != old.token && sockets.size == 2 && alive?(gone[1]))
    report("graceful: the old app finishes its request", asked.value)
    report("graceful: and still answers, as long as an old httpd child runs", old.get)

    s.r.restart
    third = within(20) { (v = s.view(a)).path != fresh&.path && v.path != old.path && s.ready?(a) }
    report("graceful: a second restart before the first generation is gone", third && alive?(gone[1]) && old.get, sockets.size.to_s)
    report("graceful: the old httpd child saw its own app ready all the while", held.value.state == READY && held.value.path == old.path)
    left = within(25) { sockets == [File.basename(third.path)] } if third
    report("graceful: the old generations' processes and sockets go", left && (processes.map(&:pid) & gone).empty? && watchers(s.pid)["a.test"].size == 1, sockets.join(" "))
    report("graceful: the third still answers, httpd lost no child", third&.get && !s.log.include?(LOST) && s.lines(a, /rb:(error|crit)/).empty?, s.lines(a, /rb:(error|crit)/).first.to_s)
  end
end

test "crash-graceful" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a)
    held = Thread.new { s.view(a, wait: 5) }
    sleep 0.5
    a.cmd("exit 9")
    sleep 0.3
    s.r.restart
    v = within(20) { (x = s.view(a)).path != old&.path && s.ready?(a) }
    report("crash-graceful: an app that crashes, then a graceful restart", v && old.get, s.log.lines.last.to_s[0, 200])
    held.value
    report("crash-graceful: one generation is left", within(20) { sockets.size == 1 && of(s).size == 2 }, "#{sockets.size} sockets, #{of(s).size} processes")
    report("crash-graceful: httpd lost no child", !s.log.include?(LOST))
  end

  # An old generation's watcher dies after the restart: nobody replaces it, and
  # its httpd child sees "failed".
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a)
    first = s.watcher(a)
    held = Thread.new { s.view(a, wait: 7) }
    sleep 0.5
    s.r.restart
    v = within(20) { (x = s.view(a)).path != old&.path && s.ready?(a) }
    Process.kill(:KILL, first)
    report("crash-graceful: an old generation's watcher killed: its socket goes, no other is started", within(4) { sockets.size == 1 } && watchers(s.pid)["a.test"].size == 1 && v&.get)
    report("crash-graceful: its httpd child sees that the app has failed", held.value.state == FAILED && held.value.path == old.path, held.value.state.to_s)
    report("crash-graceful: the parent took it over", !s.log.include?(LOST))
  end
end

test "removed" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    s.ready?(a)
    all = of(s)
    conf = File.read(s.r.conf)
    lines = conf.lines.reject { |l| l =~ /mod_rb_test|^\s*Ruby/ }.join.sub("SetHandler modrb-test-app\n", "")
    File.write(s.r.conf, lines)
    s.r.restart
    report("removed: mod_rb out of the config at a graceful restart: its processes end", all.size == 2 && within(20) { (processes.map(&:pid) & all).empty? })
    sleep 1.5
    n = s.log.scan(LOST).size
    report("removed: httpd goes on, with one \"#{LOST}\" for the app", s.up? && s.r.get("main.test", "/") && n == 1, n.to_s)
    File.write(s.r.conf, conf)
    s.r.restart
    v = s.ready?(a)
    report("removed: back in the config: the app runs, the old socket file is cleared", v && sockets == [File.basename(v.path)], sockets.join(" "))
  end
end

# --- the end -------------------------------------------------------------------------------------

test "ends" do
  a = App.new("a.test")
  b = App.new("b.test")
  all = nil
  site(a.vhost + b.vhost) do |s|
    old = s.ready?(a)
    s.ready?(b)
    before = of(s)
    Process.kill(:HUP, s.pid)
    v = within(30) { (x = s.view(a)).path && x.path != old&.path && s.ready?(a) }
    report("ends: SIGHUP: new processes", v && before.size == 4)
    report("ends: SIGHUP: the old ones and their sockets go", within(15) { (processes.map(&:pid) & before).empty? && sockets.size == 2 }, sockets.size.to_s)
    report("ends: SIGHUP: httpd lost no child", !s.log.include?(LOST))
    s.ready?(b)
    all = of(s)
    t = now
    stop(s.pid)
    report("ends: stop: httpd waits for the apps to end", now - t < 9, "#{(now - t).round(1)} s")
    nothing_left("ends: stop", all, limit: 0.1)
    s.r.pid = nil
  end

  # A watcher that ends as httpd is told to stop: held still, httpd learns of
  # both at once
  site(a.vhost) do |s|
    s.ready?(a)
    all = of(s)
    Process.kill(:STOP, s.pid)
    Process.kill(:KILL, s.watcher(a))
    Process.kill(:TERM, s.pid)
    Process.kill(:CONT, s.pid)
    Process.wait(s.pid)
    report("ends: stop, and a watcher that ends at that moment: no other is started", s.log.scan(/started modrb_host/).size == 1 && s.lines(a, /failure/).empty?, s.lines(a, /failure/).last.to_s.strip[0, 250])
    nothing_left("ends: stop, and a watcher that ends", all, limit: 2)
    s.r.pid = nil
  end

  hang = App.new("a.test", plan: ["hang;children"])
  site(hang.vhost) do |s|
    s.ready?(hang)
    all = of(s) + hang.read("children").map(&:to_i)
    t = now
    stop(s.pid)
    took = now - t
    report("ends: stop: an app that won't stop is killed after 10 s", took.between?(9.5, 14), "#{took.round(1)} s")
    nothing_left("ends: stop, with an app that won't", all, limit: 0.1)
    s.r.pid = nil
  end

  site(a.vhost + b.vhost) do |s|
    s.ready?(a)
    s.ready?(b)
    t = now
    Process.kill(:WINCH, s.pid)
    all = of(s)
    Process.wait(s.pid)
    report("ends: a graceful stop ends", now - t < 12, "#{(now - t).round(1)} s")
    nothing_left("ends: a graceful stop", all, limit: 0.1)
    s.r.pid = nil
  end
end

# One process that is httpd's parent and its child at once.
test "one-process" do
  a = App.new("a.test")
  site(a.vhost, args: ["-X"]) do |s|
    up = s.main? && s.ready?(a)
    kids = processes.select { |p| p.ppid == s.pid }.map(&:name)
    report("one-process: httpd -X: the main app answers, and the vhost app runs", up && kids == ["modrb_watch"], kids.inspect)
    all = of(s)
    t = now
    stop(s.pid)
    report("one-process: httpd -X: it ends", now - t < 15, "#{(now - t).round(1)} s")
    nothing_left("one-process: httpd -X", all, sockets_too: false)
    s.r.pid = nil
  end
end

test "parent" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    s.ready?(a)
    all = of(s)
    kids = processes.select { |p| p.ppid == s.pid && p.name == "httpd" }.map(&:pid)
    Process.kill(:KILL, s.pid)
    Process.wait(s.pid)
    nothing_left("parent: killed", all, sockets_too: false, limit: 8)
    report("parent: killed: its httpd children live on", kids.any? { |p| alive?(p) })
    (kids + processes.select { |p| kids.include?(p.ppid) }.map(&:pid)).each { |p| Process.kill(:KILL, p) rescue nil }
    s.r.pid = nil
  end
  stale = sockets
  report("parent: killed: its socket file stays", stale.size == 1, stale.size.to_s)

  # Two instances with one runtime directory
  site(a.vhost) do |s|
    v = s.ready?(a)
    report("parent: the next start clears it", v && sockets == [File.basename(v.path)], sockets.join(" "))
    b = App.new("b.test")
    site("PidFile \"#{DIR}/other.pid\"\n#{b.vhost}") do |other|
      w = other.ready?(b)
      report("parent: a start doesn't touch another httpd's live socket", w && v&.get && sockets.size == 2, sockets.join(" "))
    end
    report("parent: nor does its end", v&.get && sockets.size == 1)
  end
end

# --- the limit of 5 s at the start ----------------------------------------------------------------

test "limit" do
  secret = Array.new(6) { |i| fake("big#{i}") }
  big = secret.each_with_index.map { |v, i| "Define BIG#{i} #{v}#{'x' * 120_000}\nRubyPassEnv BIG#{i}" }
  early = File.join(DIR, "early")
  { "never asks" => "#!/bin/sh\nsleep 1\ndd bs=1 count=1 iflag=nonblock >> '#{early}' 2>/dev/null\necho looked >> '#{early}.done'\nexec sleep 300\n", "asks and never reads" => "#!/bin/sh\nprintf '>' >&0\nexec sleep 300\n" }.each_with_index do |(what, script), i|
    a = App.new("a.test")
    b = App.new("b.test")
    t = now
    site(a.vhost(*big) + b.vhost(*big.map { |l| l.gsub("BIG", "ALSO") }), mod: programs("stand-in#{i}", watch: script)) do |s|
      up = s.main?
      took = now - t
      report("limit: two watchers and each #{what}: httpd is up after 5 s in all", up && took.between?(4.9, 7.5), "#{took.round(1)} s")
      said = [a, b].map { |x| s.lines(x, /rb:error.*5 s.*failure 1\b/).size }
      report("limit: a watcher that #{what}: ended, a failure, one line each", said == [1, 1] && s.log.scan("runs in a process of its own").empty?, "#{said.inspect} #{s.lines(a).first.to_s.strip[0, 250]}")
      report("limit: a watcher that hasn't asked is given nothing", File.exist?("#{early}.done") && File.size?(early).nil?, File.size?(early).to_s) if i.zero?
      report("limit: a watcher that #{what}: the state is \"starting\"", s.state(a) == STARTING, s.state(a).to_s)
    end
    left = processes.select { |p| p.name == "sleep" && command(p.pid) == %w[sleep 300] && p.ppid == 1 }
    report("limit: a watcher that #{what}: none is left", left.empty? && sockets.empty?, left.size.to_s)
  end
end

test "exec" do
  a = App.new("a.test")
  b = App.new("b.test")
  # Each within the limit of one, together over the kernel's
  many = Array.new(20) { |i| "RubyEnv LONG#{i} #{'x' * 120_000}" }
  site(a.vhost(*many) + b.vhost) do |s|
    ok = s.main? && s.ready?(b)
    report("exec: an environment that is too large: failed at once", s.state(a) == FAILED && s.lines(a).size == 1 && s.lines(a, /rb:crit.*RubyEnv.*too large/).size == 1, s.lines(a).map(&:strip).join(" | ")[0, 300])
    report("exec: the others run", ok && a.starts.empty?)
  end
  site(a.vhost, mod: programs("no-format", watch: "not a program\n")) do |s|
    s.main?
    report("exec: a modrb_watch that can't be run: said so, a failure", s.lines(a, /can't run .*modrb_watch: Exec format error.*failure 1\b/).size == 1, s.lines(a).first.to_s.strip[0, 300])
  end
  # The largest RubyEnv entry there may be, through both execs
  value = "y" * (131_072 - "WHOLE=".size - 1)
  site(a.vhost("RubyEnv WHOLE #{value}")) do |s|
    v = s.ready?(a)
    v&.get("/report")
    report("exec: a RubyEnv entry of 131,072 bytes arrives", v && a.read("report").include?("var WHOLE #{sha(value)}"))
  end
  # The startup input takes 1 MiB
  lots = Array.new(10) { |i| "Define LOT#{i} #{'z' * 120_000}\nRubyPassEnv LOT#{i}" }
  site(a.vhost(*lots) + b.vhost) do |s|
    ok = s.main? && s.ready?(b)
    report("exec: RubyPassEnv values over 1 MiB in all: failed at once, the others run", ok && s.state(a) == FAILED && s.lines(a, /rb:crit.*RubyPassEnv/).size == 1, s.lines(a).map(&:strip).join(" | ")[0, 300])
  end
end

test "path" do
  long = File.join(DIR, "d" * (107 - DIR.size - 1 - "/mod_rb/app-123456-12345678-1234".size))
  Dir.mkdir(long)
  a = App.new("a.test")
  site("DefaultRuntimeDir \"#{long}\"\n#{a.vhost}") do |s|
    v = s.ready?(a)
    report("path: a socket path of 107 bytes", v && v.path.bytesize == 107, v&.path.to_s.bytesize.to_s)
  end
  Dir.mkdir("#{long}d")
  site("DefaultRuntimeDir \"#{long}d\"\n#{a.vhost}") do |s|
    ended = within(20) { Process.wait2(s.pid, Process::WNOHANG) }
    report("path: one of 108 is a startup error", ended && !ended[1].success? && s.log =~ /rb:\w+\].*107 bytes/, s.log.lines.last(2).join(" ").strip[0, 300])
    s.r.pid = nil if ended
  end
end

# --- secrets ---------------------------------------------------------------------------------------

test "secrets" do
  a = App.new("a.test")
  v = fake("secret")
  site(a.vhost("Define SRC #{v}", "RubyPassEnv SECRET_NAME SRC", "RubyEnv PLAIN visible")) do |s|
    view = s.ready?(a) or next report("secrets", false, "not ready")
    raw = [view.token].pack("H*")
    has = ->(bytes) { [v, view.token, raw].any? { |x| bytes.include?(x.b) } }
    pids = of(s) + [s.pid] + processes.select { |p| p.ppid == s.pid }.map(&:pid)
    lines = pids.map { |p| File.binread("/proc/#{p}/cmdline") }
    report("secrets: none on a command line", lines.all? { |l| !l.empty? } && lines.none?(&has) && lines.none? { |l| l.include?("SECRET_NAME") })
    seen = of(s).map { |p| File.binread("/proc/#{p}/environ") rescue $!.class }
    report("secrets: the watcher's and the app's environment blocks are closed to others", seen == [Errno::EACCES, Errno::EACCES], seen.inspect[0, 200])
    blocks = (pids - of(s)).map { |p| File.binread("/proc/#{p}/environ") }
    report("secrets: none in httpd's", blocks.none?(&has))
    files = Dir.glob("#{DIR}/**/*", File::FNM_DOTMATCH).select { |f| File.file?(f) && f != s.r.conf && File.size(f) < 4 * MIB && f !~ /\.conf\z/ }
    bad = files.select { |f| has.call(File.binread(f)) } + sockets.select { |f| has.call(f.b) }
    report("secrets: none in a file or a file's name, the log included", files.include?(s.r.files.last) && bad.empty?, bad.join(", "))
  end
  # The watcher's own environment block, as it is given: the app's RubyEnv,
  # not RubyPassEnv's
  to = File.join(DIR, "given")
  script = "#!/bin/sh\ncat /proc/$$/environ > '#{to}.env'\ntr '\\0' '\\n' < /proc/$$/cmdline > '#{to}.args'\nls -l /proc/$$/fd > '#{to}.fds'\nexec sleep 300\n"
  site(a.vhost("Define SRC #{v}", "RubyPassEnv SECRET_NAME SRC", "RubyEnv PLAIN visible"), mod: programs("look", watch: script), env: { "MODRB_T_PLANTED" => "x" }, fds: { 9 => File::NULL }) do |s|
    s.main?
    env = File.binread("#{to}.env")
    names = env.split("\0").map { |e| e[/\A[^=]+/] }
    known = %w[PATH LANG LC_ALL TZ TMPDIR HOME USER MODRB_T_DIR PLAIN]
    report("secrets: the watcher is given the base list and the app's RubyEnv, nothing else", env.include?("PLAIN=visible") && !env.include?(v) && (names - known - %w[PWD SHLVL _ OLDPWD]).empty?, names.join(" "))
    args = File.read("#{to}.args").lines(chomp: true)
    report("secrets: its arguments", args.include?("--parent") && args.include?(APP_RB) && args.none? { |x| x.include?(v) }, args.drop(2).join(" ")[0, 300])
    # 255 or 10: the shell's own copy of its script
    fds = File.read("#{to}.fds").scan(/ (\d+) -> (\S+)/).to_h.transform_keys(&:to_i)
    own = fds.select { |_, f| f.end_with?("/modrb_watch") || f =~ %r{/proc/\d+/fd} }.keys
    report("secrets: it is given the documented descriptors and no other", (fds.keys - own).sort == [0, 1, 2, 3, 4, 5] && fds[1] == "/dev/null" || (fds.keys - own - [1]).sort == [0, 2, 3, 4, 5], fds.inspect[0, 400])
  end
end

finish
