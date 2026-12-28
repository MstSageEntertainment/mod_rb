# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# What the config tests share (pass_env.rb, vhost_app.rb, app_process.rb, and
# test/supervisor/rows.rb): arguments, httpd -t on generated configs, a running
# httpd, and the search for printed values.
#
#   HTTPD MODULE TEST_MODULE [--modules DIR] [--mpm NAME] [--dotenv SO]...
#     [--only REGEX]
#
# HTTPD is the binary, MODULE the module as shipped, TEST_MODULE the test build
# (mod_rb_test.c), which prints each server's settings and a SHA-1 of each
# variable's value. --modules: httpd's modules (default: ../modules from
# HTTPD). --mpm: where the MPM is a module (default: event). --dotenv: a
# mod_dotenv to test with, old or new, or one of each (default: the one in that
# directory, if any); tests without one say SKIP.
#
# Every value is a random fake, and every line httpd prints or logs is searched
# for all of them: a value anywhere is a FAIL. finish exits 1 on any FAIL.

require "digest/sha1"
require "net/http"
require "open3"
require "optparse"
require "securerandom"
require "socket"
require "tmpdir"

$stdout.sync = true
WINDOWS = RUBY_PLATFORM.match?(/mingw|mswin/)

opts = {}
OptionParser.new do |o|
  o.on("--modules DIR") { |v| opts[:modules] = v }
  o.on("--mpm NAME") { |v| opts[:mpm] = v }
  o.on("--dotenv SO") { |v| (opts[:dotenv] ||= []) << File.expand_path(v) }
  o.on("--only REGEX") { |v| opts[:only] = Regexp.new(v) }
end.parse!
HTTPD, MODULE, TEST_MODULE = ARGV.map { |f| File.expand_path(f) }
abort "usage: #{File.basename($PROGRAM_NAME)} HTTPD MODULE TEST_MODULE" unless TEST_MODULE
MODULES = opts[:modules] || File.expand_path("../../modules", HTTPD)
MPM = opts[:mpm] || "event"
ONLY = opts[:only]
DIR = Dir.mktmpdir("modrb-config")
APP = File.join(DIR, "app.rb")
File.write(APP, %(->(e) { [200, { "content-type" => "text/plain" }, ["server app"]] }\n))
$dotenv = nil # the mod_dotenv head() loads

$fails = 0
$values = {} # fake value => what it is called in this file

def report(name, ok, detail = "")
  $fails += 1 unless ok
  detail = detail.gsub("#{DIR}/", "")
  $values.each { |v, n| detail.gsub!(v, "<#{n}>") }
  puts "#{ok ? 'PASS' : 'FAIL'} #{name}#{" : #{detail}" unless detail.empty?}"
  ok
end

# A new fake value; extra adds characters a config line would mangle.
def fake(name, extra = "")
  value = "fake#{SecureRandom.hex(12)}#{extra}"
  $values[value] = name
  value
end

def hash_of(value)
  "{SHA}#{Digest::SHA1.base64digest(value)}"
end

def write(name, text)
  path = File.join(DIR, name)
  File.write(path, text)
  path
end

def head(mod, port, log)
  # The MPM and unixd are modules of their own on Unix.
  so = ["mpm_#{MPM}", *%w[unixd authz_core info macro version]].filter_map do |m|
    file = File.join(MODULES, "mod_#{m}.so")
    "LoadModule #{m}_module \"#{file}\"" if File.exist?(file)
  end
  so << "LoadModule dotenv_module \"#{$dotenv}\"" if $dotenv
  <<~CONF
    ServerRoot "#{DIR}"
    ServerName localhost
    Listen 127.0.0.1:#{port}
    PidFile "#{DIR}/httpd.pid"
    DefaultRuntimeDir "#{DIR}"
    ErrorLog "#{log}"
    #{so.join("\n")}
    LoadModule rb_module "#{mod}"
    #{"LoadModule rb_test_module \"#{mod}\"" if File.basename(mod) == File.basename(TEST_MODULE)}
  CONF
end

# Every value must be absent from what httpd wrote.
def leaks(text)
  $values.select { |v, _| text.include?(v) }.values
end

# httpd -t on the lines: [passed?, output, {"server NAME" => hash}].
def check(lines, mod: TEST_MODULE, env: {})
  log = File.join(DIR, "t.log")
  File.delete(log) if File.exist?(log)
  conf = write("t.conf", "#{head(mod, 8124, log)}#{lines}\n")
  out, status = Open3.capture2e(env, HTTPD, "-f", conf, "-t")
  out += File.read(log) if File.exist?(log)
  got = out.scan(/mod_rb test: (\S+) (\S+) (\S+)/).to_h { |s, n, h| ["#{s} #{n}", h] }
  [status.success? && out.include?("Syntax OK"), out, got]
end

# The lines must pass, and each "server NAME" must have the given value.
def gives(name, lines, env: {}, **want)
  ok, out, got = check(lines, env: env)
  known = $values.to_h { |v, n| [hash_of(v), n] }
  text = want.map { |k, _| "#{k}=#{known.fetch(got[k], got[k] ? 'another value' : 'nothing')}" }
  ok &&= got == want.transform_values { |v| hash_of(v) }
  text << "extra #{(got.keys - want.keys).join(', ')}" unless (got.keys - want.keys).empty?
  text << out.lines.last(2).join(" ").strip unless out.include?("Syntax OK")
  report(name, ok && leaks(out).empty?, text.join(", ") + leak_text(out))
end

# The lines must be refused, with this message, at this line of t.conf counted
# from the end of head(); place: the other line the message must give.
def refuses(name, lines, message, line: nil, place: nil, **kw)
  ok, out, = check(lines, **kw)
  at = out[/Syntax error on line (\d+) of/, 1].to_i
  base = head(kw[:mod] || TEST_MODULE, 8124, "x").lines.size
  good = !ok && out.include?(message) && (line.nil? || at == base + line) &&
         (place.nil? || out.include?("t.conf:#{base + place}"))
  report(name, good && leaks(out).empty?,
         "#{out.lines.last(2).map(&:strip).join(' ')[0, 330]}#{leak_text(out)}")
end

def leak_text(out)
  found = leaks(out)
  found.empty? ? "" : "; PRINTED THE VALUE OF #{found.join(', ')}"
end

def test(name)
  return if ONLY && !name.match?(ONLY)

  yield
rescue StandardError => e
  report(name, false, "#{e.class}: #{e.message}")
end

# A vhost with an app of its own; its RubyApp stands last, so lines count from
# the top: <VirtualHost> 1, ServerName 2, then lines.
def vhost(name, *lines)
  plain(name, *lines, "RubyApp \"#{APP}\"")
end

# A vhost without one: the server-level app's.
def plain(name, *lines)
  "#{["<VirtualHost *:8124>", "ServerName #{name}", *lines, "</VirtualHost>"].join("\n")}\n"
end

# mod_dotenv, in two kinds: since 2026-12-26 it hands Define the place of its
# line in the config tree; an older one hands it NULL, and mod_rb then refuses
# a vhost's RubyPassEnv from it.
begin
  all = opts[:dotenv] || [File.join(MODULES, "mod_dotenv.so")].select { |f| File.exist?(f) }
  env = write("probe.env", "PROBE=x\n")
  kinds = all.to_h do |so|
    $dotenv = so
    ok, out, = check(vhost("p.test", "DotEnv \"#{env}\"", "RubyPassEnv PROBE"))
    kind = ok ? :new : (:old if out.include?("update mod_dotenv"))
    # Neither (a crash, another error) must not turn into a SKIP.
    report("mod_dotenv: new or old", false, "#{so}: #{out.lines.last(2).join(' ').strip[0, 250]}") unless kind
    [kind, so]
  end
  DOTENV_OLD = kinds[:old]
  DOTENV_NEW = kinds[:new]
  $dotenv = DOTENV_NEW || DOTENV_OLD
end

def with_dotenv(name, module_file, kind)
  was = $dotenv
  return puts("SKIP #{name} : no #{kind} mod_dotenv") unless module_file

  $dotenv = module_file
  yield
ensure
  $dotenv = was
end

def free_port
  s = TCPServer.new("127.0.0.1", 0)
  s.addr[1]
ensure
  s&.close
end

def graceful(pid)
  return Process.kill(:USR1, pid) unless WINDOWS

  # mpm_winnt's restart event (what httpd -k restart sets for a service)
  require "fiddle/import"
  k = Fiddle.dlopen("kernel32")
  open = Fiddle::Function.new(k["OpenEventA"], [Fiddle::TYPE_INT, Fiddle::TYPE_INT, Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
  set = Fiddle::Function.new(k["SetEvent"], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_INT)
  event = open.call(0x0002, 0, "ap#{pid}_restart")
  raise "no restart event for #{pid}" if event.null?

  set.call(event)
end

def stop(pid)
  WINDOWS ? system("taskkill", "/F", "/T", "/PID", pid.to_s, out: File::NULL, err: File::NULL) : Process.kill(:TERM, pid)
  Process.wait(pid)
rescue Errno::ESRCH, Errno::ECHILD
  nil
end

def wait_for(what, seconds = 60)
  limit = Process.clock_gettime(Process::CLOCK_MONOTONIC) + seconds
  until (r = yield)
    raise "no #{what} after #{seconds} s" if Process.clock_gettime(Process::CLOCK_MONOTONIC) > limit

    sleep 0.2
  end
  r
end

# Start httpd with the lines (8124 is replaced by a free port). Yields an
# object with get, text (output and log so far), rewrite and graceful.
Running = Struct.new(:pid, :port, :conf, :files, :mod) do
  def get(host, path, headers = {})
    Net::HTTP.start("127.0.0.1", port, read_timeout: 30) { |h| h.get(path, headers.merge("Host" => host)) }
  rescue SystemCallError, EOFError
    nil
  end

  def text
    files.map { |f| File.exist?(f) ? File.binread(f) : "" }.join
  end

  def rewrite(lines)
    File.write(conf, head(mod, port, files.last) + lines.gsub("8124", port.to_s))
  end

  def restart
    graceful(pid)
  end
end

# fds: more descriptors for it to inherit (Process.spawn's form). args: more
# arguments.
def running(name, lines, env: {}, mod: TEST_MODULE, fds: {}, args: [])
  files = [File.join(DIR, "#{name}.out"), File.join(DIR, "#{name}.log")]
  r = Running.new(nil, free_port, File.join(DIR, "#{name}.conf"), files, mod)
  r.rewrite(lines)
  args = ["-DFOREGROUND", *args] unless WINDOWS
  # A group of its own: prefork signals its whole group
  group = WINDOWS ? {} : { pgroup: true }
  r.pid = Process.spawn(env, HTTPD, *args, "-f", r.conf, in: File::NULL, out: files[0], err: files[0], **group, **fds)
  yield r
ensure
  stop(r.pid) if r&.pid
end

def finish
  if $fails.zero?
    require "fileutils"
    FileUtils.rm_rf(DIR)
    puts "ALL PASS"
  else
    puts "#{$fails} FAILED"
  end
  exit($fails.zero? ? 0 : 1)
end
