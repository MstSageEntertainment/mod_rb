# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 44: a request whose refusal is already known (the app is failed, no
# app, the VM stopping, no live worker) gets its 503 before mod_rb reads the
# body. Sends the headers of a 60 MiB upload and only its first 64 KiB, then
# waits up to 10 s for the response. Before the fix mod_rb read (and spooled)
# the body first, so no answer came while the rest was unsent. Prints one
# line; exits 0 for a 503 within 2 s with no spool file seen.
#
#   ruby test/rails/check/early_refusal.rb URL SPOOL_DIR
require "socket"
require "uri"

url = URI(ARGV.fetch(0) { abort "usage: early_refusal.rb URL SPOOL_DIR" })
spool = ARGV.fetch(1) { abort "usage: early_refusal.rb URL SPOOL_DIR" }
total = 60 << 20
piece = 64 << 10

t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
s = TCPSocket.new(url.host, url.port)
s.write("POST #{url.path} HTTP/1.1\r\nHost: #{url.host}\r\n" \
        "Content-Type: application/octet-stream\r\nContent-Length: #{total}\r\n\r\n")
begin
  s.write("\0" * piece)
rescue SystemCallError
  # the server may already have answered and closed
end
status = nil
if s.wait_readable(10)
  line = begin
    s.gets
  rescue SystemCallError
    nil
  end
  status = line && line[%r{\AHTTP/1\.\d (\d{3})}, 1]
end
secs = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
files = Dir.children(spool).grep(/\Amod_rb-/).size
s.close

puts "status #{status || 'none'} after #{format('%.2f', secs)} s with #{piece} of #{total} body bytes sent, spool files #{files}"
exit(status == "503" && secs < 2 && files.zero? ? 0 : 1)
