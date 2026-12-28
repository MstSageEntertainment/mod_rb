# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Per-vhost apps, finding 5b: a RubyApp in a <VirtualHost>. Which directives it
# takes there, what it gets from the main config, what is refused, and that
# it answers itself, never the main config's app (more in test/handoff). What a
# RubyPassEnv line gets is in pass_env.rb. Arguments: harness.rb.

require_relative "harness"

NEEDS = "in a <VirtualHost> it needs a RubyApp in the same <VirtualHost>"
%w[one two tmp1 tmp2 work].each { |d| Dir.mkdir(File.join(DIR, d)) }
RU = File.join(DIR, "one", "config.ru")
RB = File.join(DIR, "two", "app.rb")

# {"main" or the vhost's name => its settings, or "main" for a vhost that uses
# the main config's app}
def settings(out)
  out.scan(/mod_rb test cfg: (\S+) (.*?)\r?$/).to_h
end

# The lines must pass, and each server must have the settings given (a part
# of its line, or a list of parts).
def sets(name, lines, want)
  ok, out, = check(lines)
  got = settings(out)
  wrong = want.reject { |host, parts| Array(parts).all? { |p| " #{got[host]} ".include?(" #{p} ") } }
  text = wrong.map { |host, _| "#{host}: #{got[host] || 'nothing'}" }
  text << out.lines.last(2).join(" ").strip[0, 250] unless ok
  report(name, ok && wrong.empty?, text.join("; "))
end

def app(path = RB)
  "RubyApp \"#{path}\""
end

# --- where the directives may stand -----------------------------------------

LINES = {
  "RubyEnv" => "RubyEnv PLAIN plain", "RubyPassEnv" => "RubyPassEnv KEY PATH", "RubyAppDir" => "RubyAppDir work",
  "RubyThreads" => "RubyThreads 2", "RubyTempDir" => "RubyTempDir tmp1",
  "RubyAppAbort" => "RubyAppAbort ignore", "RubyOutputLevel" => "RubyOutputLevel info"
}.freeze

test "context" do
  LINES.each do |name, line|
    refuses("context: #{name} in a vhost without RubyApp", "#{app}\n#{plain("a.test", line)}", "#{name}: #{NEEDS}", line: 4)
  end
  sets("context: all of them in a vhost with one, before and after it",
       plain("a.test", *LINES.values.first(4), app, *LINES.values.drop(4)), "a.test" => "own")
  sets("context: a RubyApp in <IfModule> counts",
       plain("a.test", "RubyThreads 2", "<IfModule rb_module>", app, "</IfModule>"), "a.test" => %w[own threads=2])
  refuses("context: another vhost's RubyApp doesn't", plain("b.test", app) + plain("a.test", "RubyThreads 2"),
          "RubyThreads: #{NEEDS}", line: 7)
  %w[RubyStdout RubyStderr].each do |name|
    refuses("context: #{name} in a vhost, RubyApp or not", plain("a.test", app, "#{name} inherit"),
            "#{name} cannot occur within <VirtualHost> section", line: 4)
  end
  refuses("context: RubyApp in a vhost's Location",
          plain("a.test", "<Location />", app, "</Location>"), "RubyApp not allowed in <Location> context", line: 4)
  sets("context: the location directives need no RubyApp",
       "#{app}\n" + plain("a.test", "<Location />", "RubyHandler On", "RubyTimeout 5", "RubyIdleTimeout 5",
                          "RubyInputMemory 1", "RubySendfileRoot work", "</Location>"), "a.test" => "main")
end

test "values" do
  refuses("values: RubyThreads 0 in a vhost", plain("a.test", app, "RubyThreads 0"), "RubyThreads: expected", line: 4)
  refuses("values: RubyAppDir twice in one vhost", plain("a.test", app, "RubyAppDir one", "RubyAppDir two"),
          "RubyAppDir: already set at", line: 5, place: 4)
  refuses("values: RubyTempDir twice in one vhost", plain("a.test", app, "RubyTempDir tmp1", "RubyTempDir tmp2"),
          "RubyTempDir: already set", line: 5)
  refuses("values: RubyAppDir that isn't there", plain("a.test", app, "RubyAppDir nope"), "does not exist", line: 4)
  refuses("values: a variable twice in one vhost", plain("a.test", app, "RubyEnv KEY x", "RubyPassEnv KEY PATH"),
          "RubyPassEnv: the name is already set by RubyEnv at", line: 5, place: 4)
  sets("values: a relative RubyApp, and config.ru mode", plain("a.test", "RubyApp one/config.ru"),
       "a.test" => ["own", "app=#{RU}", "kind=1"])
end

# --- what a vhost's app gets from the main config ----------------------------

test "merge" do
  a = fake("a")
  main = "#{app}\nRubyThreads 7\nRubyTempDir tmp1\nRubyAppAbort ignore\nRubyOutputLevel info\nRubyAppDir work\n" \
         "RubyStdout inherit\nRubyStderr inherit\nRubyEnv ONLY_MAIN #{a}\n"
  _, out, vars = check(main + plain("a.test", app(RU)))
  got = settings(out)["a.test"].to_s
  report("merge: threads, temp directory, abort and level come from the main config",
         got.include?("threads=7 ") && got.include?("temp=#{DIR}/tmp1 ") && got.include?("abort=1 ") &&
         got.include?("level=6 "), got)
  report("merge: the environment, directory and streams don't",
         vars.keys == ["main ONLY_MAIN"] && got.include?("dir=#{DIR}/one ") && got.include?("streams=0,0"),
         "#{got}; variables #{vars.keys.inspect}#{leak_text(out)}")
  sets("merge: a vhost's own values win, back to a default too",
       main + plain("a.test", app(RU), "RubyThreads 2", "RubyTempDir tmp2", "RubyAppAbort restart",
                    "RubyOutputLevel notice", "RubyAppDir two"),
       "a.test" => ["threads=2", "temp=#{DIR}/tmp2", "abort=0", "level=5", "dir=#{DIR}/two"],
       "main" => ["threads=7", "temp=#{DIR}/tmp1", "abort=1", "level=6", "dir=#{DIR}/work"])
  sets("merge: main lines after the vhost count as well", plain("a.test", app) + "RubyThreads 9\n", "a.test" => "threads=9")
  sets("merge: no main app needed", plain("a.test", app(RU)),
       "a.test" => ["own", "app=#{RU}", "threads=0", "temp=-", "abort=0", "level=-"], "main" => "app=-")
  sets("merge: two vhosts with the same app each have their own",
       plain("a.test", app, "RubyThreads 2") + plain("b.test", app, "RubyThreads 3"),
       "a.test" => %w[own threads=2], "b.test" => %w[own threads=3])
  sets("merge: a vhost without RubyApp uses the main config's",
       main + plain("a.test", "<Location />", "RubyHandler On", "</Location>") + plain("b.test"),
       "a.test" => "main", "b.test" => "main")
  b = fake("b")
  gives("merge: one name set in the main config and in a vhost",
        "RubyEnv KEY #{a}\n" + vhost("a.test", "RubyEnv KEY #{b}"), "main KEY" => a, "a.test KEY" => b)
end

# --- a running httpd: a vhost's app, the main app for the others --------------

test "serving" do
  handler = "<Location />\nRubyHandler On\nRequire all granted\n</Location>\n"
  secret = fake("secret")
  own = write("own.rb", %(->(e) { [200, { "content-type" => "text/plain" }, ["own app of \#{e["SERVER_NAME"]}"]] }\n))
  lines = "RubyApp \"#{APP}\"\n#{handler}" + plain("main.test") +
          plain("a.test", app(own), "Define SRC #{secret}", "RubyPassEnv KEY SRC") + plain("b.test", app(own), handler.chomp) +
          plain("off.test", app, "<Location />", "RubyHandler Off", "</Location>")
  running("serving", lines, mod: MODULE) do |r|
    wait_for("the main app") { r.get("main.test", "/")&.body == "server app" }
    ask = ->(host) { x = r.get(host, "/x"); [x&.code, x&.body.to_s.include?("server app")] }
    answers = ->(host) { r.get(host, "/x")&.body == "own app of #{host}" }
    report("serving: a vhost without RubyApp gets the main app", ask.call("main.test") == ["200", true])
    got = %w[a.test b.test].to_h { |h| [h, Array.new(5) { answers.call(h) }.uniq] }
    report("serving: a vhost's app answers, never the main app", got.values.all?([true]), got.inspect)
    report("serving: with RubyHandler Off httpd serves it", ask.call("off.test") == ["404", false], ask.call("off.test").inspect)
    want = { "a.test" => 1, "b.test" => 1, "off.test" => 1 }
    # It has its process (test/supervisor tests that)
    yet = /runs in a process of its own \(watcher pid \d+\)/
    said = r.text.scan(/\[rb:notice\].*RubyApp in the <VirtualHost> (\S+) \(\S*serving\.conf:\d+\) #{yet}/).flatten.tally
    report("serving: one line for each at startup", said == want, said.inspect)
    r.restart
    wait_for("the restart's lines") { r.text.scan(yet).size >= 6 }
    wait_for("the main app again") { r.get("main.test", "/")&.body == "server app" }
    said = r.text.scan(/<VirtualHost> (\S+) \(\S*serving\.conf:\d+\) #{yet}/).flatten.tally
    report("serving: and one more at a graceful restart", said == want.transform_values { 2 }, said.inspect)
    report("serving: it still answers after it", answers.call("a.test"))
    report("serving: no value in the log or the output", leaks(r.text).empty?, leak_text(r.text))
  end
end

finish
