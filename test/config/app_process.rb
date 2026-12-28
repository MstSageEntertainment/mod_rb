# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 6: what mod_rb needs to start a vhost app's process.
# That cmake --install puts its programs beside the module, that
# mod_rb finds it there and nowhere else, and the environment it builds for it,
# up to a real modrb_host started with exactly that. What httpd starts itself is
# in test/supervisor. Arguments: harness.rb; modrb_host, its test client and
# cmake_install.cmake are taken from MODULE's directory.

require "etc"
require "fileutils"
require "rbconfig"
require_relative "harness"

BUILD = File.dirname(MODULE)
EXE = WINDOWS ? ".exe" : ""
HOST_NAME = "modrb_host#{EXE}"
WATCH_NAME = "modrb_watch#{EXE}" # what starts modrb_host
ROWS = File.expand_path("../host/rows.rb", __dir__)
HOST_APP = File.expand_path("../host/app.rb", __dir__)
ODD = "with spaces, \u00e9 \u00fc \u4e2d\u6587"

# --- what cmake --install does ----------------------------------------------

# The build's own install script, with its one destination replaced: nothing is
# written outside this test's directory.
def install(dest)
  script = File.read(File.join(BUILD, "cmake_install.cmake"), encoding: "UTF-8")
  real = script.scan(/file\(INSTALL DESTINATION "([^"]+)"/).flatten.uniq
  raise "#{real.size} destinations" unless real.size == 1

  script = script.gsub(real[0], dest).gsub(/file\(WRITE "[^"$]*\//, "file(WRITE \"#{DIR}/")
  raise "the real destination is still there" if script.include?(real[0]) || script.scan("file(WRITE").size != script.scan("file(WRITE \"#{DIR}/").size

  cmake = File.read(File.join(BUILD, "CMakeCache.txt"))[/^CMAKE_COMMAND:INTERNAL=(.+?)\r?$/, 1]
  out, status = Open3.capture2e(cmake, "-P", write("install.cmake", script))
  raise "install: #{out.strip[-300..]}" unless status.success?
end

INSTALLED = File.join(DIR, "#{ODD} installed")

test "install" do
  FileUtils.mkdir_p(INSTALLED)
  install(INSTALLED)
  names = Dir.children(INSTALLED).sort
  report("install: the module and its programs, nothing else", names == ["mod_rb.so", HOST_NAME, WATCH_NAME].sort, names.join(", "))
  same = names.all? { |n| FileUtils.identical?(File.join(INSTALLED, n), File.join(BUILD, n)) }
  report("install: the same files as in the build", same)
  report("install: modrb_host can be run", File.executable?(File.join(INSTALLED, HOST_NAME)))
end

# {"libapr-1" => real path, ...} as the loader finds them for a file, without
# LD_LIBRARY_PATH.
def libraries(file)
  out, = Open3.capture2e({ "LD_LIBRARY_PATH" => nil }, "ldd", file)
  out.scan(/^\s*(lib(?:apr-1|aprutil-1|ruby))\S* => (.+?)(?: \(0x\h+\))?$/).to_h do |name, path|
    [name, File.exist?(path) ? File.realpath(path) : path]
  end
end

unless WINDOWS
  test "libraries" do
    host = File.join(INSTALLED, HOST_NAME)
    got = File.exist?(host) ? libraries(host) : {}
    { "libapr-1" => HTTPD, "libaprutil-1" => HTTPD, "libruby" => MODULE }.each do |name, other|
      want = libraries(other)[name]
      report("libraries: #{name}, the installed modrb_host loads the same file as #{other == HTTPD ? "httpd" : "the module"}",
             !want.nil? && File.exist?(want) && got[name] == want, "#{got[name].inspect}, not #{want.inspect}"[0, got[name] == want ? 0 : 300])
    end
  end
end

# --- where mod_rb looks for it ------------------------------------------------

# A directory with a copy of the module, and of its programs unless told not to.
def modules(name, mod: TEST_MODULE, host: true, watch: true)
  dir = File.join(DIR, name)
  FileUtils.mkdir_p(dir)
  FileUtils.cp(mod, dir)
  FileUtils.cp(File.join(BUILD, HOST_NAME), dir) if host
  FileUtils.cp(File.join(BUILD, WATCH_NAME), dir) if watch
  File.join(dir, File.basename(mod))
end

# httpd writes a byte that isn't ASCII as \xNN and a backslash as two.
def program(out, host)
  text = out[/mod_rb test program: #{Regexp.escape(host)} (.*?)\r?$/, 1].to_s
  text.b.gsub(/\\(?:x(\h\h)|\\)/n) { $1 ? $1.hex.chr : "\\" }.force_encoding("UTF-8")
end

MISSING = "RubyApp: in a <VirtualHost> it needs #{HOST_NAME} beside the module"

NO_WATCH = "RubyApp: in a <VirtualHost> it needs #{WATCH_NAME} beside the module"

test "watcher" do
  alone = modules("no watcher", watch: false)
  refuses("watcher: missing, with a vhost app", vhost("a.test"), NO_WATCH, line: 3, mod: alone)
  refuses("watcher: missing, the shipped module", vhost("a.test"), NO_WATCH, line: 3,
          mod: modules("no watcher, shipped", mod: MODULE, watch: false))
  ok, out, = check("RubyApp \"#{APP}\"\n#{plain("a.test")}", mod: alone)
  report("watcher: missing, no vhost app: nothing is looked for", ok, ok ? "" : out.lines.last.strip[0, 300])
  unless WINDOWS
    not_exec = modules("a watcher not executable")
    File.chmod(0o644, File.join(File.dirname(not_exec), "modrb_watch"))
    refuses("watcher: a file that can't be run", vhost("a.test"), NO_WATCH, line: 3, mod: not_exec)
  end
end

unless WINDOWS
  # The kernel's limit for one NAME=value, its NUL included
  test "size" do
    fits = "x" * (131_072 - "KEY=".size - 1)
    ok, out, = check(vhost("a.test", "RubyEnv KEY #{fits}"))
    report("size: RubyEnv, NAME=value of 131,072 bytes in a vhost", ok, ok ? "" : out.lines.last(2).join(" ").strip[0, 300])
    refuses("size: RubyEnv, one byte more", vhost("a.test", "RubyEnv KEY #{fits}x"), "RubyEnv: the variable is too long", line: 3)
    refuses("size: RubyEnv, one byte more in the name", vhost("a.test", "RubyEnv KEY2 #{fits}"), "RubyEnv: the variable is too long", line: 3)
    ok, out, = check("RubyApp \"#{APP}\"\nRubyEnv KEY #{fits}x\n#{plain("a.test")}")
    report("size: the main config's has no such limit", ok, ok ? "" : out.lines.last(2).join(" ").strip[0, 300])
    ok, out, = check(vhost("a.test", "Define SRC #{fits}x", "RubyPassEnv KEY SRC"))
    report("size: nor has RubyPassEnv", ok, ok ? "" : out.lines.last(2).join(" ").strip[0, 300])
  end
end

test "program" do
  so = modules(ODD)
  ok, out, = check(vhost("a.test"), mod: so)
  report("program: found beside the module, a path with spaces and non-ASCII characters",
         ok && program(out, "a.test") == File.join(File.dirname(so), HOST_NAME),
         ok ? program(out, "a.test") : out.lines.last(2).join(" ").strip[0, 300])
  if File.exist?(File.join(INSTALLED, HOST_NAME))
    ok, out, = check(vhost("a.test"), mod: File.join(INSTALLED, "mod_rb.so"))
    report("program: as installed", ok, ok ? "" : out.lines.last(2).join(" ").strip[0, 300])
  else
    report("program: as installed", false, "not installed")
  end

  alone = modules("alone", host: false)
  refuses("program: missing, with a vhost app", vhost("a.test"), MISSING, line: 3, mod: alone)
  refuses("program: missing, the shipped module", vhost("a.test"), MISSING, line: 3,
          mod: modules("alone, shipped", mod: MODULE, host: false))
  refuses("program: missing, with a main app too", "RubyApp \"#{APP}\"\n#{vhost("a.test")}", MISSING, line: 4, mod: alone)
  ok, out, = check("RubyApp \"#{APP}\"\nRubyEnv KEY x\n#{plain("a.test")}", mod: alone)
  report("program: missing, no vhost app: nothing is looked for", ok, ok ? "" : out.lines.last.strip[0, 300])

  # One in every other place it could come from
  elsewhere = File.dirname(modules("elsewhere"))
  FileUtils.cp(File.join(BUILD, HOST_NAME), DIR) # ServerRoot
  Dir.chdir(elsewhere) do
    refuses("program: not from PATH, the working directory or ServerRoot", vhost("a.test"), MISSING, line: 3,
            mod: alone, env: { "PATH" => [elsewhere, ENV.fetch("PATH")].join(File::PATH_SEPARATOR) })
  end
  File.delete(File.join(DIR, HOST_NAME))

  not_file = modules("a directory", host: false)
  Dir.mkdir(File.join(File.dirname(not_file), HOST_NAME))
  refuses("program: a directory of that name", vhost("a.test"), MISSING, line: 3, mod: not_file)
  unless WINDOWS
    not_exec = modules("not executable")
    File.chmod(0o644, File.join(File.dirname(not_exec), HOST_NAME))
    refuses("program: a file that can't be run", vhost("a.test"), MISSING, line: 3, mod: not_exec)
  end
end

# --- the environment ----------------------------------------------------------

BASE = if WINDOWS
         %w[SystemRoot windir SystemDrive ComSpec PATHEXT PATH TEMP TMP USERPROFILE NUMBER_OF_PROCESSORS
            PROCESSOR_ARCHITECTURE]
       else
         %w[PATH LANG LC_ALL TZ TMPDIR HOME USER]
       end

# {vhost => [[name, value], ...]}: what mod_rb built for each vhost's app, as
# the test module wrote it.
def environments(lines, env: {})
  to = Dir.mktmpdir("env", DIR)
  ok, out, = check(lines, env: env.merge("MODRB_TEST_ENVIRON" => to))
  got = Dir.children(to).to_h do |f|
    [f.delete_suffix(".env"), File.binread(File.join(to, f)).force_encoding("UTF-8").split("\0").map { |e| e.split("=", 2) }]
  end
  [got, "#{ok ? '' : out.lines.last(2).join(' ').strip}#{leak_text(out)}", to]
end

# What httpd itself was started with, for the base names.
def base_of(env)
  given = ENV.to_h.merge(env)
  BASE.filter_map do |n|
    key = WINDOWS ? given.keys.find { |k| k.casecmp?(n) } : n
    [n, given[key]] if given[key]
  end.to_h
end

# Windows: the directories of the APR and Ruby DLLs httpd has loaded, which must
# be PATH's first two entries. Returns the rest.
def after_dlls(path)
  apr, ruby, rest = path.to_s.split(";", 3)
  ok = File.exist?("#{apr}\\libapr-1.dll") && File.exist?("#{ruby}\\#{RbConfig::CONFIG['LIBRUBY_SO']}")
  ok ? rest : "no DLL directories first: #{path.to_s[0, 200]}"
end

def differences(got, want)
  names = got.map(&:first)
  text = (want.keys - names).map { |n| "no #{n}" } + (names - want.keys).map { |n| "extra #{n}" }
  text += names.tally.select { |_, c| c > 1 }.keys.map { |n| "#{n} twice" }
  text + got.filter_map { |n, v| "#{n}=#{v.inspect[0, 120]}" if want.key?(n) && want[n] != v }
end

test "environment" do
  planted = { "MODRB_T_PLANTED" => fake("planted"), "RUBYOPT" => "-W0", "BUNDLE_GEMFILE" => "/no/such/#{fake('gemfile')}",
              "SECRET_KEY_BASE" => fake("key"), "LD_LIBRARY_PATH" => "/no/such", "GEM_HOME" => "/no/such" }
  given = if WINDOWS
            # Not NUMBER_OF_PROCESSORS: Windows sets that itself in every process
            { "USERPROFILE" => "C:\\Users\\\u00dcn\u00ef \u4e2d", "TEMP" => DIR.tr("/", "\\"), "PATHEXT" => ".EXE" }
          else
            { "LANG" => "C.UTF-8", "LC_ALL" => "C", "TZ" => "Europe/Berlin", "TMPDIR" => DIR,
              "HOME" => "/no/such/home", "USER" => "nobody-real" }
          end
  got, text, = environments(vhost("a.test"), env: planted.merge(given))
  want = base_of(given)
  unless WINDOWS # the account's, not what the variables say
    me = Etc.getpwuid
    want.merge!("HOME" => me.dir, "USER" => me.name)
  end
  list = got["a.test"] || []
  if WINDOWS
    path = list.assoc("PATH")
    path[1] = after_dlls(path[1]) if path
    report("environment: sorted by name, as CreateProcess wants it", !list.empty? && list.map(&:first) == list.map(&:first).sort_by(&:upcase),
           list.map(&:first).join(" "))
  end
  diff = differences(list, want)
  report("environment: exactly the base list", diff.empty? && text.empty?, (diff << text).join("; "))
  report("environment: nothing else of httpd's", !list.empty? && planted.keys.none? { |k| list.assoc(k) }, list.map(&:first).join(" "))

  gone = WINDOWS ? "TMP" : "LC_ALL"
  got, text, = environments(vhost("a.test"), env: given.merge(gone => nil))
  report("environment: #{gone}, which httpd doesn't have, is left out",
         got["a.test"]&.assoc(gone).nil? && got["a.test"]&.size == want.size - 1, "#{got['a.test']&.size} #{text}")
end

test "overrides" do
  BASE.each do |name|
    v = fake(name)
    spellings = WINDOWS ? [name, name.swapcase] : [name]
    spellings.each do |spelled|
      got, text, = environments(vhost("a.test", "RubyEnv #{spelled} #{v}"))
      list = got["a.test"] || []
      same = list.select { |n, _| WINDOWS ? n.casecmp?(name) : n == name }
      value = same.dig(0, 1)
      value = after_dlls(value) if WINDOWS && name == "PATH"
      report("overrides: #{name}#{" as #{spelled}" if spelled != name}",
             same.map(&:first) == [spelled] && value == v && text.empty?, "#{same.inspect[0, 200]} #{text}")
    end
  end
  unless WINDOWS
    got, = environments(vhost("a.test", "RubyEnv lang x"), env: { "LANG" => "C" })
    report("overrides: another case is another variable", got["a.test"]&.assoc("LANG") == %w[LANG C] &&
           got["a.test"].assoc("lang") == %w[lang x])
  end
end

test "whose" do
  a = fake("a")
  b = fake("b")
  main = fake("main")
  secret = fake("secret")
  name = WINDOWS ? "TEMP" : "TZ"
  got, text, dir = environments(
    "RubyApp \"#{APP}\"\nRubyEnv ONLY_MAIN #{main}\nDefine SRC #{secret}\n" +
    vhost("a.test", "RubyEnv KEY #{a}", "RubyEnv SPACES \"two  #{a} words\"", "RubyPassEnv PASSED SRC", "RubyPassEnv #{name} SRC") +
    vhost("b.test", "RubyEnv KEY #{b}") + plain("c.test"), env: { name => "from-httpd" }
  )
  list = got["a.test"] || []
  report("whose: each vhost app has its own", list.assoc("KEY") == ["KEY", a] && got["b.test"]&.assoc("KEY") == ["KEY", b], text)
  report("whose: a value with spaces", list.assoc("SPACES") == ["SPACES", "two  #{a} words"])
  report("whose: the main config's RubyEnv is in none", !got.empty? && got.values.none? { |l| l.assoc("ONLY_MAIN") })
  report("whose: only vhosts with an app have one", got.keys.sort == %w[a.test b.test], got.keys.join(" "))
  all = Dir.children(dir).map { |f| File.binread(File.join(dir, f)) }.join
  report("whose: no RubyPassEnv value or name of its own in any block",
         !all.empty? && !all.include?(secret) && !all.include?("PASSED"))
  report("whose: a base name that RubyPassEnv sets keeps httpd's value here (stdin replaces it)",
         list.assoc(name) == [name, "from-httpd"], list.assoc(name).inspect)
end

# --- a real modrb_host with it --------------------------------------------------

test "started" do
  v = fake("value")
  path = WINDOWS ? "C:\\no\\such;C:\\nor this" : "/no/such:/nor this"
  got, text, dir = environments(vhost("a.test", "RubyEnv KEY \"#{v} \u00e9 \u4e2d\"", "RubyEnv PATH \"#{path}\""),
                                env: { "MODRB_T_PLANTED" => fake("planted") })
  if got["a.test"].nil?
    report("started", false, "no environment#{text}")
  elsif !File.exist?(File.join(INSTALLED, HOST_NAME))
    report("started", false, "modrb_host isn't installed")
  else
    out, = Open3.capture2e(RbConfig.ruby, ROWS, File.join(INSTALLED, HOST_NAME), File.join(BUILD, "modrb_host_test#{EXE}"),
                           HOST_APP, "--environ", File.join(dir, "a.test.env"), "--only", "^environ$")
    rows = out.lines.grep(/^(PASS|FAIL) /)
    rows.each { |l| report("started: #{l[5..].split(' : ').first.strip}", l.start_with?("PASS"), l.split(" : ", 2)[1].to_s.strip) }
    report("started: the installed modrb_host, PATH set by the app", out.include?("ALL PASS") && rows.size >= 3, out.lines.last(2).join(" ").strip[0, 300])
  end
end

finish