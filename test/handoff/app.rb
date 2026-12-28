# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The app of test/handoff/rows.rb, which runs it as the main config's app and as
# a virtual host's. It has all that test/watch/app.rb has (plan, starts, cmd in
# MODRB_T_DIR), and writes there:
#
#   calls   one line per request it was called for: its path and query
#   gone    the class of the exception that a client's end raised in /forever
#
# /file/HOW/STATUS?PATH answers with a file: HOW is x for an X-Sendfile header,
# p for a body with to_path, c for one whose close raises.

require "digest/sha1"
require "json"

watch = File.expand_path("../watch/app.rb", __dir__)
base = eval(File.read(watch), TOPLEVEL_BINDING.dup, watch) # rubocop:disable Security/Eval
dir = ENV.fetch("MODRB_T_DIR")

each_body = Struct.new(:block) { def each(&) = block.call(&) }
file_body = Struct.new(:to_path) { def each = yield("through each\n") }
closing = Class.new(file_body) { def close = raise("told to raise in close") }
text = { "content-type" => "text/plain" }

lambda do |env|
  path, query = env.values_at("PATH_INFO", "QUERY_STRING")
  n = query.to_f
  File.write(File.join(dir, "calls"), "#{path} #{query}\n", mode: "a") unless path == "/"

  case path
  when %r{\A/echo}
    input = env["rack.input"]&.read.to_s
    vars = env.select { |k, v| v.is_a?(String) && k =~ /\A[A-Z_]+\z/ }.sort.to_h
    vars["scheme"] = env["rack.url_scheme"]
    [200, { "content-type" => "application/json" }, [JSON.generate("env" => vars, "size" => input.bytesize, "sha" => Digest::SHA1.hexdigest(input))]]
  when "/page" then [200, text, ["x" * (n - 1), "\n"]]
  when "/pieces" then [200, text, Array.new(n) { |i| "#{i}:#{'y' * 40_000}\n" }]
  when %r{\A/status/(\d+)} then [$1.to_i, $1 =~ /204|304/ ? {} : text, $1 =~ /204|304/ ? [] : ["status #{$1}\n"]]
  when "/headers"
    [200, text.merge("set-cookie" => %w[a=1 b=2], "x-lines" => "one\ntwo", "connection" => "close", "transfer-encoding" => "chunked", "content-length" => "3", "x-empty" => ""), ["with headers\n"]]
  when "/raise" then raise "told to raise"
  when "/raise-mid" then [200, text, each_body.new(->(&b) { b.call("first\n"); sleep 0.3; raise "told to raise" })]
  when "/drip" then [200, text, each_body.new(->(&b) { 3.times { |i| b.call("drop #{i}\n"); sleep n } })]
  when "/flush" then [200, text, ->(s) { s.flush; sleep n; s.write("late\n"); s.close }]
  when "/forever"
    forever = lambda do |&b|
      loop { b.call("z" * 20_000); sleep 0.01 }
    rescue StandardError => e
      File.write(File.join(dir, "gone"), "#{e.class}\n")
      raise
    end
    [200, text, each_body.new(forever)]
  when "/sendfile" then [200, text.merge("x-sendfile" => __FILE__), []]
  when "/to-path" then [200, text, file_body.new(__FILE__)]
  when %r{\A(?:/narrow)?/file/([xpc])/(\d+)\z}
    how = $1
    code = $2.to_i
    file = query.gsub(/%(\h\h)/) { $1.hex.chr }.force_encoding("UTF-8")
    head = text.merge(env["HTTP_X_PART"] ? { "content-range" => "bytes 0-9/100" } : {})
    next [code, head.merge("x-sendfile" => file, "content-length" => "0"), []] if how == "x"

    [code, head, (how == "c" ? closing : file_body).new(file)]
  when "/pid" then [200, text, [$$.to_s]]
  when "/log"
    env["rack.errors"].puts("a line of the app #{query}")
    [200, text, ["logged\n"]]
  when "/die"
    Process.kill(:KILL, $$)
    sleep
  when "/die-mid" then [200, text, each_body.new(->(&b) { b.call("first\n"); sleep 0.3; Process.kill(:KILL, $$); sleep })]
  when "/sleep"
    sleep n
    [200, text, ["slept\n"]]
  when "/stuck"
    Thread.handle_interrupt(Object => :never) { sleep n }
    [200, text, ["unstuck\n"]]
  else base.call(env)
  end
end
