# frozen_string_literal: true

# Rows for the mod_rb test app: one request (or a short flow) per feature,
# each with its expected result. Plain Ruby, no gems, HTTP/1.1 (Net::HTTP).
#
#   ruby check/rows.rb BASE [--server mod_rb|puma] [--heavy] [--only REGEX]
#                           [--timeout SECS] [--idle SECS]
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

$stdout.sync = true

opts = { server: "mod_rb", heavy: false, only: nil, timeout: 5.0, idle: 3.0 }
OptionParser.new do |o|
  o.on("--server NAME") { |v| opts[:server] = v }
  o.on("--heavy") { opts[:heavy] = true }
  o.on("--only REGEX") { |v| opts[:only] = Regexp.new(v) }
  o.on("--timeout SECS", Float) { |v| opts[:timeout] = v }
  o.on("--idle SECS", Float) { |v| opts[:idle] = v }
end.parse!
BASE = URI(ARGV.fetch(0) { abort "usage: ruby check/rows.rb BASE [options]" }.chomp("/"))
SERVER = opts[:server]
T = opts[:timeout]
IDLE = opts[:idle]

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
def exchange(method, path, headers: {}, body: nil, body_stream: nil, form: nil, jar: nil, split: nil, read_timeout: 60)
  uri = URI("#{BASE}#{path}")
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
  Net::HTTP.start(uri.host, uri.port, use_ssl: uri.scheme == "https", read_timeout: read_timeout,
                  max_retries: 0) do |http|
    http.request(req) do |res|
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
        end
      rescue EOFError, Net::ReadTimeout, Errno::ECONNRESET, Net::HTTPBadResponse
        r[:aborted] = true
      end
    end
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
# Rails sets no Content-Length on these; Puma computes one. mod_rb sends a
# to_path body chunked until step 5c, and a one-chunk to_ary body with
# Content-Length only if its end reaches the handler before the commit does.
row "send_file 1 MiB (to_path)", get: "/file/small", status: 200, bytes: 1 << 20, sha256: fixture_sha(1 << 20),
    puma: { framing: :length }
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
row "heavy: send_data 100 MB", heavy: true, get: "/heavy/huge_data/100", status: 200,
    bytes: 100 << 20, sha256: fixture_sha(100 << 20)
row "heavy: send_file 100 MB", heavy: true, get: "/heavy/huge_file/100", status: 200,
    bytes: 100 << 20, sha256: fixture_sha(100 << 20), puma: { framing: :length }
row "heavy: SSE, 4 events 1 s apart", heavy: true, get: "/heavy/sse_long?n=4&gap=1", split: /\n\n/,
    status: 200, framing: :chunked, events: { n: 4, gap: 1.0 }
row "heavy: raw body, chunked 50 MB", heavy: true do
  data = Random.new(5).bytes(50 << 20)
  r = exchange("post", "/heavy/raw", headers: { "Content-Type" => "application/octet-stream" }, body_stream: StringIO.new(data))
  j = json_of(r)
  [r, { status: 200, check: ->(_) { (j["size"] == data.bytesize && j["sha256"] == Digest::SHA256.hexdigest(data)) || "got #{j['size']}" } }]
end
row "heavy: after the kill, the app still answers", heavy: true, get: "/", status: 200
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
  printf("%-4s %-46s %s%s\n", verdict, rw[:name], describe(r), notes.empty? ? "" : "  <- #{notes.join('; ')}")
end
puts "#{counts['PASS']} pass, #{counts['FAIL']} fail, #{counts['INFO']} info"
exit(counts["FAIL"].zero? ? 0 : 1)
