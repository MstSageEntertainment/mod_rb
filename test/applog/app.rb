# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The app of test/applog/rows.rb, which runs it as the main config's app and as
# virtual hosts'. It has all that test/watch/app.rb has (plan, starts, cmd and
# /report in MODRB_T_DIR), and writes to its stdout and stderr:
#
#   /stdout, /stderr   the request body, as it is
#   /last/HOW          200 lines to each and one without an end, then the
#                      process ends: exit or kill
#   /child             a line to each from a process it starts
#   /flood             3 MB from a thread of its own
#   /late              500 KB, two seconds after the request came

require "rbconfig"

watch = File.expand_path("../watch/app.rb", __dir__)
base = eval(File.read(watch), TOPLEVEL_BINDING.dup, watch) # rubocop:disable Security/Eval

say = lambda do |io, text|
  text = text.b
  text = text.byteslice(io.syswrite(text)..) until text.empty?
end

lambda do |env|
  case env["PATH_INFO"]
  when "/stdout" then say.call($stdout, env["rack.input"].read)
  when "/stderr" then say.call($stderr, env["rack.input"].read)
  when %r{\A/last/(\w+)}
    how = $1
    [$stdout, $stderr].each { |io| say.call(io, "#{Array.new(200) { |i| "last #{i}\n" }.join}no end") }
    how == "exit" ? exit!(3) : Process.kill(:KILL, $$)
    sleep
  when "/child" then system(RbConfig.ruby, "-e", '$stdout.puts "a child"; $stderr.puts "a child"')
  when "/flood" then Thread.new { 3000.times { say.call($stdout, "flood #{'x' * 990}\n") } }
  when "/late"
    sleep 2
    say.call($stdout, "late #{'x' * 95}\n" * 5000)
  else next base.call(env)
  end
  [200, { "content-type" => "text/plain" }, [$$.to_s]]
end
