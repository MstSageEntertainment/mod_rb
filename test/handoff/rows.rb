# frozen_string_literal: true
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The tests of src/app_conn.c (per-vhost apps, finding 7), on Windows and Linux:
# a real httpd passes requests to the real modrb_host of a virtual host's app.
# Arguments: harness.rb's. The app is app.rb here, which is also the main
# config's app, so that the two ways to an app can be compared. On Linux
# test/supervisor/linux-supervisor.sh --rows handoff builds and runs it.
#
# A process that says nothing is one that was suspended; a request in the
# listener's backlog is one that was sent while the process was suspended.

require "digest/sha1"
require "json"
require "socket"
require_relative "../supervisor/site"

HANDOFF_RB = File.join(__dir__, "app.rb")
Win32.fn("NtSuspendProcess", [Win32::Q], dll: "ntdll") if WINDOWS
Win32.fn("NtResumeProcess", [Win32::Q], dll: "ntdll") if WINDOWS

def suspend(pid) = WINDOWS ? Win32.opened(pid) { |h| Win32.NtSuspendProcess(h) } : Process.kill(:STOP, pid)
def resume(pid) = WINDOWS ? Win32.opened(pid) { |h| Win32.NtResumeProcess(h) } : Process.kill(:CONT, pid)
def kill(pid) = Process.kill(:KILL, pid)

class App
  # What it was called for; asks: for this path.
  def calls(path = nil) = read("calls").map(&:split).select { |p, _| path.nil? || p == path }
end

def app(name = "a.test", **kw) = App.new(name, file: HANDOFF_RB, **kw)
def timeout(secs, at = "/") = "<Location #{at}>\nRubyTimeout #{secs}\n</Location>"

$main_app = app("main.test")
MAIN_TOO = "RubyApp \"#{HANDOFF_RB}\"\nRubyEnv MODRB_T_DIR \"#{$main_app.dir}\"\nRubyThreads 4\n<Location />\nRequire all granted\nRubyHandler On\n</Location>\n"

# --- a client -------------------------------------------------------------------

# Over a plain socket: Net::HTTP asks again when a connection breaks.
# complete: the body came to its end; head_at, body_at, secs: when its headers,
# its first body byte and its end came.
Answer = Struct.new(:code, :headers, :body, :complete, :head_at, :body_at, :secs) do
  def [](name) = headers.select { |k, _| k == name }.map(&:last)
  # What a client can compare; how a long body is framed depends on timing
  def same = [code, headers.reject { |k, _| %w[date content-length transfer-encoding connection keep-alive].include?(k) }.sort, body, complete]
  def to_s = "#{code || 'nothing'} after #{secs.round(1)} s, #{body.to_s.bytesize} bytes#{' (cut off)' unless complete}"
end

def unchunk(raw)
  out = +"".b
  while (m = raw.match(/\A(\h+)[^\r\n]*\r\n/))
    n = m[1].hex
    return [out, true] if n.zero?

    rest = raw.byteslice(m[0].bytesize..)
    out << rest.byteslice(0, n)
    raw = rest.byteslice(n + 2..) or break
  end
  [out, false]
end

def ask(site, host, path, method: "GET", body: nil, headers: {}, chunked: false, stop_at: nil)
  t = now
  raw = +"".b
  head_at = body_at = nil
  io = TCPSocket.new("127.0.0.1", site.r.port)
  begin
    head = { "Host" => host, "Connection" => "close" }.merge(headers)
    head[chunked ? "Transfer-Encoding" : "Content-Length"] = chunked ? "chunked" : body.bytesize if body
    begin
      io.write("#{method} #{path} HTTP/1.1\r\n#{head.map { |k, v| "#{k}: #{v}\r\n" }.join}\r\n")
      if body && chunked
        body.b.scan(/.{1,7000}/mn) { |c| io.write("#{c.bytesize.to_s(16)}\r\n#{c}\r\n") }
        io.write("0\r\n\r\n")
      elsif body
        io.write(body)
      end
    rescue SystemCallError
      nil # answered before it had the body
    end
    loop do
      raw << io.readpartial(65_536)
      at = raw.index("\r\n\r\n") if head_at.nil? || body_at.nil?
      head_at ||= now - t if at
      body_at ||= now - t if at && raw.bytesize > at + 4
      break if stop_at && raw.bytesize >= stop_at
    end
  rescue EOFError, SystemCallError
    nil
  ensure
    io.close
  end
  top, rest = raw.split("\r\n\r\n", 2)
  list = top.to_s.lines(chomp: true).drop(1).map { |l| k, v = l.split(":", 2); [k.downcase, v.to_s.strip] }
  known = list.to_h
  rest = rest.to_s
  rest, complete = unchunk(rest) if known["transfer-encoding"] == "chunked"
  complete = known["content-length"].nil? || method == "HEAD" || rest.bytesize == known["content-length"].to_i if complete.nil?
  Answer.new(top.to_s[/\AHTTP\S+ (\d+)/, 1], list, rest, complete, head_at, body_at, now - t)
rescue Errno::ECONNREFUSED # httpd doesn't listen yet
  Answer.new(nil, [], "", false, nil, nil, now - t)
end

def later(...) = Thread.new { ask(...) }

# The site, once both apps answer.
def both(vhosts, main: MAIN_TOO, **kw)
  site(vhosts, main: main, **kw) do |s|
    up = within(60) { ask(s, "main.test", "/").code == "200" }
    report("the main app answers", false) unless up
    yield s if up
  end
end

def answers?(site, app, limit = 40) = !!within(limit) { ask(site, app.name, "/").code == "200" }

# --- the same as the main config's app --------------------------------------------

test "same" do
  a = app
  more = "LogLevel info rb:trace8\nErrorLog \"#{DIR}/a.log\""
  secret = fake("secret")
  both(a.vhost(more, "Define SRC #{secret}", "RubyPassEnv KEY SRC", "<Location /echo/small>", "RubyInputMemory 1000", "</Location>")) do |s|
    pair = ->(path, **kw) { [ask(s, "main.test", path, **kw), ask(s, a.name, path, **kw)] }
    same = lambda do |name, path, code: "200", **kw|
      main, own = pair.call(path, **kw)
      report("same: #{name}", main.same == own.same && own.code == code, "#{main} | #{own}")
    end
    own = ask(s, a.name, "/")
    report("same: a virtual host's app answers", own.code == "200" && own.body == "hi", own.to_s)

    main, own = %w[main.test a.test].map { |h| x = ask(s, h, "/echo/a%20b?x=%26&y", headers: { "X-One" => "1", "Cookie" => "c=d", "Content-Type" => "a/b", "Host" => "same.test" }.merge("Host" => h)); JSON.parse(x.body) }
    diff = main["env"].reject { |k, v| own["env"][k] == v }.keys + (own["env"].keys - main["env"].keys)
    report("same: every variable of the Rack env, but the host's name and the client's port", (diff - %w[HTTP_HOST SERVER_NAME REMOTE_PORT]).empty? && own["env"].values_at("SERVER_NAME", "PATH_INFO", "QUERY_STRING") == ["a.test", "/echo/a%20b", "x=%26&y"], diff.inspect)
    { "a small body" => 500, "one of a few frames" => 200_000, "a large, spooled one" => 5_000_000 }.each do |what, size|
      body = Random.new(size).bytes(size)
      got = [false, true].map { |c| ask(s, a.name, "/echo", method: "POST", body: body, chunked: c) }.map { |x| JSON.parse(x.body) rescue {} }
      report("same: #{what} arrives, with a length and chunked", got.all? { |j| j.values_at("size", "sha") == [size, Digest::SHA1.hexdigest(body)] }, got.map { |j| j["size"] }.inspect)
    end
    own = ask(s, a.name, "/echo/small", method: "POST", body: "b" * 100_000)
    report("same: one over its location's RubyInputMemory", (JSON.parse(own.body)["size"] rescue nil) == 100_000, own.to_s)
    { "a page" => "/page?100", "a page of 1 MB" => "/page?1000000", "a body in 60 pieces" => "/pieces?60", "headers" => "/headers" }.each { |n, path| same.call(n, path) }
    own = ask(s, a.name, "/page?100")
    report("same: a page has a Content-Length", own["content-length"] == ["100"] && own["transfer-encoding"].empty?, own.headers.inspect)
    own = ask(s, a.name, "/headers")
    report("same: two cookies, lines as headers of their own, httpd's own framing", own["set-cookie"] == %w[a=1 b=2] && own["x-lines"] == %w[one two] && own["content-length"] == ["13"], own.headers.inspect)
    same.call("HEAD", "/page?100", method: "HEAD")
    same.call("a Range of an app's body is not served", "/page?100", headers: { "Range" => "bytes=0-9" })
    %w[201 204 304 404 503].each { |code| same.call("the app's own #{code}", "/status/#{code}", code: code) }
    same.call("an exception: 500", "/raise", code: "500")
    same.call("X-Sendfile without a root: 500", "/sendfile", code: "500")
    same.call("to_path without a root: through each", "/to-path")
    main, own = pair.call("/raise-mid")
    report("same: an exception after the start: cut off", [main, own].all? { |x| x.code == "200" && x.body == "first\n" && !x.complete }, "#{main} | #{own}")
    own = ask(s, a.name, "/drip?0.5")
    report("same: a slow body as it comes", own.body == "drop 0\ndrop 1\ndrop 2\n" && own.complete && own.body_at < 0.45 && own.secs > 1.3, "first byte after #{own.body_at&.round(2)} s, #{own}")
    own = ask(s, a.name, "/flush?1")
    report("same: a flush sends the headers", own.body == "late\n" && own.head_at < 0.7 && own.body_at > 0.9, "headers after #{own.head_at&.round(2)} s, body after #{own.body_at&.round(2)} s")
    ask(s, a.name, "/log?1234")
    line = File.read("#{DIR}/a.log").lines.grep(/a line of the app 1234/)
    report("same: the app's lines about a request are in its virtual host's log, once", line.size == 1 && line[0].include?("client 127.0.0.1") && !s.log.include?("a line of the app"), line.first.to_s.strip[0, 200])

    # Many at once, each with its own body
    good = Array.new(8) { |t| Thread.new { Array.new(40) { |i| b = "#{t}-#{i}-" * 300; j = JSON.parse(ask(s, a.name, "/echo?#{t}.#{i}", method: "POST", body: b).body) rescue {}; j["sha"] == Digest::SHA1.hexdigest(b) && j["env"]["QUERY_STRING"] == "#{t}.#{i}" }.count(true) } }.sum(&:value)
    report("same: 320 requests, eight at a time: each its own answer", good == 320, good.to_s)

    view = s.view(a)
    raw = [view.token].pack("H*")
    logs = [s.log, File.binread("#{DIR}/a.log")]
    hit = [view.token, raw, secret].any? { |v| logs.any? { |l| l.b.include?(v.b) } }
    report("secrets: no token and no value in the logs, at trace8", !hit && view.token.size == 64)
  end
end

test "large-request" do
  a = app
  limits = "LimitRequestFieldSize 400000\n"
  both(a.vhost, main: limits + MAIN_TOO) do |s|
    answers?(s, a)
    big = (1..3).to_h { |i| ["X-Big-#{i}", "h" * 390_000] }
    x = ask(s, a.name, "/echo", headers: big)
    report("large-request: headers over 1 MiB: 500, one line, the app isn't asked", x.code == "500" && a.calls.empty? && s.lines(a, /over 1 MiB/).size == 1, x.to_s)
    x = ask(s, a.name, "/echo", headers: big.first(2).to_h)
    report("large-request: 780 KB of them arrive", x.code == "200" && a.calls.size == 1, x.to_s)
  end
end

test "gone" do
  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    ask(s, a.name, "/forever", stop_at: 300_000)
    said = within(8) { !a.read("gone").empty? }
    report("gone: a client that has gone: the app's next write raises", said && a.read("gone") == ["IOError"], a.read("gone").inspect)
  end
end

# --- files -----------------------------------------------------------------------

ROOT = File.join(DIR, "root")
OTHER = File.join(DIR, "other")
[ROOT, File.join(ROOT, "sub"), OTHER].each { |d| Dir.mkdir(d) }
FILES = { "a.txt" => "0123456789" * 100, "empty.txt" => "", "sub/b.txt" => "in sub\n", "gr\u00fc\u00dfe.txt" => "umlauts\n",
          "big.bin" => Random.new(7).bytes(20_000_000) }.freeze
FILES.each { |n, text| File.binwrite(File.join(ROOT, n), text) }
File.binwrite(File.join(OTHER, "o.txt"), "outside\n")
if WINDOWS
  system("cmd", "/c", "mklink", "/J", File.join(ROOT, "link").tr("/", "\\"), OTHER.tr("/", "\\"), out: File::NULL)
else
  File.symlink(OTHER, File.join(ROOT, "link"))
end

def roots(*dirs, at: "/") = "<Location #{at}>\n#{dirs.map { |d| "RubySendfileRoot \"#{d}\"" }.join("\n")}\n</Location>"
def file_path(how, path, code = 200, at: "") = "#{at}/file/#{how}/#{code}?#{path.b.gsub(/[^A-Za-z0-9\/._:-]/n) { |c| format("%%%02X", c.ord) }}"

# All of an answer that must be the same from both; a multipart boundary is
# httpd's own choice each time.
def exact(x)
  mark = x["content-type"].first.to_s[/boundary=(\S+)/, 1]
  cut = ->(s) { mark ? s.gsub(mark, "MARK") : s }
  [x.code, x.headers.reject { |k, _| k == "date" }.map { |k, v| [k, cut.(v)] }.sort, cut.(x.body), x.complete]
end

# The lines about files that came since: level, system error and text.
def file_lines(log, from)
  File.binread(log).byteslice(from..).force_encoding("UTF-8").lines(chomp: true).grep(/X-Sendfile |to_path /)
      .map { |l| [l[/\[rb:(\w+)\]/, 1], l[/\] (\(.*?\).*?): \[client/, 1], l[/mod_rb: .*/]] }
end

test "files" do
  a = app
  both(a.vhost("LogLevel warn rb:debug", "ErrorLog \"#{DIR}/f.log\"", roots(ROOT), roots(File.join(ROOT, "sub"), at: "/narrow")),
       main: "LogLevel warn rb:debug\n#{MAIN_TOO}#{roots(ROOT)}\n#{roots(File.join(ROOT, "sub"), at: "/narrow")}\n") do |s|
    answers?(s, a)
    logs = [s.r.files.last, "#{DIR}/f.log"]
    # The same answer and the same lines; want: the code, body: its text
    same = lambda do |name, path, want, body: nil, line: nil, **kw|
      from = logs.map { |l| File.size(l) }
      got = [s.r && ask(s, "main.test", path, **kw), ask(s, a.name, path, **kw)]
      lines = logs.zip(from).map { |l, at| file_lines(l, at) }
      ok = exact(got[0]) == exact(got[1]) && got[1].code == want.to_s && (body.nil? || got[1].body == body.b) &&
           got[1]["x-sendfile"].empty? && lines[0] == lines[1] && (line ? lines[1].size == 1 && lines[1][0].join(" ").match?(line) : lines[1].empty?)
      report("files: #{name}", ok, "#{got.join(" | ")}; #{lines.uniq.inspect[0, 260]}")
      got[1]
    end
    at = ->(n) { File.join(ROOT, n) }
    { "x" => "X-Sendfile", "p" => "to_path" }.each do |how, what|
      x = same.("#{what}: a file", file_path(how, at["a.txt"]), 200, body: FILES["a.txt"])
      report("files: #{what}: with the file's length, not the app's", x["content-length"] == ["1000"] && x["transfer-encoding"].empty?, x.headers.inspect)
      same.("#{what}: an empty one", file_path(how, at["empty.txt"]), 200, body: "")
      same.("#{what}: a name in UTF-8", file_path(how, at["gr\u00fc\u00dfe.txt"]), 200, body: "umlauts\n")
      same.("#{what}: 20 MB", file_path(how, at["big.bin"]), 200, body: FILES["big.bin"])
      same.("#{what}: HEAD", file_path(how, at["a.txt"]), 200, method: "HEAD", body: "")
      x = same.("#{what}: a Range", file_path(how, at["a.txt"]), 206, headers: { "Range" => "bytes=5-14" }, body: "5678901234")
      report("files: #{what}: its Content-Range", x["content-range"] == ["bytes 5-14/1000"], x["content-range"].inspect)
      same.("#{what}: the last bytes of 20 MB", file_path(how, at["big.bin"]), 206, headers: { "Range" => "bytes=-100000" }, body: FILES["big.bin"][-100_000..])
      same.("#{what}: two ranges", file_path(how, at["a.txt"]), 206, headers: { "Range" => "bytes=0-1,500-503" })
      same.("#{what}: a Range past the end", file_path(how, at["a.txt"]), 416, headers: { "Range" => "bytes=5000-" })
      same.("#{what}: in a narrowed location, its root", file_path(how, at["sub/b.txt"], at: "/narrow"), 200, body: "in sub\n")
    end
    same.("X-Sendfile: in a narrowed location, the outer root: 500", file_path("x", at["a.txt"], at: "/narrow"), 500, line: /outside/)
    same.("X-Sendfile with status 404: the file, with it", file_path("x", at["a.txt"], 404), 404, body: FILES["a.txt"])
    same.("X-Sendfile with status 204: no body", file_path("x", at["a.txt"], 204), 204, body: "")
    { "a missing file" => [at["none.txt"], 404, /info .*does not exist|info .*no such/i], "a directory" => [at["sub"], 500, /err/],
      "outside the root" => [File.join(OTHER, "o.txt"), 500, /outside/], "out with .." => [at["../other/o.txt"], 500, /outside/],
      "through a link" => [at["link/o.txt"], 500, /outside/], "a relative path" => ["root/a.txt", 500, /not an absolute/] }.each do |what, (path, code, line)|
      same.("X-Sendfile: #{what}: #{code}", file_path("x", path), code, line: line)
      same.("to_path: #{what}: through each", file_path("p", path), 200, body: "through each\n", line: /debug .*through each/)
    end
    same.("X-Sendfile with status 206: 500", file_path("x", at["a.txt"], 206), 500, line: /status 206/)
    same.("X-Sendfile with a Content-Range: 500", file_path("x", at["a.txt"]), 500, headers: { "X-Part" => "1" }, line: /Content-Range/)
    same.("to_path with a Content-Range: through each", file_path("p", at["a.txt"]), 200, headers: { "X-Part" => "1" }, body: "through each\n")
    same.("to_path with status 404: through each", file_path("p", at["a.txt"], 404), 404, body: "through each\n")
    same.("to_path with a NUL: through each", file_path("p", "#{at["a.txt"]}\0.png"), 200, body: "through each\n")
    same.("X-Sendfile with a line end in it: only what is before it", file_path("x", "#{at["a.txt"]}\nx-other: 1"), 200, body: FILES["a.txt"])
    main, own = %w[main.test a.test].map { |h| ask(s, h, file_path("c", at["a.txt"])) }
    report("files: a body whose close raises", exact(main) == exact(own), "#{main} | #{own}")
    good = Array.new(6) { |t| Thread.new { Array.new(30) { |i| n = (t + i).even? ? "a.txt" : "sub/b.txt"; ask(s, a.name, file_path(i % 3 == 0 ? "p" : "x", at[n])).body == FILES[n] }.count(true) } }.sum(&:value)
    report("files: 180 at once, six at a time: each its own", good == 180, good.to_s)
  end
end

# A list from outside the virtual host is not its app's.
test "roots" do
  a = app
  b = app("b.test")
  path = File.join(ROOT, "a.txt")
  out = File.join(OTHER, "o.txt")
  both(a.vhost("ErrorLog \"#{DIR}/r.log\"", roots(OTHER, at: "/file/x/200")) + b.vhost, main: "#{MAIN_TOO}#{roots(ROOT)}\n#{roots(ROOT, at: "/file/x/201")}\n") do |s|
    [a, b].each { |x| answers?(s, x) }
    x = ask(s, "main.test", file_path("x", path))
    report("roots: the main config's app has the main config's root, also in a virtual host without an app", x.code == "200" && x.body == FILES["a.txt"], x.to_s)
    x = ask(s, b.name, file_path("x", path))
    report("roots: a virtual host's app doesn't: X-Sendfile 500", x.code == "500", x.to_s)
    line = s.log.lines.grep(/X-Sendfile .*no RubySendfileRoot for this location/)
    report("roots: with the line for a location without one", line.size == 1, line.first.to_s.strip[0, 220])
    x = ask(s, b.name, file_path("p", path))
    report("roots: to_path goes through each", x.code == "200" && x.body == "through each\n", x.to_s)
    x = ask(s, a.name, file_path("x", out))
    report("roots: one set in its virtual host is its own", x.code == "200" && x.body == "outside\n", x.to_s)
    x = ask(s, a.name, file_path("x", path))
    report("roots: and replaces the main config's", x.code == "500", x.to_s)
    x = ask(s, a.name, file_path("x", path, 201))
    report("roots: a location of the main config's with its root: none for the app", x.code == "500", x.to_s)
  end
end

# --- a graceful restart -------------------------------------------------------------

test "restart" do
  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    old = a.host
    stream = later(s, a.name, "/drip?4") # three pieces, 12 s
    sleep 1
    s.r.restart
    seen = []
    fresh = within(10) do
      x = ask(s, a.name, "/pid")
      seen << (x.code == "200" ? x.body.to_i : x.code)
      seen.last.is_a?(Integer) && seen.last != old
    end
    during = stream.alive?
    more = Array.new(5) { ask(s, a.name, "/pid").body.to_i }
    report("restart: while a stream runs, new requests get the new process", fresh && during && more.uniq == [a.host] && a.host != old && a.starts.size == 2, "#{seen.tally} then #{more.tally}, old #{old}")
    report("restart: none of them failed", seen.all?(Integer), seen.tally.inspect)
    report("restart: the old process is still there for the stream", alive?(old) && stream.alive?)
    x = stream.value
    report("restart: the stream arrives whole", x.code == "200" && x.complete && x.body == "drop 0\ndrop 1\ndrop 2\n" && x.secs > 11, x.to_s)
    report("restart: then the old process ends", within(25) { !alive?(old) } && ask(s, a.name, "/pid").body.to_i == a.host)
  end
end

# --- nothing was sent: 503 ------------------------------------------------------------

test "not-sent" do
  a = app(plan: ["raise"] * 20)
  both(a.vhost("RubyEnv MODRB_WATCH_TEST_DELAYS 100"), mod: programs("fast", watch: "modrb_watch_test")) do |s|
    s.failed?(a)
    got = Array.new(5) { ask(s, a.name, "/echo", method: "POST", body: "b" * 500_000) }
    report("not-sent: the app has failed: 503 at once", got.all? { |x| x.code == "503" && x.secs < 2 }, got.last.to_s)
    said = s.lines(a, /refused \d+ request/)
    # In each httpd child, that is; prefork has several
    report("not-sent: one line for all of them", said.map { |l| l[/pid \d+/] }.uniq.size == said.size && !said.empty? && (said.size == 1 || MPM == "prefork") && said.all?(/it has failed/), said.map(&:strip).join(" | ")[0, 300])
  end

  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    kill(a.host) # the first time it is started again at once
    within(20) { a.starts.size == 2 } && answers?(s, a)
    kill(a.host)
    within(5) { s.state(a) == WAITING }
    x = ask(s, a.name, "/echo")
    report("not-sent: the app waits for a retry: 503 at once", x.code == "503" && x.secs < 2 && s.state(a) == WAITING && a.calls.empty? && s.lines(a, /refused 1 .*after a delay/).size == 1, x.to_s)
    report("not-sent: and after it the app answers again", answers?(s, a, 30))
  end

  a = app(plan: ["sleep 5"])
  both(a.vhost(timeout(1, "/echo/short"))) do |s|
    long = later(s, a.name, "/echo/long")
    short = ask(s, a.name, "/echo/short")
    report("not-sent: still loading when RubyTimeout is over: 503", short.code == "503" && short.secs.between?(0.9, 2.5), short.to_s)
    x = long.value
    report("not-sent: with time enough it waits for the app and is answered", x.code == "200" && x.secs > 1, x.to_s)
    report("not-sent: the app got only that one", a.calls.map(&:first) == ["/echo/long"], a.calls.inspect)
  end

  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    kill(s.watcher(a))
    unless WINDOWS # there httpd's parent starts another one, the first time at once
      within(20) { a.starts.size == 2 } && answers?(s, a)
      kill(s.watcher(a))
      within(5) { s.state(a) == WAITING }
    end
    sleep 0.5
    got = Array.new(4) { ask(s, a.name, "/echo") }
    report("not-sent: its watcher is dead: 503 at once", got.all? { |x| x.code == "503" && x.secs < 2 } && a.calls.empty?, got.last.to_s)
    report("not-sent: a dead watcher is said once", s.lines(a, /rb:crit.*its watcher has ended/).size == 1, s.lines(a, /watcher/).last.to_s.strip[0, 250]) if WINDOWS
  end
end

# --- something was sent: 502, 504, or the app process's own 503 --------------------------

def lost(site, app, what) = site.lines(app, /#{what}.*answered 50\d/).size

# A request that is in the backlog of a suspended process, then the block.
def in_backlog(site, app, path = "/echo/one")
  suspend(app.host)
  t = later(site, app.name, path)
  sleep 0.7
  yield
  t.value
end

test "sent" do
  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    x = ask(s, a.name, "/die")
    report("sent: the process dies before its answer: 502, asked once", x.code == "502" && a.calls("/die").size == 1 && lost(s, a, "before it answered") == 1, x.to_s)
    report("sent: the next request gets the next process", answers?(s, a) && a.starts.size == 2 && a.calls("/die").size == 1)
    x = ask(s, a.name, "/die-mid")
    report("sent: the process dies after the start: cut off", x.code == "200" && x.body == "first\n" && !x.complete && a.calls("/die-mid").size == 1, x.to_s)
  end

  # Not yet accepted when the process dies: the next one gets it, for the first time
  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    x = in_backlog(s, a) { kill(a.host) }
    report("sent: not accepted yet when the process dies: the next one answers it, asked once", x.code == "200" && a.calls.size == 1 && a.starts.size == 2, x.to_s)
  end

  a = app(plan: ["ok", "raise"])
  both(a.vhost) do |s|
    answers?(s, a)
    x = in_backlog(s, a) { kill(a.host) }
    report("sent: then the app waits for a retry: 502, not asked", x.code == "502" && x.secs < 12 && a.calls.empty? && lost(s, a, "after a delay") == 1, x.to_s)
  end

  # Five failures, then the one too many; 600 s are 30 here
  a = app(plan: ["raise"] * 5)
  both(a.vhost("RubyEnv MODRB_WATCH_TEST_DELAYS 20", "RubyThreads 1"), mod: programs("fast", watch: "modrb_watch_test")) do |s|
    within(60) { a.starts.size == 6 && s.state(a) == READY }
    x = in_backlog(s, a) { kill(a.host) }
    report("sent: then the app has failed: 502, not asked", x.code == "502" && x.secs < 5 && a.calls.empty? && lost(s, a, "it has failed") == 1, "#{x}, #{a.starts.size} starts")
  end

  a = app
  both(a.vhost) do |s|
    answers?(s, a)
    unless WINDOWS
      kill(s.watcher(a))
      within(20) { a.starts.size == 2 } && answers?(s, a)
    end
    x = in_backlog(s, a) { kill(s.watcher(a)) }
    report("sent: then its watcher is dead: 502, not asked", x.code == "502" && x.secs < 6 && a.calls.empty? && lost(s, a, WINDOWS ? "watcher has ended" : "after a delay") == 1, x.to_s)
  end

  a = app
  both(a.vhost(timeout(1), timeout(0, "/stuck/"), "RubyThreads 1")) do |s|
    answers?(s, a)
    suspend(a.host)
    x = ask(s, a.name, "/echo/silent")
    report("sent: no answer 5 s after RubyTimeout: 504", x.code == "504" && x.secs.between?(5.8, 7.5) && lost(s, a, "said nothing") == 1, x.to_s)
    x = ask(s, a.name, "/echo/silent-body", method: "POST", body: "b" * 3_000_000)
    report("sent: nor the whole body taken: 504", x.code == "504" && x.secs.between?(5.8, 8), x.to_s)
    resume(a.host)
    sleep 1
    report("sent: a process that goes on has each at most once", a.calls.tally.values.all?(1), a.calls.inspect)
    x = ask(s, a.name, "/stuck?8")
    report("sent: a worker that can't be stopped: httpd waits for it (WORKING)", x.code == "500" && x.secs.between?(7.5, 10) && a.calls("/stuck").size == 1, x.to_s)
  end
end

test "app-503" do
  a = app
  both(a.vhost(timeout(1), timeout(20, "/sleep"), "RubyThreads 1")) do |s|
    answers?(s, a)
    busy = later(s, a.name, "/sleep?3")
    sleep 0.5
    x = ask(s, a.name, "/echo")
    report("app-503: no worker took it within RubyTimeout: the app process's 503, the app not called", x.code == "503" && x.secs.between?(0.9, 2.4) && a.calls("/echo").empty?, x.to_s)
    report("app-503: the one that had the worker is answered", busy.value.code == "200")
  end
end

# The app aborts (finding 55): four of them at once, as one has to wait 30 s.
test "abort" do
  hang, short, busy, stuck = all = %w[hang short busy stuck].map { |n| app("#{n}.test") }
  both(hang.vhost + short.vhost + busy.vhost + stuck.vhost(timeout(0))) do |s|
    all.each { |a| answers?(s, a) }
    old = all.to_h { |a| [a, a.host] }
    slow = later(s, busy.name, "/sleep?5")
    never = later(s, stuck.name, "/stuck?300")
    within(10) { busy.calls.any? && stuck.calls.any? }
    t = now
    hang.cmd("hang;abort")
    short.cmd("at-exit 2;abort")
    [busy, stuck].each { |a| a.cmd("abort") }
    within(10) { s.log.scan("the app ended the Ruby VM").size == 4 }
    waits = all.to_h { |a| [a, later(s, a.name, "/pid")] } # sent while the old one stops
    took = all.to_h { |a| [a, Thread.new { within(60) { !alive?(old[a]) } && now - t }] }.transform_values(&:value)
    code = ->(a) { s.lines(a, /modrb_host, pid #{old[a]}, ended/).map { |l| l[/code (\d+)/, 1].to_i } }
    all.each { |a| within(5) { code.(a).any? } }
    next_one = lambda do |a|
      x = waits[a].value
      [x.code == "200" && x.body.to_i == a.host && a.host != old[a] && a.starts.size == 2 && answers?(s, a), "a request sent meanwhile: #{x}, #{a.starts.size} starts"]
    end
    secs = ->(a) { "code #{code.(a).inspect} after #{took[a]&.round(1).inspect} s" }

    report("abort: an at_exit that never returns: the process is ended after 30 s, with code 43", took[hang]&.between?(29, 36) && code.(hang) == [43], secs.(hang))
    report("abort: and the next one serves", *next_one.(hang))
    report("abort: an at_exit of 2 s runs to its end, code 42", took[short]&.between?(1.9, 8) && code.(short) == [42] && short.read("at-exit") == ["done"], secs.(short))
    report("abort: and the next one serves", *next_one.(short))
    x = slow.value
    report("abort: a request that is running is answered, then code 42", x.code == "200" && x.body == "slept\n" && x.complete && took[busy]&.between?(3, 12) && code.(busy) == [42], "#{x}; #{secs.(busy)}")
    report("abort: and the next one serves", *next_one.(busy))
    x = never.value
    report("abort: one that doesn't end is cut off after 20 s, code 42: 502, asked once", x.code == "502" && took[stuck]&.between?(19, 26) && code.(stuck) == [42] && stuck.calls("/stuck").size == 1, "#{x}; #{secs.(stuck)}")
    report("abort: and the next one serves", *next_one.(stuck))
  end
end

test "body" do
  a = app
  both(a.vhost, env: { "MODRB_SUP_TEST_BODY_MS" => "100" }) do |s|
    answers?(s, a)
    up = later(s, a.name, "/echo", method: "POST", body: "b" * 3_000_000)
    sleep 1.5
    kill(a.host)
    x = up.value
    report("body: the process dies while httpd sends it the body: 502, not asked", x.code == "502" && x.secs < 4 && a.calls.empty? && lost(s, a, "before it had the whole request") == 1, x.to_s)
    x = ask(s, a.name, "/echo", method: "POST", body: "b" * 1_000_000) if answers?(s, a)
    report("body: the next process takes one", x && x.code == "200" && a.calls.size == 1, x.to_s)
  end
end

finish
