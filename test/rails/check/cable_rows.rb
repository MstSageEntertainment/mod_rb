# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Stage D: Action Cable rows through the front.
#   ruby test/rails/check/cable_rows.rb BASE [--origin O] [--only RE] [--idle S]
#        [--inapp URL] [--cable-pidfile F --cable-start CMD]
# BASE is the app through the front (http://127.0.0.1:8110/rbtest); the
# WebSocket is BASE/cable (Puma's cable server), broadcasts are
# BASE/heavy/cable/broadcast (the mod_rb instance). --inapp is the in-app
# mount straight on the instance (C11; the instance runs with -D CABLE_INAPP).
# C9 needs --cable-pidfile and --cable-start (kills the cable server and starts
# it again). Prints PASS/FAIL/INFO/SKIP per row; exits 1 on any FAIL.
require "json"
require "net/http"
require "socket"
require "uri"
require "websocket/driver"

opts = { origin: "http://127.0.0.1:8110", only: nil, idle: 60.0, inapp: nil, pidfile: nil, start: nil }
base = nil
args = ARGV.dup
until args.empty?
  a = args.shift
  case a
  when "--origin" then opts[:origin] = args.shift
  when "--only" then opts[:only] = Regexp.new(args.shift)
  when "--idle" then opts[:idle] = Float(args.shift)
  when "--inapp" then opts[:inapp] = args.shift
  when "--cable-pidfile" then opts[:pidfile] = args.shift
  when "--cable-start" then opts[:start] = args.shift
  else base = a
  end
end
abort "usage: cable_rows.rb BASE [options]" unless base
BASE = base.chomp("/")
WS_URL = BASE.sub(/\Ahttp/, "ws") + "/cable"
OPTS = opts

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

# One Action Cable client: websocket-driver over a TCPSocket, a reader thread,
# every event into a Queue with its arrival time.
class Client
  attr_reader :url, :status, :error, :events

  def initialize(url, origin:, connect_timeout: 5)
    @url = url
    uri = URI(url)
    @sock = Socket.tcp(uri.host, uri.port, connect_timeout: connect_timeout)
    @driver = WebSocket::Driver.client(self, protocols: ["actioncable-v1-json", "actioncable-unsupported"])
    @driver.set_header("Origin", origin) if origin
    @events = Queue.new
    @driver.on(:open) { @events << [:open, now] }
    @driver.on(:message) { |e| @events << [:msg, now, JSON.parse(e.data)] }
    @driver.on(:close) { |e| @events << [:close, now, e.code, e.reason] }
    @driver.on(:error) { |e| @error = e.message; @events << [:error, now, e.message] }
    @driver.start
    @reader = Thread.new do
      loop { @driver.parse(@sock.readpartial(65_536)) }
    rescue IOError, SystemCallError, EOFError
      @events << [:eof, now]
    end
  end

  def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  def write(data) = @sock.write(data)
  def http_status = @driver.respond_to?(:status) ? @driver.status : nil

  # The next event matching the block within timeout (Action Cable pings are
  # skipped unless pings: true); nil on timeout.
  def wait(timeout, pings: false)
    deadline = now + timeout
    loop do
      left = deadline - now
      return nil if left <= 0

      ev = @events.pop(timeout: left)
      return nil unless ev
      next if !pings && ev[0] == :msg && ev[2]["type"] == "ping"
      return ev if !block_given? || yield(ev)
    end
  end

  # The welcome, or the error/close/eof that ended the handshake; nil on timeout.
  def welcome(timeout = 2) = wait(timeout) { |e| (e[0] == :msg && e[2]["type"] == "welcome") || %i[error close eof].include?(e[0]) }

  def identifier(stream) = JSON.generate({ "channel" => "EchoChannel", "stream" => stream })

  def subscribe(stream, timeout = 2)
    id = identifier(stream)
    send_json("command" => "subscribe", "identifier" => id)
    wait(timeout) { |e| e[0] == :msg && e[2]["identifier"] == id && %w[confirm_subscription reject_subscription].include?(e[2]["type"]) }
  end

  def perform(stream, action, data = {})
    send_json("command" => "message", "identifier" => identifier(stream), "data" => JSON.generate(data.merge("action" => action)))
  end

  def messages(stream, count, timeout)
    id = identifier(stream)
    got = []
    deadline = now + timeout
    while got.size < count && (left = deadline - now) > 0
      ev = wait(left) { |e| e[0] == :msg && e[2]["identifier"] == id && e[2].key?("message") }
      break unless ev

      got << [ev[1], ev[2]["message"]]
    end
    got
  end

  def send_json(h) = @driver.text(JSON.generate(h))

  def close
    @driver.close rescue nil
    @sock.close rescue nil
    @reader.join(1)
  end
end

def broadcast(stream, n)
  uri = URI("#{BASE}/heavy/cable/broadcast?stream=#{stream}&n=#{n}")
  t0 = now
  Net::HTTP.start(uri.host, uri.port, open_timeout: 5, read_timeout: 30, max_retries: 0) do |h|
    r = h.post(uri.request_uri, "")
    [r.code, now - t0, r["X-Runtime"]&.to_f]
  end
end

def get(url, headers = {})
  uri = URI(url)
  t0 = now
  Net::HTTP.start(uri.host, uri.port, open_timeout: 5, read_timeout: 30, max_retries: 0) do |h|
    r = h.get(uri.request_uri, headers)
    [r.code, now - t0, r.body.to_s]
  end
rescue StandardError => e
  [e.class.name, now - t0, ""]
end

def status = JSON.parse(get("#{BASE}/heavy/cable/status")[2]) rescue nil

def stream_name(row) = "#{row.downcase}_#{Process.pid}_#{rand(1_000_000)}"

RESULTS = Hash.new(0)
def row(name)
  return if OPTS[:only] && name !~ OPTS[:only]

  verdict, detail = yield
  RESULTS[verdict] += 1
  puts format("%-4s %-58s %s", verdict, name, detail)
  $stdout.flush
rescue StandardError => e
  RESULTS["FAIL"] += 1
  puts format("%-4s %-58s %s", "FAIL", name, "#{e.class}: #{e.message[0, 200]}")
end

def ms(s) = "#{(s * 1000).round} ms"

row("C1 handshake through the front, welcome") do
  t0 = now
  c = Client.new(WS_URL, origin: OPTS[:origin])
  w = c.welcome
  c.close
  w && w[0] == :msg ? ["PASS", "101, welcome after #{ms(w[1] - t0)}"] : ["FAIL", "no welcome: #{w.inspect} #{c.error}"]
end

row("C2 subscribe EchoChannel") do
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  r = c.subscribe(stream_name("C2"))
  c.close
  r && r[2]["type"] == "confirm_subscription" ? ["PASS", "confirm_subscription"] : ["FAIL", r.inspect]
end

row("C3 a broadcast from mod_rb reaches the subscriber") do
  s = stream_name("C3")
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  c.subscribe(s)
  t0 = now
  code, took, = broadcast(s, 1)
  got = c.messages(s, 1, 3)
  c.close
  lat = got.first && got.first[0] - t0
  if code == "200" && lat && lat < 1.0 then ["PASS", "POST #{code} in #{ms(took)}, received after #{ms(lat)}"]
  else ["FAIL", "POST #{code}, received #{got.size}, latency #{lat && ms(lat)}"]
  end
end

# Delivery order is not asserted: the cable server hands each message to its
# worker pool (actioncable channel/streams.rb:163-168, 4 threads by default),
# so the client may see them out of order; the table itself is in seq order.
row("C4 100 broadcasts in one request: all, once each") do
  s = stream_name("C4")
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  c.subscribe(s)
  t0 = now
  code, took, rt = broadcast(s, 100)
  got = c.messages(s, 101, 5)
  c.close
  seqs = got.map { |_, m| m["seq"] }
  last = got.last && got.last[0] - t0
  inv = seqs.each_cons(2).count { |a, b| b < a }
  if code == "200" && seqs.sort == (0...100).to_a then ["PASS", "POST #{code} in #{ms(took)} (app #{rt && ms(rt)}), last after #{ms(last)}; INFO: #{inv} inversions in delivery order"]
  else ["FAIL", "POST #{code}, got #{seqs.size}, dups #{seqs.size - seqs.uniq.size}, missing #{((0...100).to_a - seqs).size}"]
  end
end

row("C5 20 concurrent broadcast requests (3 workers)") do
  s = stream_name("C5")
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  c.subscribe(s)
  res = Array.new(20) { Thread.new { broadcast(s, 5) } }.map(&:value)
  got = c.messages(s, 101, 8)
  c.close
  codes = res.map(&:first).tally
  rts = res.map { |r| r[2] }.compact
  seqs = got.map { |_, m| m["seq"] }.tally
  ok = codes == { "200" => 20 } && got.size == 100 && seqs.values.uniq == [20] && rts.size == 20 && rts.max < 0.1
  [ok ? "PASS" : "FAIL", "codes #{codes}, received #{got.size}/100, app time max #{rts.max && ms(rts.max)}, total max #{ms(res.map { |r| r[1] }.max)}"]
end

row("C6 fan-out: 50 subscribers, one broadcast") do
  s = stream_name("C6")
  clients = Array.new(50) { Client.new(WS_URL, origin: OPTS[:origin]) }
  welcomed = clients.count { |c| (w = c.welcome(5)) && w[0] == :msg }
  confirmed = clients.count { |c| (r = c.subscribe(s, 5)) && r[2]["type"] == "confirm_subscription" }
  t0 = now
  code, = broadcast(s, 1)
  lats = clients.map { |c| (g = c.messages(s, 1, 3).first) && g[0] - t0 }
  clients.each(&:close)
  n = lats.compact.size
  [n == 50 && code == "200" ? "PASS" : "FAIL", "welcomed #{welcomed}, subscribed #{confirmed}, received #{n}/50, slowest #{lats.compact.max && ms(lats.compact.max)}"]
end

row("C6b 70 open connections through the front (ThreadsPerChild 64)") do
  clients = []
  70.times { clients << (Client.new(WS_URL, origin: OPTS[:origin]) rescue nil) }
  results = clients.map { |c| c && (w = c.welcome(5)) ? (w[0] == :msg ? :welcome : w[0]) : :none }
  clients.compact.each(&:close)
  t = results.tally
  first_bad = results.index { |r| r != :welcome }
  ["INFO", "#{t}; first without welcome: #{first_bad ? first_bad + 1 : '-'}"]
end

row("C7 forged Origin is refused") do
  c = Client.new(WS_URL, origin: "http://evil.example")
  w = c.welcome(3)
  c.close
  refused = w.nil? || w[0] != :msg
  [refused ? "PASS" : "FAIL", refused ? "no welcome (#{c.error || w&.first || 'timeout'})" : "welcomed"]
end

row("C8 channel actions: echo (transmit) and say (broadcast via MySQL)") do
  s = stream_name("C8")
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  c.subscribe(s)
  t0 = now
  c.perform(s, "echo", "x" => 1)
  e = c.messages(s, 1, 2).first
  t1 = now
  c.perform(s, "say", "y" => 2)
  b = c.messages(s, 1, 3).first
  c.close
  ok = e && e[1] == { "x" => 1 } && b && b[1] == { "y" => 2 }
  [ok ? "PASS" : "FAIL", "echo #{e ? ms(e[0] - t0) : 'missing'}, say #{b ? ms(b[0] - t1) : 'missing'}"]
end

row("C9 cable server killed and started again") do
  next ["SKIP", "needs --cable-pidfile and --cable-start"] unless OPTS[:pidfile] && OPTS[:start]

  s = stream_name("C9")
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  c.subscribe(s)
  pid = Integer(File.read(OPTS[:pidfile]).strip)
  t0 = now
  Process.kill(:KILL, pid)
  closed = c.wait(10) { |e| %i[close eof error].include?(e[0]) }
  c.close
  down_code, = broadcast(s, 1) # made while the cable server is down
  spawned = Process.spawn(OPTS[:start], out: File::NULL, err: File::NULL)
  Process.detach(spawned)
  c2 = nil
  w = nil
  deadline = now + 60
  while now < deadline
    begin
      c2 = Client.new(WS_URL, origin: OPTS[:origin])
      w = c2.welcome(2)
      break if w && w[0] == :msg
      c2.close
    rescue SystemCallError
      nil
    end
    sleep 0.5
  end
  back = now - t0
  r = c2&.subscribe(s)
  missed = c2 ? c2.messages(s, 1, 1).size : 0
  code, = broadcast(s, 1)
  got = c2 ? c2.messages(s, 1, 3) : []
  c2&.close
  ok = closed && w && w[0] == :msg && r && r[2]["type"] == "confirm_subscription" && got.size == 1
  [ok ? "PASS" : "FAIL", "client saw #{closed&.first || 'nothing'} after #{closed ? ms(closed[1] - t0) : '-'}; welcome again after #{ms(back)}; next broadcast #{code}, received #{got.size}. INFO: broadcast while down #{down_code}, delivered after reconnect: #{missed}"]
end

row("C10 idle #{OPTS[:idle].round} s with Action Cable's pings, through the front") do
  c = Client.new(WS_URL, origin: OPTS[:origin])
  c.welcome
  pings = 0
  deadline = now + OPTS[:idle]
  ended = nil
  while (left = deadline - now) > 0
    ev = c.wait(left, pings: true)
    break unless ev
    if ev[0] == :msg && ev[2]["type"] == "ping" then pings += 1
    elsif %i[close eof error].include?(ev[0]) then ended = ev; break
    end
  end
  s = stream_name("C10")
  r = ended ? nil : c.subscribe(s)
  c.close
  ok = ended.nil? && r && pings >= (OPTS[:idle] / 3 - 2)
  [ok ? "PASS" : "FAIL", "#{pings} pings, #{ended ? "ended: #{ended.first}" : 'still open, subscribe ok'}"]
end

row("C11 a WebSocket upgrade to the in-app mount on mod_rb") do
  next ["SKIP", "needs --inapp (instance with -D CABLE_INAPP)"] unless OPTS[:inapp]

  before = status
  t0 = now
  c = Client.new(OPTS[:inapp].sub(/\Ahttp/, "ws"), origin: OPTS[:origin])
  w = c.welcome(8)
  took = now - t0
  c.close
  nxt = get("#{BASE}/")
  after = status
  ["INFO", "handshake: #{c.error || w&.first || 'timeout'} after #{ms(took)}; next GET / #{nxt[0]} in #{ms(nxt[1])}; threads #{before&.dig('threads')} -> #{after&.dig('threads')}"]
end

row("C12 Upgrade headers on an ordinary mod_rb route") do
  hdrs = { "Connection" => "Upgrade", "Upgrade" => "websocket", "Sec-WebSocket-Version" => "13", "Sec-WebSocket-Key" => "dGhlIHNhbXBsZSBub25jZQ==" }
  front = get("#{BASE}/", hdrs)
  direct_url = OPTS[:inapp] ? OPTS[:inapp].sub(%r{/cable_inapp\z}, "/") : nil
  direct = direct_url ? get(direct_url, hdrs) : nil
  ok = front[0] == "200" && (direct.nil? || direct[0] == "200")
  [ok ? "PASS" : "FAIL", "front #{front[0]}#{direct ? ", instance #{direct[0]}" : ''}"]
end

row("C13 solid_cable retention: 1,000 broadcasts, then autotrim") do
  s = stream_name("C13")
  m0 = status&.dig("messages")
  code, took, = broadcast(s, 1000)
  sleep 2
  m1 = status&.dig("messages")
  sleep 62 # message_retention 1.minute
  broadcast(s, 10) # trims run on writes
  sleep 3
  m2 = status&.dig("messages")
  ["INFO", "POST #{code} in #{ms(took)}; messages #{m0} -> #{m1} after the 1,000 -> #{m2} 65 s later (after 10 more)"]
end

puts RESULTS.sort.map { |k, v| "#{v} #{k.downcase}" }.join(", ")
exit(RESULTS["FAIL"].zero? ? 0 : 1)
