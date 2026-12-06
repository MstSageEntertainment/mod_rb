# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 33, one app-abort cycle (RBTEST_CABLE=1 apps only):
#   ruby test/rails/check/app_abort.rb BASE ERROR_LOG [--route R] [--after S] [--wait S]
# POSTs BASE/heavy/cable/R (default thread_abort: a thread with
# abort_on_exception that raises after S seconds; thread_exit: a thread that
# calls exit; main_raise: a thread that raises into Thread.main), then GETs BASE every 0.2 s until a 200 or --wait
# seconds (default 60) have passed. Prints the statuses seen, the time to the
# first 200, and the mod_rb and child lines the error log gained (mod_rb
# never logs values). Exits 0 whatever the outcome: the caller judges.
require "net/http"

base = URI(ARGV.fetch(0).chomp("/") + "/")
log = ARGV.fetch(1)
after = 0.3
wait = 60.0
route = "thread_abort"
args = ARGV.drop(2)
until args.empty?
  case (a = args.shift)
  when "--after" then after = Float(args.shift)
  when "--wait" then wait = Float(args.shift)
  when "--route" then route = args.shift
  else abort "unknown option #{a}"
  end
end

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

def req(uri, method = :get)
  Net::HTTP.start(uri.host, uri.port, open_timeout: 3, read_timeout: 15, max_retries: 0) do |h|
    (method == :post ? h.post(uri.request_uri, "") : h.get(uri.request_uri)).code
  end
rescue StandardError => e
  e.class.name
end

offset = File.size(log)
t0 = now
code = req(base + "heavy/cable/#{route}?after=#{after}", :post)
puts "POST #{route} -> #{code}"
sleep after + 0.2

seen = Hash.new(0)
first_ok = nil
until now - t0 > wait
  c = req(base)
  seen[c] += 1
  if c == "200"
    first_ok = now - t0
    break
  end
  sleep 0.2
end
puts "GET / until 200: #{seen.inspect}; " +
     (first_ok ? "first 200 after #{first_ok.round(1)} s" : "no 200 within #{wait.round} s")

sleep 0.5
added = File.open(log, "rb") { |f| f.seek(offset); f.read }.to_s
lines = added.lines.grep(/mod_rb: (the app|asking|ending|not loading|refused|ignored|httpd signal|loaded app|could not)|AH00(354|364|424|428|493|492|418|169)|Child process|Parent: /)
lines = lines.map { |l| l.sub(/^\[[^\]]*\] /, "").strip }
refused = lines.count { |l| l.include?("refused a request with 503") }
lines.reject! { |l| l.include?("refused a request with 503") }
puts "log:"
lines.each { |l| puts "  #{l}" }
puts "  (+ #{refused} debug line(s): refused a request with 503: the app aborted too often)" if refused.positive?
