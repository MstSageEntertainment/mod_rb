# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The supervisor's tests with a root parent (per-vhost apps, finding 6; Linux):
# who the watcher and the app run as, whose the socket and its directory are,
# and a .env that only root can read. test/rails/check/linux-root.sh runs it, as
# root, for each MPM:
#
#   ruby root.rb USER HTTPD MODULE TEST_MODULE [--mpm NAME] [--dotenv SO]...
#
# USER: the account for User and Group. The other arguments: harness.rb's; the
# programs are taken from MODULE's directory.

ACCOUNT = ARGV.shift.to_s
abort "run it as root, with an account" unless Process.uid.zero? && !ACCOUNT.empty?
File.umask(0o022)
require_relative "site"

UID = Etc.getpwnam(ACCOUNT).uid
GID = Etc.getgrnam(ACCOUNT).gid
# httpd maps requests onto the document root, so the account must get there
WHO = "User #{ACCOUNT}\nGroup #{ACCOUNT}\nDocumentRoot \"#{DIR}\"\n"
File.chmod(0o755, DIR)
App.owner = UID

# [uids, gids, groups, effective capabilities] of a process
def identity(pid)
  s = File.read("/proc/#{pid}/status")
  [*%w[Uid Gid Groups].map { |k| s[/^#{k}:(.*)$/, 1].split.map(&:to_i) }, s[/^CapEff:\s*(\h+)/, 1].to_i(16)]
rescue SystemCallError
  nil
end

groups = `id -G #{ACCOUNT}`.split.map(&:to_i).sort
right = ->(pid) { u, g, all, caps = identity(pid); u == [UID] * 4 && g == [GID] * 4 && all.sort == groups && caps.zero? }

test "root" do
  a = App.new("a.test")
  value = fake("env")
  env = write("root-only.env", "FROM_ENV=#{value}\n")
  File.chmod(0o600, env)
  secret = DOTENV_NEW ? ["DotEnv \"#{env}\"", "RubyPassEnv FROM_ENV"] : []
  $dotenv = DOTENV_NEW
  # From before the start to the end: is a program of ours ever root?
  seen = Hash.new(0)
  done = false
  look = Thread.new do
    until done
      processes.each { |p| seen[identity(p.pid)&.dig(0, 1)] += 1 if p.name.start_with?("modrb_") && p.name != "modrb_host_test" }
      sleep 0.01
    end
  end
  all = nil
  site(WHO + a.vhost(*secret)) do |s|
    v = s.ready?(a) or next report("root: the app runs", false, s.log.lines.grep(/rb:(error|crit)/).last.to_s.strip[0, 300])
    child = processes.find { |p| p.ppid == s.pid && p.name == "httpd" }
    report("root: the parent is root, its children are #{ACCOUNT}", identity(s.pid)[0] == [0] * 4 && right.call(child.pid))
    report("root: the watcher and the app are #{ACCOUNT}, with its groups and no capability", of(s).size == 2 && of(s).all?(&right), of(s).map { |p| identity(p) }.inspect)
    dir, sock = File.stat(RUN), File.stat(v.path)
    report("root: the sockets' directory is root's, 0711", dir.uid.zero? && dir.mode & 0o7777 == 0o711, "#{dir.uid} #{(dir.mode & 0o7777).to_s(8)}")
    report("root: the socket is #{ACCOUNT}'s, 0600", sock.socket? && sock.uid == UID && sock.mode & 0o777 == 0o600, "#{sock.uid} #{(sock.mode & 0o777).to_s(8)}")
    if DOTENV_NEW
      v.get("/report")
      a.cmd("read #{env}")
      within(5) { File.exist?(File.join(a.dir, "read")) }
      st = File.stat(env)
      report("root: a .env that only root can read: the app has its value, and can't read the file",
             st.uid.zero? && st.mode & 0o777 == 0o600 && a.read("report").include?("var FROM_ENV #{sha(value)}") && a.read("read") == ["Errno::EACCES"], a.read("read").join)
    else
      puts "SKIP root: a .env that only root can read : no new mod_dotenv"
    end

    old = of(s)
    Process.kill(:KILL, s.watcher(a))
    s.ready?(a, 10)
    report("root: after the watcher was killed, the new ones too are #{ACCOUNT}", of(s).size == 2 && (of(s) & old).empty? && of(s).all?(&right))
    s.r.restart
    w = within(20) { (x = s.view(a)).path != v.path && s.ready?(a) }
    within(10) { sockets.size == 1 }
    report("root: after a graceful restart too, and the socket", w && of(s).size == 2 && of(s).all?(&right) && File.stat(w.path).uid == UID && sockets.size == 1)
    all = of(s)
    stop(s.pid)
    s.r.pid = nil
    nothing_left("root: stop", all, limit: 0.1)
  end
  done = true
  look.join
  report("root: none of them was ever root", seen.keys.compact == [UID], seen.inspect)
ensure
  done = true
end

test "refused" do
  a = App.new("a.test")
  site(WHO + a.vhost, env: { "MODRB_SUP_TEST_ROOT" => "1" }) do |s|
    s.main?
    report("refused: a process that would stay root is not started, the app is failed",
           s.state(a) == FAILED && of(s).empty? && a.starts.empty? && s.lines(a, /rb:crit.*as root/).size == 1, s.lines(a).last.to_s.strip[0, 250])
  end
end

finish