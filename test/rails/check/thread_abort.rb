# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Stage D, the abort_on_exception row (finding 33), RBTEST_CABLE=1 apps only:
#   ruby test/rails/check/thread_abort.rb BASE [AFTER]
# BASE is the app's root URL (…/rbtest). Prints statuses and timings only.
require "net/http"
require "json"
base = URI(ARGV.fetch(0).chomp("/") + "/")
after = (ARGV[1] || "0.3").to_f

def req(uri, method = :get)
  t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  Net::HTTP.start(uri.host, uri.port, open_timeout: 3, read_timeout: 15, max_retries: 0) do |h|
    r = method == :post ? h.post(uri.request_uri, "") : h.get(uri.request_uri)
    [r.code, r.body.to_s, ((Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0) * 1000).round]
  end
rescue StandardError => e
  [e.class.name, "", ((Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0) * 1000).round]
end

def status(base)
  code, body, = req(base + "heavy/cable/status")
  code == "200" ? JSON.parse(body).slice("threads", "pool") : code
end

puts "#{Time.now.strftime('%H:%M:%S.%L')} before: status #{status(base).inspect}"
code, body, ms = req(base + "heavy/cable/thread_abort?after=#{after}", :post)
puts "#{Time.now.strftime('%H:%M:%S.%L')} POST thread_abort -> #{code} in #{ms} ms: #{body.strip}"
sleep after + 1.5
puts "#{Time.now.strftime('%H:%M:%S.%L')} after: status #{status(base).inspect}"
codes = Array.new(10) { req(base) }
puts "#{Time.now.strftime('%H:%M:%S.%L')} 10 x GET / -> #{codes.map(&:first).tally.inspect}, ms #{codes.map(&:last).inspect}"
# three at once: every worker still serves
par = Array.new(3) { Thread.new { req(base + "heavy/slow?s=1") } }.map(&:value)
puts "#{Time.now.strftime('%H:%M:%S.%L')} 3 parallel heavy/slow?s=1 -> #{par.map(&:first).inspect}, ms #{par.map(&:last).inspect}"
puts "#{Time.now.strftime('%H:%M:%S.%L')} end: status #{status(base).inspect}"
