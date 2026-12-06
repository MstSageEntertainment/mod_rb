# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# slowup.rb URL SECONDS [CLIENTS] [MB] [KIB_PER_S]: CLIENTS clients (default 3)
# POST MB MiB (default 8) each to URL at KIB_PER_S KiB/s (default 256), one
# after another, until SECONDS have passed; then prints one JSON line with
# the uploads finished, their statuses and the bytes sent. Raw sockets, so
# the pace is the client's own (Content-Length, no chunking).
require "socket"
require "json"
require "uri"

url = URI(ARGV.fetch(0))
secs = Float(ARGV.fetch(1))
clients = Integer(ARGV[2] || 3)
mb = Integer(ARGV[3] || 8)
rate = Integer(ARGV[4] || 256) * 1024
size = mb * 1024 * 1024
piece = 16 * 1024
block = Random.new(1).bytes(piece)
stop_at = Process.clock_gettime(Process::CLOCK_MONOTONIC) + secs
lock = Mutex.new
stats = { "uploads" => 0, "unfinished" => 0, "statuses" => Hash.new(0), "bytes" => 0, "errors" => Hash.new(0) }

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

threads = Array.new(clients) do
  Thread.new do
    while now < stop_at
      sent = 0
      begin
        s = TCPSocket.new(url.host, url.port)
        s.write("POST #{url.request_uri} HTTP/1.1\r\nHost: #{url.host}:#{url.port}\r\n" \
                "Content-Type: application/octet-stream\r\nContent-Length: #{size}\r\n" \
                "Connection: close\r\n\r\n")
        t0 = now
        while sent < size
          break if now >= stop_at

          n = [piece, size - sent].min
          s.write(n == piece ? block : block.byteslice(0, n))
          sent += n
          lag = t0 + sent.fdiv(rate) - now
          sleep lag if lag.positive?
        end
        if sent == size
          status = s.gets.to_s[/\AHTTP\/\S+ (\d{3})/, 1] || "none"
          lock.synchronize { stats["uploads"] += 1; stats["statuses"][status] += 1 }
        else
          lock.synchronize { stats["unfinished"] += 1 }
        end
      rescue StandardError => e
        lock.synchronize { stats["errors"][e.class.name] += 1 }
        sleep 0.5
      ensure
        lock.synchronize { stats["bytes"] += sent }
        s&.close
      end
    end
  end
end
threads.each(&:join)
puts JSON.generate(stats)
