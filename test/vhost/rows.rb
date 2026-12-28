# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Every row of the Rails test app (test/rails/check/rows.rb, the heavy ones
# too) against a virtual host's app (per-vhost apps, finding 9), on Windows and
# Linux. The config is the one of the main app's run: conf/mod_rb-railstest.conf
# (-linux.conf there), whose lines from RubyApp on go into a <VirtualHost>.
# The main config has no app, so no answer can come from one. Arguments:
# harness.rb's; --only is for the rows. On Linux
# test/supervisor/linux-supervisor.sh --rows vhost builds and runs it.
#
# A row that says INFO has not been tested, so here it is a FAIL, unless it is
# in NOT_HERE, with the reason.

require "fileutils"
require "rbconfig"
require_relative "../supervisor/site"

ROOT = File.expand_path("../..", __dir__)
ABORT_ROW = "heavy: app output before an abort (RubyAppAbort restart)"
# Rows that can't apply to a virtual host's app: name => why.
NOT_HERE = {}.freeze

# The app: on Linux a copy on a Linux file system, as linux-rows.sh makes it.
APP_DIR = WINDOWS ? File.join(ROOT, "test/rails") : ENV.fetch("MRB_APP", File.join(Dir.home, "modrb-test/rails"))
BUNDLE = ENV.fetch("MRB_BUNDLE", File.join(Dir.home, ".cache/rbtest-bundle"))
unless WINDOWS
  FileUtils.mkdir_p(File.join(APP_DIR, "log"))
  system("rsync", "-a", "--delete", "--exclude", "tmp/", "--exclude", "log/", "--exclude", ".bundle/", "#{ROOT}/test/rails/", "#{APP_DIR}/", exception: true)
  env = { "BUNDLE_PATH" => BUNDLE, "BUNDLE_WITH" => "crash" }
  system(env, "bundle", "check", chdir: APP_DIR, out: File::NULL, err: File::NULL) || system(env, "bundle", "install", "--quiet", chdir: APP_DIR, exception: true)
end
%w[tmp/fixtures tmp/narrow].each { |d| FileUtils.mkdir_p(File.join(APP_DIR, d)) }
SPOOL_DIR = File.join(DIR, "spool")
Dir.mkdir(SPOOL_DIR)
LOG = File.join(DIR, "vhost.log")

# [the main config's lines, the virtual host's]
def split_conf
  text = File.read(File.join(ROOT, "conf/mod_rb-railstest#{'-linux' unless WINDOWS}.conf")).gsub("\r\n", "\n")
  text = text.lines.reject { |l| l.lstrip.start_with?("#") }.join
  at = text.index(/^(?:<IfDefine !FILE_MODE>\n\s+)?RubyApp /) or raise "no RubyApp line in the conf"
  top = text[0...at]
  main = %w[authz_host log_config reqtimeout].map { |m| "LoadModule #{m}_module \"#{MODULES}/mod_#{m}.so\"\n" }
  # The MPM's settings; head() has loaded it.
  main += top.scan(/^<IfDefine !?PREFORK>\n.*?^<\/IfDefine>\n/m).map { |b| b.gsub(/^\s*LoadModule .*\n/, "") }
  main += top.scan(/^(?:MaxKeepAliveRequests .*\n|<Directory .*?^<\/Directory>\n)/m)
  # head() has these two; the log and the spool are this run's.
  own = text[at..].gsub(/^(?:PidFile|DefaultRuntimeDir) .*\n/, "")
  own = own.sub(/^ErrorLog .*$/, "ErrorLog \"#{LOG}\"").sub(/^RubyTempDir .*$/, "RubyTempDir \"#{SPOOL_DIR}\"")
  raise "no ErrorLog or RubyTempDir line in the conf" unless own.include?(LOG) && own.include?(SPOOL_DIR)

  [main.join, own]
end

# rows.rb's lines, printed and judged; the names of the rows that passed.
def rows(site, *args)
  base = "http://127.0.0.1:#{site.r.port}"
  script = File.join(APP_DIR, "check/rows.rb") # the copy's: its fixtures are the app's
  passed = []
  IO.popen([RbConfig.ruby, script, "#{base}/rbtest", "--heavy", "--spool", SPOOL_DIR, "--noroot", "#{base}/norootrb",
            "--error-log", LOG, "--main-log", site.r.files.last, *args], err: %i[child out]) do |io|
    io.each_line(chomp: true) do |l|
      kind, rest = l.split(" ", 2)
      why = NOT_HERE.find { |name, _| rest.to_s.start_with?("#{name} ") }&.last
      if kind == "PASS" && !why
        passed << rest
        puts l
      elsif %w[PASS FAIL INFO].include?(kind)
        next puts("NOT HERE #{rest} : #{why}") if why
        next if kind == "INFO" && rest.start_with?(ABORT_ROW) && !args.include?("--output-abort") # it runs alone

        $fails += 1
        puts kind == "INFO" ? "FAIL #{rest}  <- not tested (INFO)" : l
      else
        puts "  #{l}"
      end
    end
  end
  report("rows.rb ran to its end", false, $?.to_s) unless [0, 1].include?($?.exitstatus)
  passed
end

main, own = split_conf
paths = { "MODRB_SRC" => ROOT, "MRB_APP" => APP_DIR, "MRB_RUN" => DIR, "MRB_BUNDLE" => BUNDLE, "MRB_HTTPD" => File.expand_path("../..", HTTPD) }
# The rows ask for 127.0.0.1; site() has a virtual host without an app before it.
vhosts = plain("rails.test", "ServerAlias 127.0.0.1", own)
args = !WINDOWS && MPM == "prefork" ? ["-D", "PREFORK"] : []
site(vhosts, main: main, env: paths, mod: MODULE, args: args) do |s|
  log = -> { File.exist?(LOG) ? File.binread(LOG) : "" }
  started = -> { log.call.scan(/started modrb_host, pid (\d+)/).flatten }
  up = within(120) { s.r.get("rails.test", "/rbtest/")&.code == "200" }
  report("the virtual host's app answers", up, up ? "modrb_host, pid #{started.call.join(', ')}" : (s.log + log.call).lines.last(5).join(" "))
  next unless up

  passed = rows(s, *(["--only", ONLY.source] if ONLY))
  report("rows: some have passed", !passed.empty?, passed.size.to_s)
  report("one modrb_host served them all", started.call.size == 1, "pids #{started.call.join(', ')}")
  bad = log.call.lines.grep(/:(?:crit|alert|emerg)\]/)
  report("no line at crit or above", bad.empty?, bad.first(3).join(" "))
  unless ONLY
    passed = rows(s, "--output-abort", "--only", "before an abort")
    report("the abort row ran alone, and gave one new modrb_host", passed.size == 1 && started.call.size == 2, "pids #{started.call.join(', ')}")
  end
  if $fails.positive?
    puts "  the logs are kept: #{DIR}"
  end
end
finish
