# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The supervisor's tests on Windows (per-vhost apps, finding 6; Linux: rows.rb):
# a real httpd under mpm_winnt, whose parent starts a modrb_watch for each
# vhost's app, which runs the real modrb_host. Arguments: harness.rb's; the
# programs are taken from MODULE's directory. The app is test/watch/app.rb,
# steered through a directory of its own. The handler modrb-test-app of the test
# build says what httpd's child has of its vhost's app, with the token, and
# modrb_host_test asks the app over its socket. Requests through httpd:
# test/handoff.
#
# What only a service shows (its account, its stop) is in service.ps1.

require_relative "site"

# "Ignore Ctrl+C" is inherited, and whoever started this may have set it.
Win32.SetConsoleCtrlHandler(nil, 0)

def children(site) = processes.select { |p| p.ppid == site.pid && p.name == "httpd" }.map(&:pid)

# httpd's own way to stop. Gives the seconds it took; nil: still there.
def halt(site, limit = 70)
  t = now
  Win32.httpd_event(site.pid, "shutdown")
  ended = within(limit) { Process.wait(site.pid, Process::WNOHANG) }
  site.r.pid = nil if ended
  ended && now - t
end

# A request to the main app that ends httpd's child: "crash" (abort() in C) or
# "abort" (the app ends the Ruby VM). Gives whether another child answers. Asked
# over a plain socket: Net::HTTP asks again when the connection breaks, and would
# end the next child too. mod_rb gives the main app up at the sixth.
def ends_child(site, how)
  old = children(site)
  TCPSocket.open("127.0.0.1", site.r.port) do |io|
    io.write("GET /#{how} HTTP/1.1\r\nHost: main.test\r\nConnection: close\r\n\r\n")
    io.read rescue nil
  end
  within(30) { !(children(site) - old).empty? } && site.main?
end

# Does the restart end, with a new process for the app? Gives what the new child
# has of it.
def fresh(site, app, old, limit = 30)
  within(limit) { (v = site.view(app)).path && v.path != old&.path } && site.ready?(app)
end

def mappings = Win32.object_names.grep(/mod_rb/)
def all_of(site) = of(site) + children(site) + [site.pid]
def gone?(pids, limit = 5) = !pids.empty? && within(limit) { pids.none? { |p| alive?(p) } }

# --- the start ----------------------------------------------------------------

test "start" do
  a = App.new("a.test")
  b = App.new("b.test")
  va, vb, plain_a = fake("a"), fake("b"), "plain \u00fc a"
  lines = a.vhost("Define SRC_A #{va}", "RubyPassEnv KEY SRC_A", "RubyEnv PLAIN \"#{plain_a}\"") +
          b.vhost("Define SRC_B #{vb}", "RubyPassEnv KEY SRC_B")
  ok, out, = check(config(lines), mod: programs("real"))
  sleep 0.5
  report("start: httpd -t starts nothing and makes nothing", ok && a.starts.empty? && b.starts.empty? && !Dir.exist?(RUN), out.lines.last.to_s.strip[0, 200])

  site(lines) do |s|
    up = s.main? && s.ready?(a) && s.ready?(b)
    report("start: two vhosts with the same app, a process each, both answer", up && a.host != b.host && a.host.positive?, s.log.lines.grep(/rb:(error|crit)/).first(3).join.strip[0, 400]) or next
    w = watchers(s.pid)
    report("start: one watcher for each, started by httpd's parent", w.keys.sort == %w[a.test b.test] && w.values.all?(&:one?), w.inspect)
    report("start: httpd's child starts none", processes.none? { |p| children(s).include?(p.ppid) && p.name.start_with?("modrb") })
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
    who = `icacls "#{va_.path.tr("/", "\\")}"`.lines.first(3).join.scan(/([^\s:][^:\n]*):(\([^\n]*\))/).map { |n, _| n[/[^\\]+\z/] }
    report("start: only this account and Administrators have access to the socket", who.sort == ["Administrators", Etc.getlogin].sort, who.inspect)
    wait = processes.select { |p| w.values.flatten.include?(p.ppid) || w.values.flatten.include?(p.pid) }.map(&:name).tally
    report("start: a watcher has no console of its own", wait["modrb_watch"] == 2 && wait["modrb_host"] == 2 && !wait.key?("conhost"), wait.inspect)
  end
  report("start: after httpd's end no socket and no shared memory is left", within(3) { sockets.empty? && mappings.empty? }, (sockets + mappings).join(" "))
  site("") do |s|
    s.main?
    names = processes.select { |p| p.ppid == s.pid }.map(&:name).uniq - ["conhost"]
    report("start: without a vhost app nothing runs and nothing is made", names == ["httpd"] && sockets.empty? && mappings.empty? && !s.log.include?("vhost app"), names.inspect)
  end
end

# --- what httpd's child has ---------------------------------------------------

test "child" do
  a = App.new("a.test")
  b = App.new("b.test")
  site(a.vhost + b.vhost) do |s|
    v = s.ready?(a)
    s.ready?(b)
    report("child: it can read the state but not write it", v && v["map"] == "read-only" && v["protect"] == "refused", v&.text.to_s.lines.grep(/^(map|protect)/).join.tr("\n", " "))
    names = mappings
    # SECTION_MAP_WRITE, WRITE_DAC, SECTION_MAP_READ
    got = names.map { |n| [0x2, 0x40000, 0x4].map { |access| Win32.open_mapping(n, access) } }
    report("child: nobody can open the shared memory to write, or change who can", names.size == 3 && got.uniq == [[5, 5, 0]], "#{names.size} #{got.uniq.inspect}")

    # Of the parent's, the watchers', the apps' and the child's handles
    lists = { "parent" => s.pid, "child" => children(s).first, "watcher a" => s.watcher(a), "watcher b" => s.watcher(b), "app a" => a.host, "app b" => b.host }
    held = lists.transform_values do |pid|
      Win32.opened(pid) do |process|
        Win32.handles(process).filter_map do |h, access|
          mine = Win32.duplicate(process, h, Win32::SELF) or next
          kind = Win32.type(mine)
          %w[File Section Process Thread Job].include?(kind) ? [kind, mine, access] : (Win32.CloseHandle(mine); nil)
        end
      end
    end
    same = ->(h, o) { Win32.CompareObjectHandles(h, o) != 0 }
    # What both have, each object once
    shared = lambda do |x, y|
      held[x].select { |k, h, _| held[y].any? { |l, o, _| k == l && same.call(h, o) } }
             .each_with_object([]) { |e, l| l << e unless l.any? { |o| same.call(e[1], o[1]) } }
    end
    kinds = ->(x, y) { shared.call(x, y).map(&:first).sort }
    others = %w[a b].flat_map { |x| [["child", "watcher #{x}"], ["child", "app #{x}"]] }
    bad = others.to_h { |x, y| [[x, y], kinds.call(x, y)] }.reject { |_, l| l.empty? }
    report("child: httpd's child shares nothing with a watcher or an app", bad.empty? && held.values.all? { |l| l.size > 2 }, bad.inspect[0, 400])
    kid = shared.call("watcher a", "watcher b").find { |k,| k == "Process" }
    report("child: the two watchers share the log and httpd's child, which they wait for",
           kinds.call("watcher a", "watcher b") == %w[File Process] && Win32.opened(lists["child"]) { |o| same.call(kid[1], o) }, kinds.call("watcher a", "watcher b").inspect)
    bad = [["watcher a", "app b"], ["watcher b", "app a"], ["app a", "app b"]].to_h { |x, y| [[x, y], kinds.call(x, y)] }.reject { |_, l| l.empty? }
    report("child: an app shares nothing with the other app and its watcher", bad.empty?, bad.inspect[0, 400])
    # The files: the listener, the socket's file, the log
    both = kinds.call("parent", "watcher a")
    report("child: httpd's parent shares with a watcher that child, its listener, its socket's file and the log", both == %w[File File File Process], both.inspect)
    process = held["child"].select { |k,| k == "Process" }
    # SYNCHRONIZE: it can wait for its end, nothing else
    got = [s.watcher(a), s.watcher(b)].map { |p| Win32.opened(p) { |o| process.select { |_, h, _| same.call(h, o) }.map(&:last) } }
    report("child: httpd's child has one handle to each watcher, only to wait for it", got == [[0x100000], [0x100000]], got.inspect)
    # FILE_APPEND_DATA without FILE_WRITE_DATA; an app writes to its watcher's pipes
    log = shared.call("watcher a", "watcher b").find { |k,| k == "File" }
    rights = ["watcher a", "watcher b", "app a", "app b"].map { |x| held[x].select { |k, h, _| k == "File" && log && same.call(h, log[1]) }.map(&:last) }
    report("child: a watcher can only append to the log, and an app has no handle to it", rights[0, 2].none?(&:empty?) && rights[0, 2].flatten.all? { |m| m & 6 == 4 } && rights[2, 2].all?(&:empty?), rights.inspect)
    held.each_value { |l| l.each { |_, h, _| Win32.CloseHandle(h) } }
  end

  # The config is another one when httpd's child reads it: only a child has
  # AP_PARENT_PID, and httpd leaves what it doesn't know.
  site(a.vhost + b.vhost.sub("ServerName b.test", "ServerName b${AP_PARENT_PID}.test\nServerAlias b.test")) do |s|
    v = s.ready?(a)
    said = s.log.lines.grep(/rb:error.*finds no process of it: the config was changed/)
    report("child: a vhost that the parent read otherwise has no app, and says so; the other has its own", v && s.view(b).text == "none\n" && said.size == 1, "#{said.size} #{s.view(b).text[0, 100]}")
  end
end

# --- deaths -------------------------------------------------------------------

test "deaths" do
  a = App.new("a.test")
  b = App.new("b.test")
  site(a.vhost + b.vhost) do |s|
    s.main? && s.ready?(a) && s.ready?(b) or next report("deaths", false, "not ready")
    kids = children(s)
    # The second failure waits 15 s
    { "the app killed" => ["kill KILL", 10], "exit!(15)" => ["exit 15", 20] }.each do |what, (command, limit)|
      first = a.host
      ok, text = s.answering(b) do
        a.cmd(command)
        report("deaths: #{what}: a new app#{" at once" if limit == 10}", within(limit) { a.host != first } && s.ready?(a))
      end
      report("deaths: #{what}: httpd and its child live, the others answer throughout", ok && s.up? && children(s) == kids && b.starts.size == 1, text)
    end
  end
  a = App.new("a.test", plan: ["raise"])
  site(a.vhost + b.vhost) do |s|
    ok, text = s.answering(b) do
      report("deaths: a failed load: tried again", s.ready?(a) && a.starts.size == 2, a.starts.size.to_s)
      a.cmd("exit 7")
      report("deaths: exit!(7): starts again after 15 s", within(20) { a.starts.size == 3 } && s.ready?(a))
    end if s.main? && s.ready?(b)
    report("deaths: a failed load and exit!(7): httpd lives, the others answer throughout", ok && s.up?, text)
  end
  a = App.new("a.test", plan: ["children"])
  b = App.new("b.test")
  site(a.vhost + b.vhost) do |s|
    s.main? && s.ready?(a) && s.ready?(b)
    kids = children(s)
    first = a.host
    all = nil
    ok, text = s.answering(b) do
      a.cmd("exit 3")
      report("deaths: exit!(3): back at once", within(10) { a.host != first } && s.ready?(a))
      all = [s.watcher(a), a.host, *a.read("children").map(&:to_i)]
      Process.kill(:KILL, all[0])
      report("deaths: the watcher killed: its app and all it started end with it", all.size == 5 && gone?(all, 2))
      sleep 2
      report("deaths: the watcher killed: nothing starts another one", s.watcher(a).nil? && a.starts.size == 2)
    end
    report("deaths: exit!(3) and the watcher killed: httpd and its child live, the others answer throughout", ok && s.up? && children(s) == kids, text)
    old = s.view(a)
    keeps = s.watcher(b)
    report("deaths: the watcher killed: a crash of the main app brings a new one, the other app stays", ends_child(s, "crash") && fresh(s, a, old) && s.watcher(b) == keeps && b.starts.size == 1 && sockets.size == 2, sockets.size.to_s)
  end
end

test "sixth" do
  a = App.new("a.test", plan: ["raise"] * 20)
  b = App.new("b.test")
  site(a.vhost("RubyEnv MODRB_WATCH_TEST_DELAYS 40") + b.vhost, mod: programs("fast", watch: "modrb_watch_test")) do |s|
    s.main? && s.ready?(b)
    ok, text = s.answering(b) do
      report("sixth: an app that fails six times is failed, seen by httpd's child", s.failed?(a) && a.starts.size == 6, "#{a.starts.size} starts")
    end
    report("sixth: the others answer throughout", ok && s.up?, text)
    report("sixth: one line for it, crit", s.lines(a, /rb:crit/).size == 1, s.lines(a, /rb:crit/).size.to_s)
    report("sixth: a crash of the main app doesn't start it again", ends_child(s, "crash") && s.state(a) == FAILED && a.starts.size == 6, "#{a.starts.size} starts")
    old = s.view(a)
    s.r.restart
    report("sixth: an administrator's restart does", within(30) { s.view(a).path != old.path } && within(20) { a.starts.size > 6 }, "#{a.starts.size} starts")
  end
end

# --- whose restart is it? -----------------------------------------------------

test "kept" do
  %w[crash abort].each do |how|
    a, b, c, d = %w[a b c d].map { |n| App.new("#{n}.test") }
    old_c, new_c = fake("old c"), fake("new c")
    conf = ->(env, secret, more = "") { a.vhost("Define SRC_A x", "RubyPassEnv KEY SRC_A") + b.vhost("RubyEnv PLAIN #{env}") + c.vhost("Define SRC_C #{secret}", "RubyPassEnv KEY SRC_C") + more }
    site(conf.("one", old_c)) do |s|
      apps = [a, b, c]
      views = apps.to_h { |x| [x, s.ready?(x)] }
      s.main? && views.values.all? or next report("kept: #{how}", false, "not ready")
      pids = -> { apps.map { |x| [s.watcher(x), x.host] } }
      before = pids.call
      get = Thread.new { views[a].get("/slow") }
      up = 2.times.all? { ends_child(s, how) }
      report("kept: the main app's #{how}, twice: every app keeps its processes, and the new child uses them",
             up && pids.call == before && apps.all? { |x| (v = s.view(x)).path == views[x].path && v.token == views[x].token && v.state == READY && v.get }, "#{before.inspect} #{pids.call.inspect}")
      report("kept: #{how}: a request that an app has isn't cut", get.value)
      report("kept: #{how}: nothing in the log about them but the line of each start", apps.sum { |x| s.lines(x).size } == 3, apps.flat_map { |x| s.lines(x) }.map(&:strip).join(" | ")[0, 400])

      s.r.rewrite(config(conf.("two", new_c, d.vhost)))
      up = ends_child(s, how)
      new_b, newer_c = fresh(s, b, views[b]), fresh(s, c, views[c])
      gone = gone?(before[1] + before[2], 20)
      report("kept: #{how}, and a RubyEnv and a RubyPassEnv value changed: those two are new, the old ones end", up && new_b && newer_c && gone, "#{!!new_b} #{!!newer_c} #{!!gone}")
      report("kept: #{how}: the third keeps its processes, a new vhost gets some", pids.call[0] == before[0] && s.view(a).get && s.ready?(d))
      c.starts && newer_c&.get("/report")
      report("kept: #{how}: the new value arrived", c.read("report").include?("var KEY #{sha(new_c)}"))
      s.r.rewrite(config(a.vhost("Define SRC_A x", "RubyPassEnv KEY SRC_A")))
      ends_child(s, how)
      report("kept: #{how}: vhosts taken out: their apps end, the other stays", within(20) { watchers(s.pid).keys == ["a.test"] && sockets.size == 1 } && pids.call[0] == before[0], watchers(s.pid).keys.join(" "))

      s.r.restart
      v = fresh(s, a, views[a])
      report("kept: an administrator's restart after the #{how}: new processes", v && pids.call[0] != before[0] && gone?(before[0], 20))
      all = all_of(s)
      took = halt(s)
      report("kept: #{how}: then a stop leaves nothing", took && gone?(all, 1) && within(1) { sockets.empty? }, "#{took&.round(1)} s")
    end
  end
end

# httpd then ends itself, without coming to mod_rb again.
test "broken" do
  a = App.new("a.test", plan: ["children"])
  site(a.vhost) do |s|
    s.main? && s.ready?(a)
    all = all_of(s) + a.read("children").map(&:to_i)
    File.write(s.r.conf, "NoSuchDirective\n", mode: "a")
    TCPSocket.open("127.0.0.1", s.r.port) { |io| io.write("GET /crash HTTP/1.1\r\nHost: main.test\r\n\r\n"); io.read rescue nil }
    ended = within(30) { Process.wait(s.pid, Process::WNOHANG) }
    s.r.pid = nil if ended
    report("broken: a crash of the main app while the config has an error: httpd ends", ended)
    nothing_left("broken: a crash while the config has an error", all, limit: 5)
  end
end

# httpd ends its piped logger at each read of the config and starts another one.
test "piped-log" do
  a = App.new("a.test")
  to = File.join(DIR, "piped.log")
  rotate = File.join(File.dirname(HTTPD), "rotatelogs.exe")
  next puts("SKIP piped-log : no rotatelogs.exe") unless File.exist?(rotate)

  site("ErrorLog \"|\\\"#{rotate}\\\" \\\"#{to}\\\" 86400\"\n#{a.vhost}") do |s|
    old = s.ready?(a)
    up = old && ends_child(s, "crash")
    v = fresh(s, a, old)
    text = File.binread(Dir.glob("#{to}*").first.to_s)
    report("piped-log: a crash of the main app: a new process, whose lines arrive in the log", up && v && text.scan(/vhost app a\.test\S*: started modrb_host, pid (\d+)/).flatten.map(&:to_i) == a.starts, text.scan(/vhost app a\.test\S*: .*/).join(" | ")[0, 300])
  end
end

# --- generations --------------------------------------------------------------

test "graceful" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a) or next report("graceful", false, "not ready")
    gone = of(s)
    # httpd's old child is busy, and the old app has a request
    held = Thread.new { s.view(a, wait: 12) }
    asked = Thread.new { sleep 1; old.get("/slow") }
    sleep 1.3
    s.r.restart
    v = fresh(s, a, old)
    report("graceful: a new process, socket and token beside the old ones", v && v.path != old.path && v.token != old.token && sockets.size == 2 && alive?(gone[1]), sockets.size.to_s)
    report("graceful: the old app finishes its request", asked.value)
    report("graceful: and still answers, as long as httpd's old child runs", old.get)

    s.r.restart
    third = fresh(s, a, v)
    report("graceful: a second restart before the first generation is gone", third && third.path != old.path && alive?(gone[1]) && old.get, sockets.size.to_s)
    report("graceful: httpd's old child saw its own app ready all the while", held.value.state == READY && held.value.path == old.path)
    left = within(25) { sockets == [File.basename(third.path)] } if third
    report("graceful: the old generations' processes and sockets go", left && gone?(gone, 1) && watchers(s.pid)["a.test"].size == 1 && within(3) { mappings.size == 2 }, "#{sockets.join(" ")} #{mappings.join(" ")}")
    report("graceful: the third still answers", third&.get && s.lines(a, /rb:(error|crit)/).empty?, s.lines(a, /rb:(error|crit)/).first.to_s)
  end
end

test "quick" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a)
    2.times { s.r.restart; sleep 0.05 }
    v = fresh(s, a, old)
    settled = within(25) { sockets.size == 1 && children(s).size == 1 }
    report("quick: two restarts at once: one generation is left, and answers", v && settled && s.ready?(a) && of(s).size == 2, "#{sockets.size} sockets, #{of(s).size} processes")

    # As soon as httpd's parent has created a child, which then reads its config
    # and asks for its generation's apps.
    rounds = 8
    rounds.times do |i|
      n = s.log.scan("Created child process").size
      s.r.restart
      within(20) { s.log.scan("Created child process").size > n }
      sleep(i * 0.04)
    end
    s.r.restart
    settled = within(60) { sockets.size == 1 && children(s).size == 1 && of(s).size == 2 }
    v = s.ready?(a)
    report("quick: #{rounds} restarts while a child is starting: one generation is left, and answers", settled && v && v.path.end_with?(sockets.first), "#{sockets.size} sockets, #{children(s).size} children, #{of(s).size} processes")
    report("quick: every child found its own generation's app", !s.log.include?("finds no process") && s.lines(a, /rb:(error|crit)/).empty? && s.up?)
  end
end

test "removed" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    s.ready?(a)
    all = of(s)
    conf = File.read(s.r.conf)
    File.write(s.r.conf, conf.lines.reject { |l| l =~ /mod_rb_test|^\s*Ruby/ }.join.sub("SetHandler modrb-test-app\n", ""))
    s.r.restart
    report("removed: mod_rb out of the config at a restart: its processes and their sockets go", all.size == 2 && gone?(all, 20) && within(1) { sockets.empty? }, sockets.join(" "))
    report("removed: httpd goes on", s.up? && s.r.get("main.test", "/"))
    File.write(s.r.conf, conf)
    s.r.restart
    report("removed: back in the config: the app runs", s.ready?(a) && sockets.size == 1)
  end
end

test "count" do
  # httpd's own handles, with and without a vhost app
  a = App.new("a.test")
  counts = ["", a.vhost].map do |lines|
    site(lines, main: "") do |s|
      restart = lambda do
        n = s.log.scan("Created child process").size
        s.r.restart
        within(30) { s.log.scan("Created child process").size > n }
        within(20) { s.view(a).state != 0 } unless lines.empty?
      end
      settle = lambda do
        alone = -> { within(60) { children(s).size == 1 && (lines.empty? || of(s).size == 2) } }
        alone.call
        # What has ended is forgotten at the next read
        restart.call
        alone.call
        sleep 1
        Win32.handle_count(s.pid)
      end
      within(20) { s.log.include?("Created child process") }
      3.times { restart.call }
      first = settle.call
      50.times { restart.call }
      break [first, settle.call] if lines.empty?
      report("count: 50 restarts: the app was started each time", a.starts.size >= 40, a.starts.size.to_s)
      [first, settle.call]
    end
  end
  # Windows' own thread pool may start two threads meanwhile, with an event each
  report("count: httpd's parent has no more handles after 50 restarts", counts[1][1] <= counts[1][0] + 4, "without a vhost app #{counts[0].join(" -> ")}, with one #{counts[1].join(" -> ")}")
end

# --- the end ------------------------------------------------------------------

test "ends" do
  a = App.new("a.test")
  b = App.new("b.test", plan: ["children"])
  site(a.vhost + b.vhost) do |s|
    s.ready?(a)
    s.ready?(b)
    all = all_of(s) + b.read("children").map(&:to_i)
    took = halt(s)
    report("ends: stop: httpd waits for the apps to end", took && took < 9, "#{took&.round(1)} s")
    nothing_left("ends: stop", all, limit: 0.5)
    report("ends: stop: in order", [a, b].all? { |x| s.lines(x, /ended with exit code 0 after it was asked to stop/).size == 1 }, s.lines(a).last.to_s.strip[0, 250])
  end

  hang = App.new("a.test", plan: ["hang;children"])
  site(hang.vhost) do |s|
    s.ready?(hang)
    all = all_of(s) + hang.read("children").map(&:to_i)
    took = halt(s)
    report("ends: stop: an app that won't stop is killed after 10 s", took && took.between?(9.5, 15), "#{took&.round(1)} s")
    nothing_left("ends: stop, with an app that won't", all, limit: 0.5)
  end

  # A stop while an older generation still has a request
  site(a.vhost) do |s|
    old = s.ready?(a)
    held = Thread.new { s.view(a, wait: 6) rescue nil }
    sleep 0.5
    s.r.restart
    fresh(s, a, old)
    all = all_of(s)
    took = halt(s)
    report("ends: stop, with an older generation: it is waited for too", took && took < 21 && all.size >= 6, "#{took&.round(1)} s, #{all.size} processes")
    nothing_left("ends: stop, with an older generation", all, limit: 3)
    held.join
  end
end

test "one-process" do
  a = App.new("a.test")
  site(a.vhost, args: ["-X"]) do |s|
    up = s.main? && (v = s.ready?(a)) && v.get
    kids = processes.select { |p| p.ppid == s.pid }.map(&:name) - ["conhost"]
    report("one-process: httpd -X: the main app answers, and the vhost app runs", up && kids == ["modrb_watch"] && v["map"] == "read-only", kids.inspect)
    all = of(s) + [s.pid]
    took = halt(s)
    report("one-process: httpd -X: it ends", took && took < 15, "#{took&.round(1)} s")
    nothing_left("one-process: httpd -X", all)
  end
end

test "parent" do
  a = App.new("a.test")
  site(a.vhost) do |s|
    old = s.ready?(a)
    all = all_of(s)
    held = Thread.new { s.view(a, wait: 6) rescue nil }
    sleep 0.5
    Process.kill(:KILL, s.pid)
    Process.wait(s.pid)
    s.r.pid = nil
    sleep 2
    report("parent: killed: the app answers while httpd's child has a request", alive?(all[2]) && old.get)
    # Another httpd of this runtime directory, while that one is still there
    b = App.new("b.test")
    site(b.vhost) do |other|
      other.ready?(b)
      report("parent: killed: another start doesn't touch its socket", !alive?(all[2]) || File.exist?(old.path) && old.get)
    end
    held.join
    nothing_left("parent: killed, once httpd's child has gone", all, limit: 15)
  end

  # What a power failure leaves: a socket file that nobody holds
  names = Array.new(2) { "app-#{SecureRandom.hex(10)}" }
  UNIXServer.new(File.join(RUN, names[0])).close
  File.write(File.join(RUN, names[1]), "not a socket")
  site(a.vhost) do |s|
    v = s.ready?(a)
    report("parent: a start clears a dead socket, and nothing else", v && !sockets.include?(names[0]) && sockets.include?(names[1]) && sockets.size == 2, sockets.join(" "))
    b = App.new("b.test")
    site("PidFile \"#{DIR}/other.pid\"\n#{b.vhost}") do |other|
      w = other.ready?(b)
      report("parent: a start doesn't touch another httpd's live socket", w && v&.get && sockets.size == 3, sockets.join(" "))
      halt(other)
    end
    report("parent: nor does its end", v&.get && sockets.size == 2)
  end
  File.delete(File.join(RUN, names[1]))
end

# --- a watcher that hangs -----------------------------------------------------

def stand_ins = processes.count { |p| p.name == "modrb_watch" && command(p.pid).any? { |x| x.include?(APP_RB) } }

test "limit" do
  a = App.new("a.test")
  b = App.new("b.test")
  big = Array.new(6) { |i| "Define BIG#{i} #{fake("big#{i}")}#{"x" * 30_000}\nRubyPassEnv BIG#{i}" }
  hangs = programs("hangs", watch: "modrb_watch_stand_in")
  t = now
  site(a.vhost(*big) + b.vhost(*big), mod: hangs) do |s|
    up = s.main?
    took = now - t
    report("limit: two watchers that read nothing: httpd is up after 5 s in all", up && took.between?(4.9, 9), "#{took.round(1)} s")
    said = [a, b].map { |x| s.lines(x, /rb:crit.*within 5 s and was ended.*503/).size }
    report("limit: they are ended, one line each, crit", said == [1, 1] && !s.log.include?("runs in a process of its own") && stand_ins.zero?, "#{said.inspect} #{stand_ins} #{s.lines(a).first.to_s.strip[0, 250]}")
    report("limit: their apps are failed", [a, b].all? { |x| s.state(x) == FAILED })
  end

  # One that stops reading after its first message. A message fits in its pipe:
  # httpd goes on, and at its end waits 21 s for it.
  reads = "RubyEnv MODRB_T_STAND_IN start"
  site(a.vhost(reads), mod: hangs) do |s|
    up = s.main? && s.state(a) == STARTING && stand_ins == 1
    t = now
    n = children(s)
    s.r.restart
    again = within(20) { !(children(s) - n).empty? } && s.main?
    report("limit: a watcher that reads no more: httpd restarts as ever", up && again && now - t < 10, "#{(now - t).round(1)} s")
    took = halt(s)
    report("limit: a watcher that never ends is killed after 21 s at a stop", took && took.between?(20.5, 26) && s.lines(a, /did not stop in time and is killed/).size == 2 && stand_ins.zero?, "#{took&.round(1)} s, #{stand_ins}")
  end
  # And one doesn't fit
  site(a.vhost(reads) + b.vhost(reads), mod: hangs, env: { "MODRB_SUP_TEST_PIPE" => "10" }) do |s|
    up = s.main?
    within(5) { s.lines(b, /rb:crit/).any? }
    said = [a, b].map { |x| s.lines(x, /rb:crit.*takes no more messages and was ended/).size }
    report("limit: a full pipe holds httpd up at no message: ended, one line each, failed", up && said == [1, 1] && stand_ins.zero? && s.state(a) == FAILED && s.log.include?("Created child process"), "#{said.inspect} #{stand_ins}")
  end
end

test "exec" do
  a = App.new("a.test")
  b = App.new("b.test")
  site(a.vhost, mod: programs("no-program", watch: "not a program\n")) do |s|
    up = s.main?
    report("exec: a modrb_watch.exe that can't be run: said so, failed", up && s.lines(a, /rb:crit.*can't run .*modrb_watch\.exe: .*503/).size == 1 && s.state(a) == FAILED, s.lines(a).first.to_s.strip[0, 300])
  end
  # The longest RubyEnv value there may be, through both starts
  value = "y" * 32_766
  site(a.vhost("RubyEnv WHOLE #{value}")) do |s|
    v = s.ready?(a)
    v&.get("/report")
    report("exec: a RubyEnv value of 32,766 characters arrives", v && a.read("report").include?("var WHOLE #{sha(value)}"))
  end
  # The startup input takes 1 MiB
  lots = Array.new(36) { |i| "Define LOT#{i} #{"z" * 30_000}\nRubyPassEnv LOT#{i}" }
  site(a.vhost(*lots) + b.vhost) do |s|
    ok = s.main? && s.ready?(b)
    report("exec: RubyPassEnv values over 1 MiB in all: failed at once, the others run", ok && s.state(a) == FAILED && s.lines(a, /rb:crit.*RubyPassEnv/).size == 1, s.lines(a).map(&:strip).join(" | ")[0, 300])
  end
end

test "path" do
  # Not in DIR, which may be too long already
  top = Dir.mktmpdir("p")
  rest = 107 - top.bytesize - "/\u00fc/mod_rb/app-12345678901234567890".bytesize
  next report("path", false, "#{top} is too long itself") if rest.negative?

  long = File.join(top, "\u00fc" + "d" * rest)
  Dir.mkdir(long)
  a = App.new("a.test")
  site("DefaultRuntimeDir \"#{long}\"\n#{a.vhost}") do |s|
    v = s.ready?(a)
    report("path: a socket path of 107 bytes, not all ASCII", v && v.path.bytesize == 107, v&.path.to_s.bytesize.to_s)
  end
  Dir.mkdir("#{long}d")
  site("DefaultRuntimeDir \"#{long}d\"\n#{a.vhost}") do |s|
    ended = within(20) { Process.wait2(s.pid, Process::WNOHANG) }
    report("path: one of 108 is a startup error", ended && !ended[1].success? && s.log =~ /rb:\w+\].*107 bytes/, s.log.lines.last(2).join(" ").strip[0, 300])
    s.r.pid = nil if ended
  end
ensure
  FileUtils.rm_rf(top) if top
end

# --- secrets ------------------------------------------------------------------

test "secrets" do
  a = App.new("a.test")
  v = fake("secret")
  site(a.vhost("Define SRC #{v}", "RubyPassEnv SECRET_NAME SRC", "RubyEnv PLAIN visible"), env: { "MODRB_T_PLANTED" => "x" }) do |s|
    view = s.ready?(a) or next report("secrets", false, "not ready")
    raw = [view.token].pack("H*")
    has = ->(bytes) { [v, view.token, raw].any? { |x| bytes.b.include?(x.b) } }
    # A crash first, so that what is kept over it is looked at too
    ends_child(s, "crash")
    pids = all_of(s)
    lines = pids.to_h { |p| [p, command(p).join("\0")] }
    report("secrets: none on a command line", lines.values.none?(&:empty?) && lines.values.none?(&has) && lines.values.none? { |l| l.include?("SECRET_NAME") })
    # The app itself has them in its own (E10 on the spec page)
    blocks = (pids - [a.host]).to_h { |p| [p, Win32.environment(p)] }
    report("secrets: none in the environment block of the watcher or of httpd", blocks.size == 3 && blocks.values.all? { |b| b.size > 5 } && blocks.values.none? { |b| has.call(b.join("\0")) })
    names = blocks[s.watcher(a)].map { |e| e[/\A=?[^=]+/] }
    known = %w[SystemRoot windir SystemDrive ComSpec PATHEXT PATH TEMP TMP USERPROFILE NUMBER_OF_PROCESSORS PROCESSOR_ARCHITECTURE MODRB_T_DIR PLAIN].map(&:upcase)
    report("secrets: the watcher is given the base list and the app's RubyEnv, nothing else", names.map(&:upcase).include?("PLAIN") && (names.map(&:upcase) - known).empty?, names.join(" "))
    pipes, = Open3.capture2("powershell", "-NoProfile", "-Command", "[IO.Directory]::GetFiles('\\\\.\\pipe\\')")
    report("secrets: none in the name of shared memory or a pipe", mappings.size == 2 && pipes.scan(/mod_rb-\h{32}/).size == 1 && (Win32.object_names + pipes.lines).none?(&has), mappings.join(" "))
    files = Dir.glob("#{DIR}/**/*", File::FNM_DOTMATCH).select { |f| File.file?(f) && f !~ /\.conf\z/ && f !~ %r{/app-\h+\z} && File.size(f) < 4 * MIB }
    bad = files.select { |f| has.call(File.binread(f)) } + sockets.select(&has)
    report("secrets: none in a file or a file's name, the log included", files.include?(s.r.files.last) && bad.empty?, bad.join(", "))
  end
end

finish
