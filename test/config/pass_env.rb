# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, findings 5a and 5b: which value a RubyPassEnv line gets, and
# when it is refused. In a <VirtualHost> it is the value its source has at that
# line, unless another <VirtualHost> set it; in the main config the last one in
# the whole config, as in 1.0.0, unless a vhost has an app of its own: then the
# vhosts' rule holds there too. Arguments: harness.rb.

require_relative "harness"

OTHER = "RubyPassEnv: the source was set for another <VirtualHost>, at"
KEEP = "the source must have its value before this line and keep it"
NEEDS = "in a <VirtualHost> it needs a RubyApp in the same <VirtualHost>"

# --- a vhost's own value ---------------------------------------------------

test "define" do
  a = fake("a")
  b = fake("b")
  gives("define: the same name in two vhosts",
        vhost("a.test", "Define SRC #{a}", "RubyPassEnv KEY SRC") +
        vhost("b.test", "Define SRC #{b}", "RubyPassEnv KEY SRC"),
        "a.test KEY" => a, "b.test KEY" => b)
  gives("define: again before each line of one vhost",
        vhost("a.test", "Define SRC #{a}", "RubyPassEnv ONE SRC",
              "Define SRC #{b}", "RubyPassEnv TWO SRC"),
        "a.test ONE" => a, "a.test TWO" => b)
  gives("define: UnDefine after the line",
        vhost("a.test", "Define SRC #{a}", "RubyPassEnv KEY SRC", "UnDefine SRC"),
        "a.test KEY" => a)
  gives("define: a source of the main config, one value for both",
        "Define SRC #{a}\n" + vhost("a.test", "RubyPassEnv KEY SRC") +
        vhost("b.test", "RubyPassEnv SRC"),
        "a.test KEY" => a, "b.test SRC" => a)
  odd = fake("odd", %q( "q" 'r' \\ \\" $x ${ # end))
  file = write("odd.conf", "Define SRC \"#{odd.gsub(/["\\]/) { |c| "\\#{c}" }}\"\n")
  gives("define: spaces, quotes and backslashes survive",
        vhost("a.test", "Include \"#{file}\"", "RubyPassEnv KEY SRC"),
        "a.test KEY" => odd)
end

test "environment" do
  a = fake("a")
  b = fake("b")
  gives("environment: httpd's own variable, then a Define over it",
        vhost("a.test", "RubyPassEnv KEY MODRB_T_SRC") +
        vhost("b.test", "Define MODRB_T_SRC #{b}", "RubyPassEnv KEY MODRB_T_SRC"),
        env: { "MODRB_T_SRC" => a }, "a.test KEY" => a, "b.test KEY" => b)
end

test "dotenv" do
  a = fake("a")
  b = fake("b")
  only_a = fake("only-a")
  ea = write("a.env", "# app a\nSECRET=#{a}\nexport ONLY_A=\"#{only_a}\"\n")
  eb = write("b.env", "SECRET='#{b}'\n")
  each_own = vhost("a.test", "DotEnv \"#{ea}\"", "RubyPassEnv SECRET", "RubyPassEnv ONLY_A") +
             vhost("b.test", "DotEnv \"#{eb}\"", "RubyPassEnv SECRET")
  shared = "DotEnv \"#{ea}\"\n" + vhost("a.test", "RubyPassEnv SECRET") + vhost("b.test", "RubyPassEnv SECRET")
  main_only = "DotEnv \"#{ea}\"\nRubyPassEnv SECRET\n"
  with_dotenv("dotenv", DOTENV_NEW, "new") do
    gives("dotenv: a file in each vhost, the same name", each_own,
          "a.test SECRET" => a, "a.test ONLY_A" => only_a, "b.test SECRET" => b)
    refuses("dotenv: its line after the RubyPassEnv",
            vhost("a.test", "RubyPassEnv SECRET", "DotEnv \"#{ea}\""),
            "the source must have its value before this line", line: 3)
    refuses("dotenv: b's file lacks a line that a's has",
            vhost("a.test", "DotEnv \"#{ea}\"", "RubyPassEnv ONLY_A") +
            vhost("b.test", "DotEnv \"#{eb}\"", "RubyPassEnv SECRET", "RubyPassEnv ONLY_A"),
            OTHER, line: 11, place: 3)
    gives("dotenv: one file in the main config, shared", shared, "a.test SECRET" => a, "b.test SECRET" => a)
    gives("dotenv: the main config's own", main_only + vhost("a.test"), "main SECRET" => a)
    low = write("low.env", "only_a=#{b}\n")
    refuses("dotenv: another vhost's file sets the name in other case",
            "Define ONLY_A #{a}\n" + vhost("a.test", "DotEnv \"#{low}\"") + vhost("b.test", "RubyPassEnv ONLY_A"),
            OTHER, line: 9, place: 4)
  end
  with_dotenv("dotenv, old", DOTENV_OLD, "old") do
    old = "RubyPassEnv: update mod_dotenv"
    refuses("dotenv, old: a file in each vhost", each_own, old, line: 4, place: 3)
    refuses("dotenv, old: one file in the main config", shared, old, line: 4, place: 1)
    refuses("dotenv, old: the main config's own line, with a vhost app", main_only + vhost("a.test"), old,
            line: 2, place: 1)
    gives("dotenv, old: the main config's own line, no vhost app", main_only + plain("a.test"), "main SECRET" => a)
    gives("dotenv, old: a vhost's Define needs nothing of it",
          "DotEnv \"#{ea}\"\n" + vhost("a.test", "Define SRC #{b}", "RubyPassEnv KEY SRC"), "a.test KEY" => b)
  end
end

# --- a source of another vhost ----------------------------------------------

test "forgotten" do
  # Defines are global in httpd: a name the second vhost doesn't define still
  # has the first one's value there.
  a = fake("a")
  b = fake("b")
  first = ["Define SRC #{a}", "RubyPassEnv KEY SRC"]
  forgot = vhost("b.test", "RubyPassEnv KEY SRC")
  refuses("forgotten: a name only an earlier vhost defines", vhost("a.test", *first) + forgot, OTHER, line: 9, place: 3)
  refuses("forgotten: which that vhost never passes", vhost("a.test", first[0]) + forgot, OTHER, line: 8, place: 3)
  refuses("forgotten: a vhost without an app defines it", plain("a.test", first[0]) + forgot, OTHER, line: 7, place: 3)
  refuses("forgotten: its Define is that vhost's last line",
          "<VirtualHost *:8124>\nDefine SRC #{a}\n</VirtualHost>\n" + forgot, OTHER, line: 6, place: 2)
  refuses("forgotten: it redefines one of the main config",
          "Define SRC #{b}\n" + vhost("a.test", *first) + forgot, OTHER, line: 10, place: 4)
  refuses("forgotten: in containers",
          vhost("a.test", "<IfModule rb_module>", "<IfDefine !NO>", *first, "</IfDefine>", "</IfModule>") + forgot,
          OTHER, line: 13, place: 5)
  inc = write("inc.conf", "Define SRC #{a}\n")
  refuses("forgotten: its Define in an Include", vhost("a.test", "Include \"#{inc}\"") + forgot,
          "#{OTHER} #{inc}:1;", line: 8)
  refuses("forgotten: with UnDefine in the earlier vhost", vhost("a.test", *first, "UnDefine SRC") + forgot,
          "RubyPassEnv: the source is not defined", line: 10)
  refuses("forgotten: a Define without a value in b leaves a's",
          vhost("a.test", *first) + vhost("b.test", "Define SRC", "RubyPassEnv KEY SRC"), OTHER, line: 10, place: 3)
  if File.exist?(File.join(MODULES, "mod_macro.so"))
    refuses("forgotten: both vhosts from one Macro",
            "<Macro App $host $define>\n<VirtualHost *:8124>\nServerName $host\n$define SRC #{a}\n" \
            "RubyPassEnv KEY SRC\nRubyApp \"#{APP}\"\n</VirtualHost>\n</Macro>\n" \
            "Use App a.test Define\nUse App b.test ServerAlias\n", OTHER)
  end
end

test "case" do
  # httpd keeps the values in a table that ignores case, but knows the names
  # exactly: another spelling replaces the value.
  a = fake("a")
  b = fake("b")
  first = vhost("a.test", "Define db_pass #{a}", "RubyPassEnv KEY db_pass")
  second = vhost("b.test", "RubyPassEnv DB_PASS")
  refuses("case: it replaces the main config's", "Define DB_PASS #{b}\n" + first + second, OTHER, line: 10, place: 4)
  refuses("case: it wins over httpd's environment", first + second, OTHER, line: 9, place: 3, env: { "DB_PASS" => b })
  gives("case: UnDefine in another spelling gives the environment's back",
        vhost("a.test", "Define db_pass #{a}", "RubyPassEnv KEY db_pass", "UnDefine DB_PASS") + second,
        env: { "DB_PASS" => b }, "a.test KEY" => a, "b.test DB_PASS" => b)
  gives("case: b defines its own spelling again",
        "Define DB_PASS #{a}\n" + first + vhost("b.test", "Define DB_PASS #{b}", "RubyPassEnv DB_PASS"),
        "a.test KEY" => a, "b.test DB_PASS" => b)
end

test "shared" do
  a = fake("a")
  b = fake("b")
  gives("shared: defined in the main config, before and between the vhosts",
        "Define SRC #{a}\n" + vhost("a.test", "RubyPassEnv KEY SRC") + "Define TWO #{b}\n" +
        vhost("b.test", "RubyPassEnv KEY SRC", "RubyPassEnv T TWO"),
        "a.test KEY" => a, "b.test KEY" => a, "b.test T" => b)
  inc = write("sinc.conf", "Define SRC #{a}\n")
  gives("shared: in an Include right after a vhost closes",
        vhost("a.test") + "Include \"#{inc}\"\n" + vhost("b.test", "RubyPassEnv KEY SRC"), "b.test KEY" => a)
  gives("shared: httpd's environment",
        vhost("a.test", "RubyPassEnv KEY MODRB_T_SRC") + vhost("b.test", "RubyPassEnv KEY MODRB_T_SRC"),
        env: { "MODRB_T_SRC" => a }, "a.test KEY" => a, "b.test KEY" => a)
  gives("shared: both vhosts include the file that defines it",
        vhost("a.test", "Include \"#{inc}\"", "RubyPassEnv KEY SRC") +
        vhost("b.test", "Include \"#{inc}\"", "RubyPassEnv KEY SRC"),
        "a.test KEY" => a, "b.test KEY" => a)
  # docs/directives.md says this can't be seen
  gives("shared: a copy made on purpose is not refused",
        vhost("a.test", "Define SRC #{a}") + vhost("b.test", "Define MINE ${SRC}", "RubyPassEnv KEY MINE"),
        "b.test KEY" => a)
end

# --- where the line stands -------------------------------------------------

test "include" do
  a = fake("a")
  b = fake("b")
  line = write("line.conf", "RubyPassEnv KEY SRC\n")
  gives("include: the line in one file, included by two vhosts",
        vhost("a.test", "Define SRC #{a}", "Include \"#{line}\"") +
        vhost("b.test", "Define SRC #{b}", "Include \"#{line}\"", "RubyPassEnv LAST SRC"),
        "a.test KEY" => a, "b.test KEY" => b, "b.test LAST" => b)
  fa = write("va.conf", vhost("a.test", "Define SRC #{a}", "RubyPassEnv KEY SRC"))
  fb = write("vb.conf", vhost("b.test", "Define SRC #{b}", "RubyPassEnv KEY SRC"))
  gives("include: each vhost a file of its own",
        "Include \"#{fa}\"\nIncludeOptional \"#{fb}\"\n",
        "a.test KEY" => a, "b.test KEY" => b)
end

test "containers" do
  a = fake("a")
  b = fake("b")
  body = lambda do |v|
    ["Define SRC #{v}", "<IfModule rb_module>", "RubyPassEnv ONE SRC", "</IfModule>",
     "<IfDefine FLAG>", "RubyPassEnv TWO SRC", "<IfDefine !NOFLAG>", "RubyPassEnv THREE SRC",
     "</IfDefine>", "</IfDefine>", "<IfDefine NOFLAG>", "RubyPassEnv NEVER NO_SUCH", "</IfDefine>",
     "<IfModule no_such_module>", "RubyPassEnv NEVER NO_SUCH", "</IfModule>"]
  end
  gives("containers: IfModule, IfDefine, nested, and those not taken",
        "Define FLAG\n" + vhost("a.test", *body.call(a)) + vhost("b.test", *body.call(b)),
        "a.test ONE" => a, "a.test TWO" => a, "a.test THREE" => a,
        "b.test ONE" => b, "b.test TWO" => b, "b.test THREE" => b)
end

test "macro" do
  if File.exist?(File.join(MODULES, "mod_macro.so"))
    a = fake("a")
    b = fake("b")
    macro = "<Macro PassKey $name>\nRubyPassEnv $name SRC\n</Macro>\n"
    gives("macro: the line in a Macro used by two vhosts",
          macro + vhost("a.test", "Define SRC #{a}", "Use PassKey KEY") +
          vhost("b.test", "Define SRC #{b}", "Use PassKey KEY"),
          "a.test KEY" => a, "b.test KEY" => b)
    with_dotenv("macro, DotEnv", DOTENV_NEW, "new") do
      ea = write("ma.env", "SRC=#{a}\n")
      eb = write("mb.env", "SRC=#{b}\n")
      gives("macro: the whole vhost from a Macro, its DotEnv a parameter",
            "<Macro App $host $file>\n<VirtualHost *:8124>\nServerName $host\n" \
            "DotEnv \"$file\"\nRubyPassEnv KEY SRC\nRubyApp \"#{APP}\"\n</VirtualHost>\n</Macro>\n" \
            "Use App a.test \"#{ea}\"\nUse App b.test \"#{eb}\"\n",
            "a.test KEY" => a, "b.test KEY" => b)
    end
  else
    puts "SKIP macro : no mod_macro"
  end
end

test "neighbours" do
  # The line goes back into httpd's tree by hand: nothing around it may be
  # lost, whatever stands first, last or alone.
  a = fake("a")
  gives("neighbours: first, last and alone in a section",
        "Define SRC #{a}\n<VirtualHost *:8124>\nRubyPassEnv FIRST SRC\n" \
        "<Location /x>\nRequire all granted\n</Location>\nRubyPassEnv MID SRC\n" \
        "RubyPassEnv LAST SRC\nServerName a.test\nRubyApp \"#{APP}\"\n</VirtualHost>\n" \
        "<VirtualHost *:8124>\n<IfModule rb_module>\nRubyPassEnv ALONE SRC\n</IfModule>\n" \
        "ServerName b.test\nRubyApp \"#{APP}\"\n</VirtualHost>\n",
        "a.test FIRST" => a, "a.test MID" => a, "a.test LAST" => a, "b.test ALONE" => a)
  refuses("neighbours: an error after the line keeps its own line number",
          "Define SRC #{a}\nRubyPassEnv KEY SRC\nRubyThreads 0\n",
          "RubyThreads: expected", line: 3)
end

# --- the main config: as 1.0.0 ----------------------------------------------

test "main" do
  a = fake("a")
  b = fake("b")
  gives("main: the last Define wins for every line",
        "Define SRC #{a}\nRubyPassEnv ONE SRC\nDefine SRC #{b}\nRubyPassEnv TWO SRC\n",
        "main ONE" => b, "main TWO" => b)
  gives("main: a source defined after the line",
        "RubyPassEnv KEY SRC\nDefine SRC #{a}\n", "main KEY" => a)
  gives("main: a Define in a vhost without an app counts too",
        "Define SRC #{a}\nRubyPassEnv KEY SRC\n" + plain("a.test", "Define SRC #{b}"), "main KEY" => b)
  gives("main: so does one that only a vhost has",
        plain("a.test", "Define SRC #{b}") + "RubyPassEnv KEY SRC\n", "main KEY" => b)
  gives("main: and one in another spelling",
        "Define SRC #{a}\nRubyPassEnv KEY SRC\n" + plain("a.test", "Define src #{b}"), "main KEY" => b)
  refuses("main: and an UnDefine", "Define SRC #{a}\nRubyPassEnv KEY SRC\n" + plain("a.test", "UnDefine SRC"),
          "RubyPassEnv: the source is not defined", line: 2)
end

# With an app in any vhost, a line of the main config follows the vhosts' rule.
test "main with a vhost app" do
  a = fake("a")
  b = fake("b")
  app = vhost("a.test")
  line = "RubyPassEnv KEY SRC\n"
  gives("main with a vhost app: a source defined before the line", "Define SRC #{a}\n#{line}#{app}", "main KEY" => a)
  gives("main with a vhost app: the same value again later",
        "Define SRC #{a}\n#{line}#{app}Define SRC #{a}\n", "main KEY" => a)
  gives("main with a vhost app: httpd's environment", "RubyPassEnv KEY MODRB_T_SRC\n#{app}",
        env: { "MODRB_T_SRC" => a }, "main KEY" => a)
  refuses("main with a vhost app: defined after the line", "#{line}#{app}Define SRC #{a}\n", KEEP, line: 1, place: 6)
  refuses("main with a vhost app: changed after the line, in the vhost",
          "Define SRC #{a}\n#{line}" + vhost("a.test", "Define SRC #{b}"), KEEP, line: 2, place: 5)
  refuses("main with a vhost app: changed after the line, in another spelling",
          "Define SRC #{a}\n#{line}" + vhost("a.test", "Define src #{b}"), KEEP, line: 2, place: 5)
  refuses("main with a vhost app: set in the vhost before the line",
          vhost("a.test", "Define SRC #{b}") + line, "RubyPassEnv: the source was set inside a <VirtualHost>, at",
          line: 6, place: 3)
end

# --- refusals ---------------------------------------------------------------

test "refusals" do
  a = fake("a")
  odd = fake("odd", "-x")
  d = "Define SRC #{a}\nDefine ODD #{odd}\n"
  in_vhost = ->(l) { d + vhost("a.test", l) }
  { "in a vhost" => [in_vhost, 5], "in the main config" => [->(l) { "#{d}#{l}\n" }, 3] }.each do |where, (put, at)|
    refuses("refusals #{where}: an undefined source", put.call("RubyPassEnv KEY NO_SUCH"),
            "RubyPassEnv: the source is not defined", line: at)
    refuses("refusals #{where}: the source as ${...}", put.call("RubyPassEnv KEY ${SRC}"),
            "RubyPassEnv: the source is not defined", line: at)
    refuses("refusals #{where}: the name as ${...}", put.call("RubyPassEnv ${ODD} SRC"),
            "RubyPassEnv: the name must be", line: at)
    refuses("refusals #{where}: a source with ':'", put.call("RubyPassEnv KEY a:b"),
            "RubyPassEnv: the source must be a name", line: at)
    refuses("refusals #{where}: three arguments", put.call("RubyPassEnv KEY SRC ${SRC}"),
            "RubyPassEnv takes 1-2 arguments, Environment variable NAME", line: at)
    refuses("refusals #{where}: no argument", put.call("RubyPassEnv"),
            "RubyPassEnv takes 1-2 arguments, Environment variable NAME", line: at)
    refuses("refusals #{where}: a name twice", put.call("RubyPassEnv KEY SRC\nRubyPassEnv KEY SRC"),
            "RubyPassEnv: the name is already set by RubyPassEnv at", line: at + 1)
  end
  refuses("refusals: a source defined after its line in a vhost",
          vhost("a.test", "RubyPassEnv KEY LATER", "Define LATER #{a}"),
          "in a <VirtualHost> the source must have its value before this line", line: 3)
  # A Define without a value: httpd's own warning once, as in 1.0.0
  ok, out, = check("Define SRC\nRubyPassEnv KEY SRC\n")
  report("refusals: a Define without a value, one AH00111",
         !ok && out.include?("the source has no value") && out.scan("AH00111").size == 1,
         "#{out.scan('AH00111').size} AH00111")
  refuses("refusals: in a Location", "#{d}<Location />\nRubyPassEnv KEY SRC\n</Location>\n",
          "RubyPassEnv not allowed in <Location> context", line: 4)
  refuses("refusals: in a vhost without an app", d + plain("a.test", "RubyPassEnv KEY SRC"), "RubyPassEnv: #{NEEDS}", line: 5)
end

# --- a running httpd --------------------------------------------------------

INFO = "<Location /server-info>\nSetHandler server-info\nRequire all granted\n</Location>\n"

test "running" do
  a = fake("a")
  b = fake("b")
  c = fake("c")
  # A DotEnv file changed between two reads, or a Define in an Include.
  supply = lambda do |v|
    DOTENV_NEW ? write("run.env", "SRC=#{v}\n") : write("run.inc", "Define SRC #{v}\n")
  end
  file = supply.call(a)
  from = DOTENV_NEW ? "DotEnv \"#{file}\"" : "Include \"#{file}\""
  lines = INFO + vhost("a.test", from, "RubyPassEnv KEY SRC") + vhost("b.test", "Define SRC #{c}", "RubyPassEnv KEY SRC")
  running("run", lines) do |r|
    seen = ->(v) { r.text.include?("mod_rb test: a.test KEY #{hash_of(v)}") }
    wait_for("answer") { r.get("a.test", "/server-info?config") }
    report("running: the value at the start", seen.call(a) && !seen.call(b))

    pages = %w[/server-info /server-info?config /server-info?mod_rb.c].map { |q| r.get("a.test", q) }
    text = pages.map(&:body).join
    shown = text.gsub(/<[^>]+>/, "").scan(/RubyPassEnv KEY SRC/).size
    report("running: mod_info shows the source name, not the value",
           pages.all? { |x| x.code == "200" } && shown >= 2 && leaks(text).empty?,
           "#{shown} lines RubyPassEnv KEY SRC#{leak_text(text)}")
    config = pages[1].body.gsub(/<[^>]+>/, "")
    report("running: mod_info's config shows no Define", !config.match?(/^\s*(\d+:)?\s*Define\b/))

    # A restart from another process: the config is read again.
    before = r.text.scan("mod_rb test: a.test KEY").size
    supply.call(b)
    r.restart
    wait_for("second read") { r.text.scan("mod_rb test: a.test KEY").size > before }
    wait_for("answer after the restart") { r.get("a.test", "/server-info?config")&.code == "200" }
    last = r.text.scan(/mod_rb test: (\S+) KEY (\S+)/).reverse.uniq(&:first).to_h
    report("running: a graceful restart takes the changed value, the other vhost keeps its own",
           last["a.test"] == hash_of(b) && last["b.test"] == hash_of(c))
    report("running: no value in the log or the output", leaks(r.text).empty?, leak_text(r.text))
  end
end

test "record" do
  # The record of who set a source starts empty at every read. Here the last
  # Define of one read is b's, and a's line, earlier in the next read, takes
  # httpd's environment. With the module kept loaded between the reads
  # (MODRB_TEST_PIN), so that only mod_rb itself can empty it, and without.
  a = fake("a")
  b = fake("b")
  one = INFO + vhost("a.test", "RubyPassEnv KEY MODRB_T_SRC") +
        vhost("b.test", "Define MODRB_T_SRC #{b}", "RubyPassEnv KEY MODRB_T_SRC")
  { "" => {}, ", the module kept loaded" => { "MODRB_TEST_PIN" => TEST_MODULE } }.each_with_index do |(how, pin), i|
    running("record#{i}", one, env: { "MODRB_T_SRC" => a }.merge(pin)) do |r|
      up = ->(what) { wait_for(what) { r.text.match?(/Configuration|Syntax error/) || r.get("a.test", "/server-info?config") } }
      good = ->(want) { r.text.scan(/mod_rb test: a.test KEY (\S+)/).flatten.uniq == [hash_of(a)] && !r.text.include?("Syntax error") && want }
      up.call("answer")
      reads = r.text.scan("mod_rb test: a.test KEY").size
      report("record: empty at the second read at startup#{how}", good.call(reads >= 2), "#{reads} reads")
      r.restart
      wait_for("read after the restart") { r.text.include?("Syntax error") || r.text.scan("mod_rb test: a.test KEY").size > reads }
      report("record: empty at a graceful restart#{how}",
             good.call(wait_for("answer after it") { r.text.include?("Syntax error") || r.get("a.test", "/server-info?config") }))
      report("record: no value in the log or the output#{how}", leaks(r.text).empty?, leak_text(r.text))
    end
  end
end

test "htaccess" do
  # AllowOverrideList lets a .htaccess file name Define and UnDefine; httpd
  # runs mod_rb's entries on the request's thread, then core refuses the line.
  a = fake("a")
  %w[define undefine none].each { |d| Dir.mkdir(File.join(DIR, d)) }
  write("define/.htaccess", "Define SRC #{a}\n")
  write("undefine/.htaccess", "UnDefine SRC\n")
  %w[define undefine none].each { |d| write("#{d}/i.txt", "ok") }
  lines = "DocumentRoot \"#{DIR}\"\n<Directory \"#{DIR}\">\nAllowOverride None\n" \
          "AllowOverrideList Define UnDefine\nRequire all granted\n</Directory>\nDefine SRC #{a}\n" +
          vhost("a.test", "RubyPassEnv KEY SRC")
  running("htaccess", lines) do |r|
    wait_for("answer") { r.get("a.test", "/none/i.txt") }
    codes = %w[define undefine none].map { |d| r.get("a.test", "/#{d}/i.txt")&.code }
    wait_for("log lines") { r.text.scan("mod_rb test: request").size >= 3 }
    used = r.text.scan(/mod_rb test: request (\S+) record (\w+)/)
    report("htaccess: Define and UnDefine are refused as in 1.0.0", codes == %w[500 500 200] &&
           r.text.scan(/(?:Un)?Define cannot occur within htaccess files/).size == 2, codes.join(" "))
    report("htaccess: and don't touch the record", used.map(&:first).uniq.size == 3 && used.all? { |_, u| u == "untouched" },
           used.uniq.map { |x| x.join(" ") }.join(", "))
    report("htaccess: no value in the log or the output", leaks(r.text).empty?, leak_text(r.text))
  end
end

# --- how long a value may be (finding 53) -----------------------------------

# Windows takes names and values of up to 32,766 UTF-16 code units; a longer one
# ended each child as it started. So there httpd -t refuses it. Characters
# outside the BMP are two units, and the units are not the bytes.
test "length" do
  max = 32_766
  long = ->(name, char, count) { fake(name).then { |v| $values[v + char * count] = name; v + char * count } }
  size = ->(v) { v.encode("UTF-16LE").bytesize / 2 }
  rest = max - fake("size").size
  fits = { "ASCII" => long.call("ascii", "x", rest), "3-byte characters" => long.call("cjk", "\u4e2d", rest),
           "surrogate pairs" => long.call("pairs", "\u{1f511}", rest / 2) }
  over = fits.to_h { |what, v| [what, "#{v}y".tap { |o| $values[o] = "#{what} + 1" }] }
  raise "sizes" unless fits.values.map(&size) == [max] * 3 && over.values.map(&size) == [max + 1] * 3

  ways = { "RubyEnv" => ->(v) { ["RubyEnv KEY #{v}"] },
           "RubyPassEnv" => ->(v) { ["Define SRC #{v}", "RubyPassEnv KEY SRC"] } }
  ways.each do |directive, lines|
    fits.each do |what, v|
      gives("length: #{directive}, #{what}, at the limit", "#{lines.call(v).join("\n")}\n", "main KEY" => v)
    end
    over.each do |what, v|
      name = "length: #{directive}, #{what}, one more"
      if WINDOWS
        refuses(name, "#{lines.call(v).join("\n")}\n", "#{directive}: the value is too long", line: lines.call(v).size)
      else
        gives(name, "#{lines.call(v).join("\n")}\n", "main KEY" => v)
      end
    end
    v = over["ASCII"]
    if WINDOWS
      refuses("length: #{directive} in a vhost, one more", vhost("a.test", *lines.call(v)),
              "#{directive}: the value is too long", line: 2 + lines.call(v).size)
    end
    gives("length: #{directive} in a vhost, at the limit", vhost("a.test", *lines.call(fits["ASCII"])),
          "a.test KEY" => fits["ASCII"])
    name = "N#{fake('name')}".ljust(max, "n")
    short = fake("short")
    line = ->(n) { directive == "RubyEnv" ? "RubyEnv #{n} #{short}\n" : "Define SRC #{short}\nRubyPassEnv #{n} SRC\n" }
    ok, out, = check(line.call(name))
    report("length: #{directive}, a name at the limit", ok, ok ? "" : out.lines.last.to_s[0, 200])
    if WINDOWS
      refuses("length: #{directive}, a name one longer", line.call("#{name}n"), "#{directive}: the name is too long",
              line: line.call("x").lines.size)
    end
  end
end

test "length, started" do
  # What passes httpd -t must start and reach the app.
  app = write("env_app.rb", "require 'digest/sha1'\n->(e) { v = ENV[e['PATH_INFO'].delete('/')].to_s\n" \
                            "[200, {}, [v.bytesize.to_s, ' ', Digest::SHA1.hexdigest(v.b)]] }\n")
  pad = ->(name, char, count) { (fake(name) + char * count).tap { |v| $values[v] = name } }
  rest = 32_766 - fake("size").size
  a = pad.call("ascii", "x", rest)
  b = pad.call("pairs", "\u{1f511}", rest / 2)
  n = "N".ljust(32_766, "n")
  lines = "RubyApp \"#{app}\"\nRubyThreads 1\nRubyEnv ONE #{a}\nDefine SRC #{b}\nRubyPassEnv TWO SRC\nRubyEnv #{n} #{a}\n" \
          "<Location />\nRubyHandler On\nRequire all granted\n</Location>\n"
  running("length", lines, mod: MODULE) do |r|
    wait_for("the app") { r.get("x.test", "/ONE")&.code == "200" }
    { "ONE" => a, "TWO" => b }.each do |name, v|
      body = r.get("x.test", "/#{name}")&.body
      report("length, started: #{name}", body == "#{v.bytesize} #{Digest::SHA1.hexdigest(v.b)}", body.to_s)
    end
    report("length, started: a name and a value at the limit", r.text.include?("environment set: 3 variables"))
    report("length, started: no value in the log", leaks(r.text).empty?, leak_text(r.text))
  end
end
finish
