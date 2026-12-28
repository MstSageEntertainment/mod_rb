# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Rows for the mod_rb test app: one request (or a short flow) per feature,
# each with its expected result. Plain Ruby, no gems, HTTP/1.1 (Net::HTTP).
#
#   ruby check/rows.rb BASE [--server mod_rb|puma] [--heavy] [--only REGEX]
#                           [--timeout SECS] [--idle SECS] [--fixtures DIR]
#                           [--error-log FILE [--output errorlog|inherit]
#                            [--main-log FILE] [--output-abort]]
#
# BASE is the app's root URL including its mount, e.g. http://127.0.0.1:8095/rbtest.
# --server picks the expectations: mod_rb's (default) or puma's (the reference
# server; rows whose behaviour Rack leaves to the server are INFO there).
# --heavy adds the /heavy rows (slow, killed, huge); --timeout and --idle are
# the RubyTimeout and RubyIdleTimeout of /heavy in the config under test.
# Output: one line per row, PASS / FAIL / INFO, then a summary; exit 1 on FAIL.
# Never prints bodies; uploads and downloads are checked by size and SHA-256.

require "net/http"
require "uri"
require "json"
require "digest"
require "optparse"
require "stringio"
require "socket"

$stdout.sync = true

opts = { server: "mod_rb", heavy: false, only: nil, timeout: 5.0, idle: 3.0,
         input_memory: 112 * 1024, spool: nil }
OptionParser.new do |o|
  o.on("--server NAME") { |v| opts[:server] = v }
  o.on("--heavy") { opts[:heavy] = true }
  o.on("--only REGEX") { |v| opts[:only] = Regexp.new(v) }
  o.on("--timeout SECS", Float) { |v| opts[:timeout] = v }
  o.on("--idle SECS", Float) { |v| opts[:idle] = v }
  # RubyInputMemory of the config under test: the upload rows test its edges.
  o.on("--input-memory BYTES", Integer) { |v| opts[:input_memory] = v }
  # RubyTempDir, when the server runs on this machine: the failure rows then
  # check that no spool file is left behind.
  o.on("--spool DIR") { |v| opts[:spool] = v }
  # The same app mounted with no RubySendfileRoot (the mod_rb fixture's
  # /norootrb), for the X-Sendfile-without-roots row; INFO without it.
  o.on("--noroot URL") { |v| opts[:noroot] = v }
  # The server's own tmp/fixtures, when it runs on this machine from another
  # checkout (a live instance): the deleted-file row checks it and the 1 GB
  # row makes its fixture there. Default: this checkout's.
  o.on("--fixtures DIR") { |v| opts[:fixtures] = v }
  # Finding 29: the server's error log, when it runs on this machine, for the
  # rows that look for the app's stdout and stderr there (INFO without it);
  # --output is the config's RubyStdout/RubyStderr; --output-abort adds the
  # row that ends the VM (RubyAppAbort restart: the child is replaced).
  o.on("--error-log FILE") { |v| opts[:error_log] = v }
  # Where the parent's startup line is, if not there (a virtual host's app).
  o.on("--main-log FILE") { |v| opts[:main_log] = v }
  o.on("--output MODE") { |v| opts[:output] = v }
  o.on("--output-abort") { opts[:output_abort] = true }
end.parse!
BASE = URI(ARGV.fetch(0) { abort "usage: ruby check/rows.rb BASE [options]" }.chomp("/"))
SERVER = opts[:server]
T = opts[:timeout]
IDLE = opts[:idle]
MEM = opts[:input_memory]
SPOOL = opts[:spool]
NOROOT = opts[:noroot] && URI(opts[:noroot].chomp("/"))
ERRLOG = opts[:error_log]
MAINLOG = opts[:main_log] || ERRLOG
OUTPUT = opts.fetch(:output, "errorlog")
# The app's tmp/fixtures: --fixtures, else this checkout's (rows that use it
# are skipped when that doesn't exist). A given directory must exist.
FIXTURES = File.expand_path(opts[:fixtures] || "../tmp/fixtures",
                            opts[:fixtures] ? Dir.pwd : __dir__)
if opts[:fixtures] && !File.directory?(FIXTURES)
  abort "rows.rb: --fixtures #{FIXTURES}: not a directory"
end

# The app's fixture content (Fixtures::LINE repeated).
LINE = (("0123456789abcdef" * 4)[0, 63] + "\n").b
def fixture_sha(bytes)
  d = Digest::SHA256.new
  block = LINE * 16_384
  left = bytes
  while left > 0
    n = [left, block.bytesize].min
    d << (n == block.bytesize ? block : block.byteslice(0, n))
    left -= n
  end
  d.hexdigest
end

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

# One HTTP exchange. Returns a Hash: status, headers (lowercase names, arrays),
# framing (:length / :chunked / :close), bytes, sha256, aborted (the body
# ended early: an EOF inside a chunked or Content-Length body), ttfb, total,
# events (arrival times of "\n\n"-terminated events or lines, see split:).
# pace: seconds to sleep after each segment read (a slow client).
# base: another mount of the app (default BASE).
# http: an open Net::HTTP connection to reuse (keep-alive: under prefork the
# same child answers every request on it); otherwise one connection per call.
def exchange(method, path, headers: {}, body: nil, body_stream: nil, form: nil, jar: nil, split: nil, read_timeout: 60,
             pace: nil, base: BASE, http: nil)
  uri = URI("#{base}#{path}")
  req = Net::HTTP.const_get(method.capitalize).new(uri)
  headers.each { |k, v| req[k] = v }
  req["Cookie"] = jar.map { |k, v| "#{k}=#{v}" }.join("; ") if jar && !jar.empty?
  if form
    req.set_form(form, "multipart/form-data")
  elsif body_stream
    req.body_stream = body_stream
    req["Transfer-Encoding"] = "chunked"
  elsif body
    req.body = body
  end
  r = { aborted: false, events: [], bytes: 0 }
  d = Digest::SHA256.new
  buf = +""
  t0 = now
  # max_retries 0: Net::HTTP would otherwise send an idempotent request again
  # after a read timeout, and a row must be exactly one request.
  run = lambda do |conn|
    conn.request(req) do |res|
      r[:ttfb] = now - t0
      r[:status] = res.code.to_i
      r[:headers] = res.to_hash
      r[:framing] = if res["transfer-encoding"].to_s.include?("chunked") then :chunked
                    elsif res["content-length"] then :length
                    else :close
                    end
      begin
        res.read_body do |seg|
          t = now - t0
          r[:bytes] += seg.bytesize
          d << seg
          if split
            buf << seg
            buf.scan(split) { r[:events] << t }
            buf = buf.split(split, -1).last.to_s
          end
          r[:body] = (r[:body] || +"") << seg if r[:bytes] <= 65_536
          sleep pace if pace
        end
      rescue EOFError, Net::ReadTimeout, Errno::ECONNRESET, Net::HTTPBadResponse
        r[:aborted] = true
      end
    end
  end
  if http
    run.call(http)
  else
    Net::HTTP.start(uri.host, uri.port, use_ssl: uri.scheme == "https", read_timeout: read_timeout,
                    max_retries: 0) { |conn| run.call(conn) }
  end
  finish(r, d, t0, jar)
rescue EOFError, Errno::ECONNRESET, Errno::ECONNABORTED, Net::ReadTimeout => e
  # Net::HTTP#request reads the rest of the body again after the block, so a
  # body cut off inside read_body raises a second time here: keep the status
  # and bytes already seen. Only with no status line is it "no response".
  return finish(r.merge(aborted: true), d, t0, jar) if r && r[:status]

  { aborted: true, status: 0, error: e.class.name, bytes: 0, events: [], total: now - t0 }
end

def finish(r, d, t0, jar)
  r[:total] = now - t0
  r[:sha256] = d.hexdigest
  if jar && (set = r[:headers]["set-cookie"])
    set.each { |c| k, v = c.split(";", 2).first.split("=", 2); jar[k] = v }
  end
  r
end

ROWS = []
def row(name, heavy: false, **spec, &flow)
  ROWS << { name: name, heavy: heavy, spec: spec, flow: flow }
end

# Compares a result with the expectation for SERVER. Returns [verdict, notes].
def judge(r, spec)
  exp = spec.reject { |k, _| %i[mod_rb puma get split read_timeout].include?(k) }.merge(spec[SERVER.to_sym] || {})
  return ["INFO", []] if exp[:info]

  bad = []
  bad << "status #{r[:status]} (want #{exp[:status]})" if exp.key?(:status) && r[:status] != exp[:status]
  bad << "framing #{r[:framing]} (want #{exp[:framing]})" if exp[:framing] && r[:framing] != exp[:framing]
  bad << "aborted #{r[:aborted]} (want #{!!exp[:aborted]})" if r[:aborted] != !!exp[:aborted]
  bad << "bytes #{r[:bytes]} (want #{exp[:bytes]})" if exp[:bytes] && r[:bytes] != exp[:bytes]
  bad << "bytes #{r[:bytes]} (want >= #{exp[:min_bytes]})" if exp[:min_bytes] && r[:bytes] < exp[:min_bytes]
  bad << "sha256 differs" if exp[:sha256] && r[:sha256] != exp[:sha256]
  bad << "total #{r[:total].round(2)}s (want <= #{exp[:max_total]})" if exp[:max_total] && r[:total] > exp[:max_total]
  bad << "total #{r[:total].round(2)}s (want >= #{exp[:min_total]})" if exp[:min_total] && r[:total] < exp[:min_total]
  bad << "body lacks #{exp[:includes].inspect}" if exp[:includes] && !r[:body].to_s.include?(exp[:includes])
  if (ev = exp[:events])
    times = r[:events]
    if times.size != ev[:n]
      bad << "#{times.size} events (want #{ev[:n]})"
    else
      bad << "first event at #{times[0].round(2)}s (want < #{ev[:gap]})" if times[0] >= ev[:gap]
      gaps = times.each_cons(2).map { |a, b| b - a }
      bad << "events bunched (min gap #{gaps.min.round(2)}s)" if gaps.any? && gaps.min < ev[:gap] * 0.5
    end
  end
  if exp[:check]
    msg = exp[:check].call(r)
    bad << msg if msg.is_a?(String)
  end
  [bad.empty? ? "PASS" : "FAIL", bad]
end

def describe(r)
  ev = r[:events].empty? ? "" : " events@" + r[:events].map { |t| t.round(2) }.join(",")
  "#{r[:status]} #{r[:framing]} #{r[:bytes]}B ttfb=#{r[:ttfb]&.round(3)} total=#{r[:total]&.round(3)}" \
    "#{r[:aborted] ? ' ABORTED' : ''}#{ev}"
end

def json_of(r) = (JSON.parse(r[:body].to_s) rescue {})

# A raw HTTP/1.1 exchange over a socket, for what Net::HTTP can't do: send a
# head promising a body and then stall, or hang up halfway. Returns the same
# shape as exchange (status 0 if nothing came back).
def raw_exchange(head, body: "", hang_up: false, wait: 40)
  t0 = now
  s = TCPSocket.new(BASE.host, BASE.port)
  s.write(head)
  s.write(body) unless body.empty?
  if hang_up
    s.close
    return { status: 0, aborted: true, events: [], bytes: 0, total: now - t0, hung_up: true }
  end
  s.timeout = wait
  data = +""
  begin
    loop { data << s.readpartial(65_536) }
  rescue EOFError, Errno::ECONNRESET, Errno::ECONNABORTED, IO::TimeoutError
  end
  s.close
  status = data[%r{\AHTTP/1\.\d (\d{3})}, 1].to_i
  { status: status, aborted: false, events: [], bytes: data.bytesize, total: now - t0, framing: :close,
    headers: {}, body: data.split("\r\n\r\n", 2)[1] }
end

# Spool files left in SPOOL (only when --spool is given).
def spool_files = SPOOL ? Dir.children(SPOOL).grep(/\Amod_rb-/) : []

# A body that arrives slowly: 64 KB pieces with a pause before each.
class SlowBody
  def initialize(bytes, pause) = (@data = Random.new(7).bytes(bytes); @pos = 0; @pause = pause)
  def digest = Digest::SHA256.hexdigest(@data)
  def size = @data.bytesize
  def read(len = nil, buf = nil)
    return nil if @pos >= @data.bytesize
    piece = @data.byteslice(@pos, [len || 65_536, 65_536].min)
    sleep @pause * piece.bytesize / 65_536.0
    @pos += piece.bytesize
    buf ? buf.replace(piece) : piece
  end

  # IO.copy_stream (Net::HTTP's body_stream) wants EOFError at the end.
  def readpartial(len, buf = nil) = read(len, buf) || raise(EOFError)
end

def raw_check(r, data)
  j = json_of(r)
  ->(_) { (j["size"] == data.bytesize && j["sha256"] == Digest::SHA256.hexdigest(data)) || "got #{j['size'].inspect}" }
end

# Public rows ---------------------------------------------------------------

prefix = BASE.path
row "index", get: "/", status: 200, framing: :length, includes: "mod_rb test app"
row "asset (Propshaft)" do
  idx = exchange("get", "/")
  href = idx[:body].to_s[/<link[^>]+href="([^"]+\.css)"/, 1]
  next [{ status: 0, events: [], bytes: 0, aborted: false }, { check: ->(_) { "no stylesheet link" } }] unless href
  r = exchange("get", href.delete_prefix(prefix))
  [r, { status: 200, framing: :length, check: ->(_) { href.start_with?("#{prefix}/assets/") || "href #{href} outside the mount" } }]
end
# Framing is asserted only up to 64 KB: past it Rails sets no Content-Length
# for these bodies, and whether one is computed is the server's choice.
row "render 32 KB (finite)", get: "/render/32", status: 200, framing: :length, min_bytes: 32 * 1024
row "render 1 MB (finite)", get: "/render/1024", status: 200, min_bytes: 1024 * 1024
row "send_data 64 KB (to_ary)", get: "/data/64", status: 200, framing: :length, bytes: 65_536, sha256: fixture_sha(65_536)
row "send_data 10 MB (to_ary)", get: "/data/10240", status: 200, bytes: 10 << 20, sha256: fixture_sha(10 << 20)
# Rails sets no Content-Length on these. Both servers send a to_path body from
# the file with Content-Length (mod_rb since step 5c, under RubySendfileRoot);
# mod_rb sends a one-chunk to_ary body with Content-Length only if its end
# reaches the handler before the commit does.
row "send_file 1 MiB (to_path)", get: "/file/small", status: 200, framing: :length, bytes: 1 << 20,
    sha256: fixture_sha(1 << 20)
# HEAD: Rails' Rack::Head replaces every HEAD's body with [] (rack head.rb:17-19),
# so no to_path reaches the server and send_file's HEAD has no Content-Length.
row "send_file 1 MiB, HEAD", get: "/file/small" do
  r = exchange("head", "/file/small")
  [r, { status: 200, bytes: 0 }]
end
# Finding 31: a Range on an app's body is ignored (the full 200); httpd used to
# serve it whenever the body ended before the commit. Puma never serves one.
row "Range on send_data 64 KB (finding 31)" do
  r = exchange("get", "/data/64", headers: { "Range" => "bytes=0-9" })
  [r, { status: 200, bytes: 65_536, sha256: fixture_sha(65_536) }]
end
row "Range on an Enumerator stream (finding 31)" do
  r = exchange("get", "/enum?n=2&gap=0", headers: { "Range" => "bytes=0-3" })
  [r, { status: 200, includes: "line 1" }]
end
# A file body serves ranges (httpd's byterange filter over the file); Puma
# answers the whole file.
row "send_file 1 MiB with Range (httpd's 206)" do
  r = exchange("get", "/file/small", headers: { "Range" => "bytes=100-199" })
  want = (LINE * 4).byteslice(100 % 64, 100)
  [r, { mod_rb: { status: 206, bytes: 100, sha256: Digest::SHA256.hexdigest(want),
                  check: ->(x) { x[:headers]["content-range"] == ["bytes 100-199/#{1 << 20}"] || "content-range #{x[:headers]['content-range'].inspect}" } },
        puma: { status: 200, bytes: 1 << 20 } }]
end
row "Enumerator, 5 lines 0.5 s apart (stream)", get: "/enum?n=5&gap=0.5", split: /\n/, status: 200,
    framing: :chunked, events: { n: 5, gap: 0.5 }
row "SSE, 6 events 0.5 s apart (Live)", get: "/sse?n=6&gap=0.5", split: /\n\n/, status: 200,
    framing: :chunked, events: { n: 6, gap: 0.5 }
row "render stream: true", get: "/template_stream", status: 200, framing: :chunked, includes: "part 4"
row "env: SCRIPT_NAME and URLs", get: "/env", status: 200, check: lambda { |r|
  j = json_of(r)
  next "script_name #{j['script_name'].inspect}" unless j["script_name"] == prefix
  next "path_info #{j['path_info'].inspect}" unless j["path_info"] == "/env"
  next "root_url #{j['root_url'].inspect}" unless j["root_url"].to_s.end_with?("#{prefix}/")
  true
}
# Item 12: ModRb::VERSION and ModRb::REVISION, and with --error-log the
# startup line "mod_rb VERSION (rREVISION)" for them. Puma has no ModRb: INFO.
row "version: ModRb::VERSION, REVISION and the startup line", get: "/version", status: 200, puma: { info: true },
    check: lambda { |r|
  j = json_of(r)
  next "VERSION #{j['version'].inspect}" unless j["version"].to_s.match?(/\A\d+\.\d+\.\d+(-[a-z]+)?\z/)
  next "REVISION #{j['revision'].inspect}" unless j["revision"].to_s.match?(/\A(\d+(:\d+)?[MSP]*|unknown)\z/)
  next true unless ERRLOG
  line = "mod_rb #{j['version']} (#{j['revision'] == 'unknown' ? 'revision unknown' : "r#{j['revision']}"})"
  File.binread(MAINLOG).include?(line) || "log lacks #{line.inspect}"
}
row "redirect to a path", get: "/redirect/path", status: 302,
    check: ->(r) { (r[:headers]["location"]&.first.to_s.end_with?("#{prefix}/env")) || "location #{r[:headers]['location'].inspect}" }
row "redirect to a URL", get: "/redirect/url", status: 302,
    check: ->(r) { (r[:headers]["location"]&.first.to_s.end_with?("#{prefix}/env")) || "location #{r[:headers]['location'].inspect}" }
row "redirect 301", get: "/redirect/permanent", status: 301
row "unknown route", get: "/no/such/route", status: 404
row "cookies: plain, signed, encrypted" do
  jar = {}
  set = exchange("get", "/cookies/set", jar: jar)
  names = Array(set[:headers]&.fetch("set-cookie", nil)).map { |c| c.split("=", 2).first }
  r = exchange("get", "/cookies", jar: jar)
  j = json_of(r)
  [r, { status: 200, check: lambda { |_|
    next "set-cookie names #{names.inspect}" unless (%w[rbtest_plain rbtest_signed rbtest_encrypted] - names).empty?
    next "read back #{j.inspect}" unless j == { "plain" => "plain-value", "signed" => "signed-value", "encrypted" => "encrypted-value" }
    true
  } }]
end
row "session: counter across requests" do
  jar = {}
  exchange("get", "/session/incr", jar: jar)
  r = exchange("get", "/session/incr", jar: jar)
  [r, { status: 200, includes: "count 2" }]
end
row "form: CSRF token, 303, flash" do
  jar = {}
  page = exchange("get", "/form", jar: jar)
  token = page[:body].to_s[/name="authenticity_token" value="([^"]+)"/, 1]
  post = exchange("post", "/form", jar: jar, headers: { "Content-Type" => "application/x-www-form-urlencoded" },
                  body: URI.encode_www_form(authenticity_token: token.to_s, value: "hello"))
  back = exchange("get", "/form", jar: jar)
  [post, { status: 303, check: lambda { |r|
    next "no token in the form" unless token
    next "location #{r[:headers]['location'].inspect}" unless r[:headers]["location"]&.first.to_s.end_with?("#{prefix}/form")
    next "no flash after the redirect" unless back[:body].to_s.include?("received hello")
    true
  } }]
end
row "form without a token: 422" do
  r = exchange("post", "/form", headers: { "Content-Type" => "application/x-www-form-urlencoded" }, body: "value=x")
  [r, { status: 422 }]
end
row "upload: multipart, two files" do
  a = Random.new(1).bytes(1 << 20)
  b = Random.new(2).bytes(3 << 20)
  r = exchange("post", "/upload", form: [["a", StringIO.new(a), { filename: "a.bin" }], ["b", StringIO.new(b), { filename: "b.bin" }]])
  j = json_of(r)
  want = [["a", a.bytesize, Digest::SHA256.hexdigest(a)], ["b", b.bytesize, Digest::SHA256.hexdigest(b)]]
  got = Array(j["parts"]).map { |p| [p["name"], p["size"], p["sha256"]] }
  [r, { status: 200, check: ->(_) { got == want || "parts #{got.map { |g| g[0, 2] }.inspect}" } }]
end
row "raw body, Content-Length 5 MB" do
  data = Random.new(3).bytes(5 << 20)
  r = exchange("post", "/raw", headers: { "Content-Type" => "application/octet-stream" }, body: data)
  j = json_of(r)
  [r, { status: 200, check: ->(_) { (j["size"] == data.bytesize && j["sha256"] == Digest::SHA256.hexdigest(data)) || "got #{j['size']}" } }]
end
row "raw body, chunked 5 MB" do
  data = Random.new(4).bytes(5 << 20)
  r = exchange("post", "/raw", headers: { "Content-Type" => "application/octet-stream" }, body_stream: StringIO.new(data))
  j = json_of(r)
  [r, { status: 200, check: ->(_) { (j["size"] == data.bytesize && j["sha256"] == Digest::SHA256.hexdigest(data)) || "got #{j['size']}" } }]
end
# LimitRequestBody guards the public paths while mod_rb reads whole bodies
# into memory; the config under test sets 11 MiB there. Puma has no limit.
[["Content-Length", false], ["chunked", true]].each do |kind, chunked|
  row "raw body over LimitRequestBody (#{kind})" do
    data = "x" * (12 << 20)
    hdr = { "Content-Type" => "application/octet-stream" }
    r = chunked ? exchange("post", "/raw", headers: hdr, body_stream: StringIO.new(data)) : exchange("post", "/raw", headers: hdr, body: data)
    [r, { mod_rb: { status: 413 }, puma: { info: true } }]
  end
end

# rack.input at the edges of RubyInputMemory (memory below, a spool file
# above), with Content-Length and chunked; the data has newlines for gets.
[0, 1, MEM - 1, MEM, MEM + 1, 3 * MEM].each do |n|
  [["Content-Length", false], ["chunked", true]].each do |kind, chunked|
    next if n.zero? && chunked
    row "input #{n} B (#{kind})" do
      data = Random.new(n).bytes(n)
      hdr = { "Content-Type" => "application/octet-stream" }
      r = chunked ? exchange("post", "/raw", headers: hdr, body_stream: StringIO.new(data)) : exchange("post", "/raw", headers: hdr, body: data)
      [r, { status: 200, check: raw_check(r, data) }]
    end
  end
end
# Every input method, on a body kept in memory and on a spooled one.
[["memory", 1000], ["spooled", 2 << 20]].each do |where, n|
  %w[readbuf readall gets each rewind].each do |mode|
    row "input #{mode} (#{where})" do
      data = Random.new(n + 1).bytes(n)
      r = exchange("post", "/raw?mode=#{mode}", headers: { "Content-Type" => "application/octet-stream" }, body: data)
      [r, { status: 200, check: raw_check(r, data) }]
    end
  end
end

# Heavy rows (internal nets only; --heavy) ---------------------------------

row "heavy: slow action within RubyTimeout", heavy: true, get: "/heavy/slow?s=1", status: 200
row "heavy: slow action past RubyTimeout", heavy: true, get: "/heavy/slow?s=#{T + 2}",
    mod_rb: { status: 500, max_total: T + 1.5 }, puma: { status: 200 }
row "heavy: stream, gaps within RubyIdleTimeout", heavy: true, get: "/heavy/slow_body?n=3&gap=1", split: /\n/,
    status: 200, framing: :chunked, events: { n: 3, gap: 1.0 }
row "heavy: stream, gap past RubyIdleTimeout", heavy: true, get: "/heavy/slow_body?n=3&gap=#{IDLE + 1}", split: /\n/,
    mod_rb: { status: 200, aborted: true, max_total: IDLE + 1.5 }, puma: { status: 200, events: { n: 3, gap: IDLE + 1 } }
row "heavy: raise in the action (error page)", heavy: true, get: "/heavy/raise", status: 500, framing: :length
# Puma (8.1.3) writes a second response ("HTTP/1.1 500 ...") into the open
# chunked body after the first chunk (measured), hence INFO there.
row "heavy: raise after the first chunk", heavy: true, get: "/heavy/raise_in_body",
    mod_rb: { status: 200, aborted: true, includes: "first chunk" }, puma: { info: true }
# Puma closes the connection without a response when the request's thread is
# killed (measured: after about 0.06 s), hence INFO there.
row "heavy: kill in the action", heavy: true, get: "/heavy/kill", read_timeout: 15,
    mod_rb: { status: 500 }, puma: { info: true }
row "heavy: swallowed timeout", heavy: true, get: "/heavy/swallow?s=#{T + 2}",
    mod_rb: { status: 500, max_total: T + 1.5 }, puma: { status: 200 }
# The app's own Gemfile: Bundler.default_gemfile is Rails.root/Gemfile, in
# config.ru mode and in Ruby-file mode (-D FILE_MODE, release-check's
# file-win). The working directory is shown, not judged: the app's with
# RubyAppDir, httpd's without.
row "heavy: bundle, the app's own Gemfile", heavy: true, get: "/heavy/bundle", status: 200,
    show: ->(r) { j = json_of(r); "gemfile #{j['gemfile']}; cwd #{j['cwd']}" },
    check: ->(r) { json_of(r)["own"] == true || "not the app's Gemfile: #{r[:body].to_s[0, 300]}" }
# One chunk of 100 MB: Content-Length on every run since the one-chunk
# lookahead (r50); before it, chunked about 1 run in 7.
row "heavy: send_data 100 MB", heavy: true, get: "/heavy/huge_data/100", status: 200, framing: :length,
    bytes: 100 << 20, sha256: fixture_sha(100 << 20)
# A finite body that raises after a 100 KB first chunk: before the commit
# with the lookahead, so a clean 500 (r49: a cut-off 200). Puma calls to_ary
# before the headers, so it is a 500 there too (measured).
row "heavy: finite body raises after a 100 KB first chunk", heavy: true, get: "/heavy/finite_raise/100",
    status: 500
row "heavy: send_file 100 MB", heavy: true, get: "/heavy/huge_file/100", status: 200, framing: :length,
    bytes: 100 << 20, sha256: fixture_sha(100 << 20)
row "heavy: SSE, 4 events 1 s apart", heavy: true, get: "/heavy/sse_long?n=4&gap=1", split: /\n\n/,
    status: 200, framing: :chunked, events: { n: 4, gap: 1.0 }
row "heavy: raw body, chunked 50 MB", heavy: true do
  data = Random.new(5).bytes(50 << 20)
  r = exchange("post", "/heavy/raw", headers: { "Content-Type" => "application/octet-stream" }, body_stream: StringIO.new(data))
  j = json_of(r)
  [r, { status: 200, check: ->(_) { (j["size"] == data.bytesize && j["sha256"] == Digest::SHA256.hexdigest(data)) || "got #{j['size']}" } }]
end
# Finding 30: RubyTimeout starts once the whole body is here, so an upload
# slower than RubyTimeout still reaches a quick app (it got 503 before).
row "heavy: upload slower than RubyTimeout", heavy: true do
  slow = SlowBody.new(1 << 20, (T + 2) / 16.0)
  r = exchange("post", "/heavy/raw", headers: { "Content-Type" => "application/octet-stream" }, body_stream: slow)
  j = json_of(r)
  [r, { status: 200, min_total: T, check: ->(_) { (j["size"] == slow.size && j["sha256"] == slow.digest) || "got #{j['size'].inspect}" } }]
end
# A client that promises a body and sends none: httpd's mod_reqtimeout
# (RequestReadTimeout body=20 by default) ends it with 408; no worker is used.
row "heavy: stalled upload (mod_reqtimeout)", heavy: true do
  r = raw_exchange("POST #{BASE.path}/heavy/raw HTTP/1.1\r\nHost: #{BASE.host}\r\nContent-Type: application/octet-stream\r\n" \
                   "Content-Length: 1000000\r\nConnection: close\r\n\r\n", wait: 40)
  [r, { mod_rb: { status: 408, min_total: 19, max_total: 25 }, puma: { info: true } }]
end
# The failure paths: the request ends badly, and no spool file stays behind
# (with --spool). A 1 MiB body is spooled under the default RubyInputMemory.
spool_check = lambda do |extra = nil|
  lambda do |r|
    sleep 0.3
    left = spool_files
    next "spool files left: #{left.size}" unless left.empty?
    extra ? extra.call(r) : true
  end
end
# [name, query, Puma's expectation]: Puma has no RubyTimeout (the sleep ends
# and the action answers) and sends nothing for a killed request thread.
[["raise before reading", "after=0&then=raise", { status: 500 }],
 ["raise after reading half", "after=524288&then=raise", { status: 500 }],
 ["kill after reading half", "after=524288&then=kill", { info: true }],
 ["RubyTimeout while reading", "after=524288&then=sleep:#{T + 3}", { status: 200 }]].each do |name, query, puma|
  row "heavy: spooled body, #{name}", heavy: true do
    data = Random.new(11).bytes(1 << 20)
    r = exchange("post", "/heavy/raw_fail?#{query}", headers: { "Content-Type" => "application/octet-stream" },
                 body: data, read_timeout: T + 15)
    [r, { mod_rb: { status: 500, check: spool_check.call }, puma: puma }]
  end
end
row "heavy: spooled body, the file exists only during the request", heavy: true do
  data = Random.new(12).bytes(1 << 20)
  seen = nil
  t = Thread.new do
    exchange("post", "/heavy/raw_fail?after=0&then=sleep:2", headers: { "Content-Type" => "application/octet-stream" },
             body: data, read_timeout: 20)
  end
  sleep 1.0
  seen = spool_files.size
  r = t.value
  # Windows: delete-on-close, so the file is visible while open; elsewhere it
  # is unlinked at once and never visible.
  want_seen = Gem.win_platform? ? 1 : 0
  # sleep:2 is within RubyTimeout, so the action answers after it.
  [r, { status: 200, check: spool_check.call(->(_) { !SPOOL || seen == want_seen || "seen #{seen} during the request (want #{want_seen})" }) }]
end
# Finding 43: on Windows the spool file is created with no sharing, so no
# other process (an administrator's included) can open it while mod_rb holds
# it. Elsewhere it is unlinked at once and has no name to open.
if Gem.win_platform? && SPOOL
  row "heavy: spooled body, no other process can open the file", heavy: true do
    t = Thread.new do
      exchange("post", "/heavy/raw_fail?after=0&then=sleep:2", headers: { "Content-Type" => "application/octet-stream" },
               body: Random.new(14).bytes(1 << 20), read_timeout: 20)
    end
    sleep 1.0
    # SHARE_DELETE: the file is delete-on-close, so an opener must share
    # delete to get past that alone (as the finding's probe did).
    opened = spool_files.map do |n|
      File.open(File.join(SPOOL, n), File::RDONLY | File::BINARY | File::SHARE_DELETE) { |f| "read #{f.read(16).to_s.bytesize} bytes" }
    rescue SystemCallError => e
      e.class.name
    end
    r = t.value
    want = ["Errno::EACCES"]
    [r, { status: 200, check: spool_check.call(->(_) { opened == want || "opened during the request: #{opened.inspect} (want #{want.inspect})" }) }]
  end
end
row "heavy: client hangs up halfway through a spooled upload", heavy: true do
  r = raw_exchange("POST #{BASE.path}/heavy/raw HTTP/1.1\r\nHost: #{BASE.host}\r\nContent-Type: application/octet-stream\r\n" \
                   "Content-Length: 2000000\r\n\r\n", body: Random.new(13).bytes(1_000_000), hang_up: true)
  sleep 0.5
  left = spool_files
  [r, { aborted: true, status: 0, check: ->(_) { left.empty? || "spool files left: #{left.size}" } }]
end
row "heavy: after the kill, the app still answers", heavy: true, get: "/", status: 200

# Step 5c: file bodies and X-Sendfile under RubySendfileRoot (the fixture's
# tmp/fixtures; tmp/narrow alone under /heavy/sf/narrow). Puma has no
# X-Sendfile (it sends the empty body with the header): INFO there.
no_xsendfile = ->(x) { x[:headers].to_h["x-sendfile"].nil? || "X-Sendfile reached the client" }
row "heavy: X-Sendfile inside the root", heavy: true do
  r = exchange("get", "/heavy/sf/xsendfile?kind=inside&mb=1")
  [r, { mod_rb: { status: 200, framing: :length, bytes: 1 << 20, sha256: fixture_sha(1 << 20), check: no_xsendfile },
        puma: { info: true } }]
end
# [kind and query, status]: mod_rb's own answer, and the header never leaks.
[["outside the roots", "kind=outside", 500],
 ["relative path", "kind=relative", 500],
 ["missing file", "kind=missing", 404],
 ["a directory", "kind=dir", 500],
 ["through a junction/symlink to outside", "kind=link", 500],
 ["with status 206", "kind=inside&status=206", 500],
 ["with a Content-Range", "kind=inside&cr=1", 500]].each do |name, query, status|
  row "heavy: X-Sendfile #{name}", heavy: true do
    r = exchange("get", "/heavy/sf/xsendfile?#{query}&mb=1")
    [r, { mod_rb: { status: status, check: no_xsendfile }, puma: { info: true } }]
  end
end
# Finding 39: the path is checked against the roots before anything touches
# the filesystem, so a file outside every root gets one answer (500) whether
# or not it exists, nothing is opened over the network (UNC, named pipes) and
# a FIFO with no writer is never waited on. Spellings of an inside path that
# Windows treats as the same (case, backslashes) still pass. The h_ kinds are
# the checker's hostile spellings (SendfileController::HOSTILE). [name, kind,
# status, platform (nil: both; a row for one platform isn't defined on the
# other, so rows-win's INFO gate holds), max seconds, the reason mod_rb logs (checked
# with --error-log): :outside, :relative, :not_regular].
WIN = Gem.win_platform?
XSF_REASON = { outside: "outside every RubySendfileRoot", relative: "not an absolute path",
               not_regular: "not a regular file" }.freeze
[["a missing file outside the roots", "outside_missing", 500, nil, nil, :outside],
 ["inside/../outside", "dotdot", 500, nil, nil, :outside],
 ["inside, spelled in upper case", "case", 200, :win, nil, nil],
 ["inside, with backslashes", "backslash", 200, :win, nil, nil],
 ["a missing file over UNC", "unc_missing", 500, :win, 2, :outside],
 ["a named pipe over UNC", "pipe", 500, :win, 2, :outside],
 ["a FIFO with no writer", "fifo", 500, :unix, 2, :not_regular],
 ["hostile: inside/./file", "h_dot", 200, nil, nil, nil],
 ["hostile: inside//file", "h_double_sep", 200, nil, nil, nil],
 ["hostile: inside/../inside/file", "h_dotdot_back", 200, nil, nil, nil],
 ["hostile: .. above the drive root", "h_root_dotdot", 500, :win, nil, :outside],
 ["hostile: /.. at the file system root (POSIX: the same file)", "h_root_dotdot", 200, :unix, nil, nil],
 ["hostile: mixed separators, inside", "h_mixed_in", 200, :win, nil, nil],
 ["hostile: mixed separators, ..\\outside", "h_mixed_out", 500, :win, nil, :outside],
 ["hostile: UNC to an inside file (no UNC root)", "h_unc_inside", 500, :win, 2, :outside],
 ["hostile: .. at the share root", "h_share_dotdot", 500, :win, 2, :outside],
 ["hostile: trailing dot", "h_trailing_dot", 500, :win, nil, :outside],
 ["hostile: trailing space", "h_trailing_space", 500, :win, nil, :outside],
 ["hostile: a directory with a trailing dot", "h_dir_dot", 500, :win, nil, :outside],
 ["hostile: ::$DATA", "h_ads_data", 500, :win, nil, :outside],
 ["hostile: a named stream", "h_ads_named", 500, :win, nil, :outside],
 ["hostile: \\\\?\\ prefix", "h_verbatim", 500, :win, nil, :outside],
 ["hostile: //?/ prefix", "h_verbatim_fwd", 500, :win, nil, :outside],
 ["hostile: \\\\.\\ prefix", "h_device_ns", 500, :win, nil, :outside],
 ["hostile: drive-relative C:file", "h_drive_relative", 500, :win, nil, :relative],
 ["hostile: rooted \\file (no drive)", "h_rooted", 500, :win, nil, :relative],
 ["hostile: device NUL.txt", "h_nul_ext", 500, :win, 2, :outside],
 ["hostile: device con", "h_con", 500, :win, 2, :outside],
 ["hostile: device COM1.bin", "h_com1_ext", 500, :win, 2, :outside],
 ["hostile: device LPT¹", "h_lpt_sup", 500, :win, 2, :outside],
 ["hostile: device 'Nul .txt'", "h_nul_space_ext", 500, :win, 2, :outside],
 ["hostile: device AUX as a directory", "h_aux_dir", 500, :win, 2, :outside],
 ["hostile: device CONIN$", "h_conin", 500, :win, 2, :outside],
 ["hostile: a wildcard", "h_wildcard", 500, :win, nil, :outside],
 ["hostile: 8.3 short name (the root is configured long)", "h_short", 500, :win, nil, :outside]].each do |name, kind, status, os, max, why|
  next if (os == :win && !WIN) || (os == :unix && WIN) # the other platform's: no row

  row "heavy: X-Sendfile #{name}", heavy: true do
    off = output_rows? ? log_size : 0
    r = exchange("get", "/heavy/sf/xsendfile?kind=#{kind}&mb=1", read_timeout: 20)
    next [r, { info: true }] if r[:status] == 409 # h_short: no 8.3 name on this volume

    reason = ->(x) do
      next no_xsendfile.(x) unless why && output_rows? && no_xsendfile.(x) == true

      want = XSF_REASON.fetch(why)
      got = log_since(off).grep(/X-Sendfile /).map { |l| l[/X-Sendfile .*/] }
      got.any? { |l| l.end_with?(": #{want}") } || "logged #{got.last.to_s[-80..] || got.last.inspect}, want #{want}"
    end
    exp = { status: status, check: reason }
    exp[:max_total] = max if max
    exp.merge!(framing: :length, bytes: 1 << 20, sha256: fixture_sha(1 << 20)) if status == 200
    [r, { mod_rb: exp, puma: { info: true } }]
  end
end
row "heavy: X-Sendfile in a narrowed location (its root)", heavy: true do
  r = exchange("get", "/heavy/sf/narrow/xsendfile?kind=narrow&mb=1")
  [r, { mod_rb: { status: 200, framing: :length, bytes: 1 << 20, sha256: fixture_sha(1 << 20), check: no_xsendfile },
        puma: { info: true } }]
end
row "heavy: X-Sendfile in a narrowed location (the outer root)", heavy: true do
  r = exchange("get", "/heavy/sf/narrow/xsendfile?kind=inside&mb=1")
  [r, { mod_rb: { status: 500, check: no_xsendfile }, puma: { info: true } }]
end
row "heavy: X-Sendfile with no RubySendfileRoot", heavy: true do
  next [{ status: 0, events: [], bytes: 0, aborted: false }, { info: true }] unless NOROOT

  r = exchange("get", "/heavy/sf/xsendfile?kind=inside&mb=1", base: NOROOT)
  [r, { mod_rb: { status: 500, check: no_xsendfile }, puma: { info: true } }]
end
# to_path refused: the body goes through each (chunked), still correct.
row "heavy: send_file outside the roots (each)", heavy: true, get: "/heavy/sf/outside/1", status: 200,
    bytes: 1 << 20, sha256: fixture_sha(1 << 20), mod_rb: { framing: :chunked }, puma: { framing: :length }
row "heavy: send_file through a junction/symlink (each)", heavy: true, get: "/heavy/sf/via_link/1", status: 200,
    bytes: 1 << 20, sha256: fixture_sha(1 << 20), mod_rb: { framing: :chunked }, puma: { framing: :length }
# Rack::Files: the whole file is to_path; a Range is answered by Rack::Files
# itself with a 206 whose body has no to_path, so it goes through each.
row "heavy: Rack::Files, whole file", heavy: true, get: "/heavy/sf/files/1m.bin", status: 200, framing: :length,
    bytes: 1 << 20, sha256: fixture_sha(1 << 20)
row "heavy: Rack::Files, Range (its own 206)", heavy: true do
  r = exchange("get", "/heavy/sf/files/1m.bin", headers: { "Range" => "bytes=0-9" })
  [r, { status: 206, bytes: 10, sha256: Digest::SHA256.hexdigest(LINE.byteslice(0, 10)),
        check: ->(x) { x[:headers]["content-range"] == ["bytes 0-9/#{1 << 20}"] || "content-range #{x[:headers]['content-range'].inspect}" } }]
end
# The app deletes the file 0.3 s into a slow download (over 1 s); the client
# still gets all of it and the file is gone afterwards: on Windows APR opens
# with FILE_SHARE_DELETE. Under Puma on Windows the delete fails while Puma
# holds the file (measured), so the copy stays: INFO there.
row "heavy: send_file deleted while it is sent", heavy: true do
  r = exchange("get", "/heavy/sf/deleted/100", pace: 0.0002, read_timeout: 30)
  name = r[:headers].to_h["x-fixture-name"]&.first
  [r, { status: 200, bytes: 100 << 20, sha256: fixture_sha(100 << 20), min_total: 1.0, puma: { info: true },
        check: lambda { |_|
          next "no X-Fixture-Name" unless name
          next true unless File.directory?(FIXTURES)

          !File.exist?(File.join(FIXTURES, name)) || "#{name} still exists"
        } }]
end
# Three slow clients hold 1 GB downloads; a fourth request must still get a
# worker at once (the file is httpd's to send). Before 5c each download kept
# its worker until the client had read it all. Puma's threads write the
# files themselves: INFO there.
row "heavy: workers free during three slow 1 GB downloads", heavy: true do
  # The 1 GiB fixture, made here when the server runs from this checkout
  # (inside a request it could outlast RubyTimeout).
  big = File.join(FIXTURES, "1024m.bin")
  if File.directory?(FIXTURES) && File.size?(big) != 1 << 30
    block = LINE * 16_384
    File.open("#{big}.rows.tmp", "wb") { |io| 1024.times { io.write(block) } }
    File.rename("#{big}.rows.tmp", big)
  end
  socks = Array.new(3) do
    s = TCPSocket.new(BASE.host, BASE.port)
    s.write("GET #{BASE.path}/heavy/huge_file/1024 HTTP/1.1\r\nHost: #{BASE.host}\r\nConnection: close\r\n\r\n")
    s.readpartial(65_536)
    s
  end
  sleep 1.0
  r = exchange("get", "/heavy/slow?s=0", read_timeout: T + 10)
  socks.each(&:close) # the clients go away mid-file
  after = exchange("get", "/")
  [r, { mod_rb: { status: 200, max_total: 1.5, check: ->(_) { after[:status] == 200 || "then / gave #{after[:status]}" } },
        puma: { info: true } }]
end
# Step 5b: Streaming Bodies (heavy/call/:mode, StreamCallBody behind
# Rack::Lint). The body responds to call and not to each, so mod_rb calls it
# with a ModRb::Stream. With --error-log each row also checks that no
# Rack::Lint::LintError was logged during it. Puma hands such a body the raw
# socket (a partial hijack: no chunking, the connection is the app's,
# response.rb:204-245), so these rows are INFO there.
def call_row(name, path, method: "get", body: nil, headers: {}, split: nil, log: [], **exp)
  row "heavy: call body, #{name}", heavy: true do
    off = ERRLOG ? log_size : 0
    tag = output_tag
    r = exchange(method, "/heavy/call/#{path}#{path.include?('?') ? '&' : '?'}tag=#{tag}", body: body, headers: headers, split: split,
                 read_timeout: 20)
    # The body's close (where Lint checks the close chain) runs after the
    # response: give it a moment when there is nothing else to wait for.
    lines = if !(ERRLOG && SERVER == "mod_rb") then []
            elsif log.empty? then (sleep(0.3); log_since(off))
            else wait_log(off, log.map { |l| l.sub("TAG", tag) }, 5)
            end
    bad = []
    bad << "LintError logged" if lines.any? { _1.include?("LintError") }
    log.each { |l| bad << "log lacks #{l.inspect}" unless lines.any? { _1.include?(l.sub("TAG", tag)) } }
    check = exp.delete(:check)
    [r, { mod_rb: exp.merge(check: lambda { |x|
      bad << check.call(x) if check && check.call(x).is_a?(String)
      bad.empty? || bad.join("; ")
    }), puma: { info: true } }]
  end
end
call_row "5 writes 0.3 s apart", "steps?n=5&gap=0.3", split: /\n/,
         status: 200, framing: :chunked, bytes: 35, events: { n: 5, gap: 0.3 }
call_row "raises after two writes (cut off)", "raise_mid", status: 200, aborted: true, includes: "one\ntwo\n",
         log: ["streaming aborted after 8 body bytes"]
call_row "raises before any write (500)", "raise_first", status: 500
call_row "writes nothing (app's status, Content-Length 0)", "empty?status=202", status: 202, framing: :length, bytes: 0,
         check: ->(x) { x[:headers]["content-length"] == ["0"] || "content-length #{x[:headers]['content-length'].inspect}" }
call_row "flush sends the headers first", "flush?gap=1", status: 200, includes: "late", min_total: 1.0,
         check: ->(x) { x[:ttfb] < 0.5 || "headers after #{x[:ttfb].round(2)}s" }
call_row "close_write ends the response early", "close_write?gap=1.5", status: 200, bytes: 5, includes: "done",
         max_total: 1.0, log: ["f5b TAG other thread: ThreadError", "f5b TAG after close_write: IOError"]
ECHO = Random.new(5).bytes(200_000)
# Not a form type: Rack::MethodOverride would read the body first (stream.read
# shares rack.input's position).
call_row "read echoes a 200 KB body (spooled)", "echo", method: "post", body: ECHO,
         headers: { "Content-Type" => "application/octet-stream" },
         status: 200, bytes: ECHO.bytesize, sha256: Digest::SHA256.hexdigest(ECHO)
# heavy/call/idle has RubyIdleTimeout 1 in the fixture (conf/mod_rb-railstest.conf).
call_row "gap past RubyIdleTimeout 1 (cut off)", "idle?gap=2", status: 200, aborted: true, includes: "first",
         max_total: 2.5, log: ["RubyIdleTimeout of 1s exceeded"]

# A close inside a rescue ($! is set there) must not end the body by itself:
# call returns normally, so the response ends complete with both writes.
RESCUED = "before\nrescued: heavy/call/rescue: raised and rescued\n"
call_row "closed inside a rescue, then returns (complete)", "rescue", status: 200, bytes: RESCUED.bytesize,
         sha256: Digest::SHA256.hexdigest(RESCUED)

# Finding 34: a header name with "_" must not reach the env, or
# X_Forwarded_For would override the X-Forwarded-For a front set (the later
# one won). httpd's CGI environment and nginx drop such names too. A raw
# socket, because Net::HTTP would send both spellings as one header.
row "heavy: request header names with \"_\" stay out of the env", heavy: true do
  r = raw_exchange("GET #{BASE.path}/heavy/headers HTTP/1.1\r\nHost: #{BASE.host}\r\nConnection: close\r\n" \
                   "X-Forwarded-For: 10.0.0.1\r\nX_Forwarded_For: 6.6.6.6\r\nX_Modrb_Probe: u\r\n" \
                   "Content_Type: evil\r\nX-Modrb-Dash: d\r\n\r\n", wait: 20)
  j = (JSON.parse(r[:body].to_s) rescue {})
  bad = []
  bad << "HTTP_X_FORWARDED_FOR=#{j['HTTP_X_FORWARDED_FOR'].inspect}" unless j["HTTP_X_FORWARDED_FOR"] == "10.0.0.1"
  bad << "HTTP_X_MODRB_PROBE present" if j.key?("HTTP_X_MODRB_PROBE")
  bad << "HTTP_CONTENT_TYPE present" if j.key?("HTTP_CONTENT_TYPE")
  bad << "HTTP_X_MODRB_DASH missing" unless j["HTTP_X_MODRB_DASH"] == "d"
  [r, { status: 200, puma: { info: true }, check: ->(_) { bad.empty? || bad.join("; ") } }]
end

# Finding 37: a 1xx is never a final response. Sent with its body, a client
# takes it as interim and reads the body, a fake "HTTP/1.1 200 OK ...
# X-Smuggled: yes" response, as the next one. mod_rb answers 500 (httpd's
# page) and the body never goes out; 200 is the control (the same bytes as a
# framed body). A raw socket: Net::HTTP skips 1xx responses. Puma: INFO.
FAKE_RESPONSE = "HTTP/1.1 200 OK\r\nX-Smuggled: yes\r\nContent-Length: 4\r\n\r\nEVIL"
[100, 103, 199, 200].each do |s|
  row "heavy: app status #{s} with a body that looks like a response", heavy: true do
    r = raw_exchange("GET #{BASE.path}/heavy/status/#{s} HTTP/1.1\r\nHost: #{BASE.host}\r\nConnection: close\r\n\r\n",
                     wait: 20)
    ok = if s == 200 then r[:body] == FAKE_RESPONSE || "body #{r[:body].to_s[0, 60].inspect}"
         else !r[:body].to_s.include?("X-Smuggled") || "the app's body (X-Smuggled) was sent"
         end
    [r, { status: s == 200 ? 200 : 500, puma: { info: true }, check: ->(_) { ok } }]
  end
end

# Finding 36: hop-by-hop headers belong to the connection, which httpd frames
# and manages, so mod_rb drops the app's own (heavy/hop?h=, HopBody) with a log
# line. Requests go one after another over one raw socket (the last one closes
# it), each response read by its Content-Length; without one (an app's
# Transfer-Encoding passed through) the rest of the stream is read until the
# server stops sending. With --error-log the Transfer-Encoding row also wants
# its one warning. Puma: INFO.
def hop_read(s)
  head = s.gets("\r\n\r\n") or raise EOFError
  lines = head.split("\r\n")
  status = lines.shift[%r{\AHTTP/1\.\d (\d{3})}, 1].to_i
  headers = Hash.new { |h, k| h[k] = [] }
  lines.each { |l| k, v = l.split(":", 2); headers[k.downcase] << v.to_s.strip }
  body = +""
  if (cl = headers["content-length"].first)
    body = s.read(cl.to_i).to_s
  else
    begin
      loop { body << s.readpartial(65_536) }
    rescue EOFError, IO::TimeoutError
    end
  end
  { status: status, headers: headers, body: body }
end

def hop_exchange(hs)
  t0 = now
  s = TCPSocket.new(BASE.host, BASE.port)
  s.timeout = 5
  out = hs.each_with_index.map do |h, i|
    s.write("GET #{BASE.path}/heavy/hop?h=#{h} HTTP/1.1\r\nHost: #{BASE.host}\r\n" \
            "#{i == hs.size - 1 ? "Connection: close\r\n" : ""}\r\n")
    hop_read(s)
  rescue EOFError, Errno::ECONNRESET, Errno::ECONNABORTED, Errno::EPIPE, IO::TimeoutError
    nil
  end
  s.close
  first = out.first || { status: 0, headers: {}, body: "" }
  { status: first[:status], aborted: false, events: [], bytes: first[:body].bytesize, total: now - t0,
    headers: first[:headers], body: first[:body], responses: out }
end

HOP_DROP_LOG = /mod_rb: the app's transfer-encoding header was dropped/i
row "heavy: app Transfer-Encoding dropped, httpd frames the body", heavy: true do
  off = output_rows? ? log_size : 0
  r = hop_exchange(%w[te])
  h = r[:headers]
  ok = if h.key?("transfer-encoding") then "Transfer-Encoding #{h['transfer-encoding'].inspect} sent"
       elsif r[:body] != "0123456789" then "body #{r[:body][0, 40].inspect}"
       elsif h["content-length"] != ["10"] then "Content-Length #{h['content-length'].inspect}"
       elsif output_rows? && (n = log_since(off).grep(HOP_DROP_LOG).size) != 1 then "#{n} drop warnings (want 1)"
       else true
       end
  [r, { status: 200, puma: { info: true }, check: ->(_) { ok } }]
end

row "heavy: app Connection: close dropped, the connection stays open", heavy: true do
  r = hop_exchange(%w[conn conn])
  second = r[:responses][1]
  ok = if r[:headers].fetch("connection", []).any? { |v| v.casecmp?("close") } then "Connection: close sent"
       elsif second.nil? then "no answer to the second request on the connection"
       elsif second[:status] != 200 then "second request #{second[:status]}"
       else true
       end
  [r, { status: 200, puma: { info: true }, check: ->(_) { ok } }]
end

{ "ka" => "999", "upgrade" => "modrb-hop-test", "pconn" => "modrb-hop-test", "tecodings" => "modrb-hop-test" }
  .each do |h, mark|
  name = { "ka" => "Keep-Alive", "upgrade" => "Upgrade", "pconn" => "Proxy-Connection", "tecodings" => "TE" }[h]
  row "heavy: app #{name} header dropped", heavy: true do
    r = hop_exchange([h])
    sent = r[:headers].select { |_, vs| vs.any? { |v| v.include?(mark) } }.keys
    ok = sent.empty? || "sent: #{sent.join(', ')}"
    ok = "body #{r[:body][0, 40].inspect}" if ok == true && r[:body] != "0123456789"
    [r, { status: 200, puma: { info: true }, check: ->(_) { ok } }]
  end
end

# Finding 29: the app's stdout and stderr (heavy/output). With RubyStdout and
# RubyStderr errorlog each line is one error log entry at rb:notice, prefixed
# "mod_rb stdout: " / "mod_rb stderr: ", control characters escaped by httpd
# itself (\xHH, \r); httpd's
# own lines never come back through the capture (the loop guard). With
# inherit nothing is prefixed and stderr's lines are raw. Puma, or no
# --error-log: INFO.
OUT_P = "mod_rb stdout: "
OUT_E = "mod_rb stderr: "
OUT_NONE = { status: 0, events: [], bytes: 0 }.freeze
def output_rows? = ERRLOG && SERVER == "mod_rb"
def output_tag = "t#{Process.pid}x#{rand(1 << 30).to_s(36)}"
def log_size = File.size?(ERRLOG).to_i
def log_since(off) = File.open(ERRLOG, "rb") { |f| f.seek(off); f.read.to_s }.lines.map(&:chomp)
# Waits until every needle is in the log (stdout and stderr have a reader
# each, so their lines can arrive in either order).
def wait_log(off, needles, secs)
  needles = Array(needles)
  limit = now + secs
  loop do
    lines = log_since(off)
    return lines if needles.all? { |n| lines.any? { _1.include?(n) } } || now > limit
    sleep 0.1
  end
end
def once(lines, bad, what, &match)
  n = lines.count(&match)
  bad << "#{what}: #{n} lines (want 1)" unless n == 1
end

row "heavy: app stdout and stderr in the error log", heavy: true do
  next [OUT_NONE, { info: true }] unless output_rows?
  tag = output_tag
  off = log_size
  r = exchange("get", "/heavy/output?tag=#{tag}&long=20000")
  # inherit: stdout doesn't reach the log, only stderr's raw lines do.
  lines = wait_log(off, OUTPUT == "inherit" ? ["f29 #{tag} end"] : ["f29 #{tag} fin", "f29 #{tag} end"], 10)
  mine = lines.select { _1.include?("f29 #{tag}") || _1.match?(/#{OUT_P}x+\z/o) }
  bad = []
  if OUTPUT == "inherit"
    bad << "a prefixed line" if mine.any? { _1.include?(OUT_P) || _1.include?(OUT_E) }
    once(lines, bad, "raw stderr") { _1 == "f29 #{tag} stderr" }
    once(lines, bad, "raw stderr end") { _1 == "f29 #{tag} end" }
  else
    once(lines, bad, "puts") { _1.end_with?("#{OUT_P}f29 #{tag} puts") && _1.include?("[rb:notice]") && _1.match?(/\[pid \d+/) }
    once(lines, bad, "stderr") { _1.end_with?("#{OUT_E}f29 #{tag} stderr") }
    once(lines, bad, "logger") { _1.end_with?("#{OUT_P}f29 #{tag} logger") }
    once(lines, bad, "escapes") { _1.end_with?("#{OUT_P}f29 #{tag} esc \\x1b[31mred\\x1b[0m bell\\x07 cr\\rend") }
    once(lines, bad, "two writes") { _1.end_with?("#{OUT_P}f29 #{tag} part1 part2") }
    once(lines, bad, "child process") { _1.end_with?("#{OUT_P}f29 #{tag} child") }
    once(lines, bad, "fin") { _1.end_with?("#{OUT_P}f29 #{tag} fin") }
    once(lines, bad, "end") { _1.end_with?("#{OUT_E}f29 #{tag} end") }
    # 20,000 x after "f29 TAG long ": pieces of 7,680 bytes, in order.
    pieces = lines.filter_map { _1[/#{OUT_P}((?:f29 #{tag} long )?x+)\z/, 1] }
    joined = pieces.join
    bad << "long line: #{pieces.size} pieces, #{joined.bytesize} bytes" unless
      joined == "f29 #{tag} long #{'x' * 20_000}" && pieces.size == 3 && pieces[0..-2].all? { _1.bytesize == 7680 }
    # Each line once: 8 short lines and the long line's first piece.
    n = lines.count { _1.include?("f29 #{tag}") }
    bad << "#{n} tagged lines (want 9)" unless n == 9
  end
  # httpd's own entries never come back through the capture.
  loops = lines.count { _1.match?(/mod_rb std(?:out|err): .*\[\w+:\w+\] \[pid /) }
  bad << "#{loops} looped httpd lines" if loops > 0
  [r, { status: 200, puma: { info: true }, check: ->(_) { bad.empty? || bad.join("; ") } }]
end
row "heavy: a 1 MB burst on stdout arrives whole and in order", heavy: true do
  next [OUT_NONE, { info: true }] unless output_rows? && OUTPUT == "errorlog"
  tag = output_tag
  off = log_size
  r = exchange("get", "/heavy/output?tag=#{tag}&burst=40000", read_timeout: 120)
  lines = wait_log(off, ["f29 #{tag} fin", "f29 #{tag} end"], 60)
  nums = lines.filter_map { _1[/#{OUT_P}f29 #{tag} burst (\d+)\z/, 1]&.to_i }
  ok = nums == (0...40_000).to_a
  [r, { status: 200, check: ->(_) { ok || "#{nums.size} burst lines, #{nums.uniq.size} distinct, in order: #{nums == nums.sort}" } }]
end
# Finding 35: rack.errors kept past its request (a global; a thread). The
# late line must be logged once at server level, naming the request the
# object came from; before the finding 35 fix it went through the freed
# request record (and could name another request). Keep and use go over one
# keep-alive connection, so prefork's one child per connection holds the
# global for both. Puma ($stderr), or no --error-log: INFO.
[["kept in a global, written by a later request", "errors_keep", "late"],
 ["written from a thread after the response", "errors_thread", "thread"]].each do |name, action, word|
  row "heavy: rack.errors #{name}", heavy: true do
    next [OUT_NONE, { info: true }] unless output_rows?
    tag = output_tag
    off = log_size
    if action == "errors_keep"
      r = Net::HTTP.start(BASE.host, BASE.port, read_timeout: 60, max_retries: 0) do |conn|
        exchange("get", "/heavy/errors_keep", http: conn)
        exchange("get", "/heavy/errors_use?tag=#{tag}", http: conn)
      end
    else
      r = exchange("get", "/heavy/errors_thread?tag=#{tag}")
    end
    lines = wait_log(off, "f35 #{tag} #{word}", 10)
    want = "mod_rb: rack.errors (GET #{BASE.path}/heavy/#{action}, after its request ended): f35 #{tag} #{word}"
    bad = []
    once(lines, bad, "late line") { _1.end_with?(want) }
    bad << "a line names another request" if lines.any? { _1.include?("f35 #{tag}") && !_1.end_with?(want) }
    [r, { status: 200, check: ->(_) { bad.empty? || bad.join("; ") } }]
  end
end

# The app ends the VM right after its response (an abort_on_exception
# thread): the lines it wrote last and Ruby's report of the exception must
# reach the log before the child goes (worker/event exit(0) skips pchild's
# cleanups: the drain runs first), and a new child must answer.
row "heavy: app output before an abort (RubyAppAbort restart)", heavy: true do
  next [OUT_NONE, { info: true }] unless output_rows? && OUTPUT == "errorlog" && opts[:output_abort]
  tag = output_tag
  off = log_size
  r = exchange("get", "/heavy/output?tag=#{tag}&abort=1")
  lines = wait_log(off, "f29 #{tag} abort (RuntimeError)", 45)
  after = nil
  limit = now + 60
  until (after = (exchange("get", "/", read_timeout: 10) rescue nil)) && after[:status] == 200
    break if now > limit
    sleep 0.5
  end
  lines = log_since(off)
  bad = []
  once(lines, bad, "last line") { _1.end_with?("#{OUT_P}f29 #{tag} last") }
  bad << "no report of the thread's exception" unless lines.any? { _1.include?(OUT_E) && _1.include?("terminated with exception") }
  once(lines, bad, "the exception") { _1.include?(OUT_E) && _1.include?("f29 #{tag} abort (RuntimeError)") }
  bad << "no restart line" unless lines.any? { _1.include?("mod_rb: ") && _1.include?("restart") && !_1.include?(OUT_E) }
  bad << "then / gave #{after && after[:status]}" unless after && after[:status] == 200
  [r, { status: 200, check: ->(_) { bad.empty? || bad.join("; ") } }]
end
# Live + kill (HeavyStreamController#live_kill): the body's stream is never
# closed. mod_rb must end it at RubyTimeout with a 500; Puma never ends it
# (INFO), and its stuck request then blocks the development reload below.
# These three rows run last: under Puma they leave the app wedged.
row "heavy: Live kill (stream never closed)", heavy: true, get: "/heavy/live_kill", read_timeout: T + 10,
    mod_rb: { status: 500, max_total: T + 1.5 }, puma: { info: true }
row "heavy: after the Live kill, the app answers", heavy: true, get: "/", read_timeout: 15, status: 200
row "heavy: development reload after the Live kill", heavy: true do
  before = exchange("get", "/heavy/reload_token", read_timeout: 15)
  exchange("get", "/heavy/reload_touch", read_timeout: 15)
  r = exchange("get", "/heavy/reload_token", read_timeout: 15)
  [r, { status: 200, puma: { info: true }, check: lambda { |x|
    next "first token request: #{before[:status]}" unless before[:status] == 200
    x[:body].to_s != before[:body].to_s || "token unchanged: no reload"
  } }]
end

# Run ------------------------------------------------------------------------

counts = Hash.new(0)
puts "rows against #{BASE} (expectations: #{SERVER}#{opts[:heavy] ? ", heavy: RubyTimeout #{T}, RubyIdleTimeout #{IDLE}" : ''})"
ROWS.each do |rw|
  next if rw[:heavy] && !opts[:heavy]
  next if opts[:only] && rw[:name] !~ opts[:only]

  begin
    if rw[:flow]
      r, spec = rw[:flow].call
    else
      spec = rw[:spec]
      r = exchange("get", spec[:get], split: spec[:split], read_timeout: spec.fetch(:read_timeout, 60))
    end
    verdict, notes = judge(r, spec)
  rescue StandardError => e
    r = { status: 0, events: [], bytes: 0 }
    verdict = "FAIL"
    notes = ["#{e.class}"]
  end
  counts[verdict] += 1
  # spec[:show]: what a row prints after its result, pass or fail.
  shown = (s = spec && spec[:show] && (spec[:show].call(r) rescue nil)) ? "  [#{s}]" : ""
  printf("%-4s %-46s %s%s%s\n", verdict, rw[:name], describe(r), shown, notes.empty? ? "" : "  <- #{notes.join('; ')}")
end
puts "#{counts['PASS']} pass, #{counts['FAIL']} fail, #{counts['INFO']} info"
exit(counts["FAIL"].zero? ? 0 : 1)
