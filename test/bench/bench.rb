# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# bench.rb: the mod_rb benchmark driver (v1 gate item 4).
#   ruby bench.rb win|linux [--dry] [--setups A,B,C,P,D] [--routes rack,hello,...]
#        [--conc 1,3,12,48] [--rounds N] [--warm S] [--run S] [--setup-warm S] [--tag NAME]
# Setups: A mod_rb in-process, B front -> mod_rb instance, C front -> Puma,
# P Puma direct, D (linux) Apache + Passenger. Every app runs 3 threads
# (Passenger: 3 processes x 1). Routes: rack (answered before Rails), hello,
# json, view (render/4), mb1 (data/1024), upload (POST raw, 10 MB, c=3 only),
# slow (hello at c=3 while 3 clients upload 8 MiB at 256 KiB/s).
# Every run starts with a check: each setup, every route preflighted (Net::HTTP
# and oha), one hello cell at c=3; its verdict opens the log. --dry: the check only.
# Guards: refuses to start, and stops before a cell, if the other platform's
# driver runs; never starts a cell that would overlap 12:20-12:45 up to
# 2026-12-11 (the soak's daily run; waits instead); waits for the host's CPU
# to be under 10 % before each cell; talks only to 8130-8134.
require "json"
require "net/http"
require "fileutils"
require "digest"
require "date"
require "socket"

PLAT = ARGV.shift
abort "usage: ruby bench.rb win|linux [options]" unless %w[win linux].include?(PLAT)
WIN = PLAT == "win"
HERE = File.expand_path(__dir__)
CONF_DIR = File.expand_path("../../conf", HERE)
REPO = File.expand_path("../..", HERE)

opt = { setups: nil, routes: %w[rack hello json view mb1 upload slow], conc: [1, 3, 12, 48],
        rounds: 3, warm: 10, run: 60, setup_warm: 30, tag: "full", load_wait: 3600 }
until ARGV.empty?
  case (a = ARGV.shift)
  when "--dry" then opt.merge!(rounds: 0, tag: "dry")
  when "--setups" then opt[:setups] = ARGV.shift.split(",")
  when "--routes" then opt[:routes] = ARGV.shift.split(",")
  when "--conc" then opt[:conc] = ARGV.shift.split(",").map { Integer(_1) }
  when "--rounds" then opt[:rounds] = Integer(ARGV.shift)
  when "--warm" then opt[:warm] = Integer(ARGV.shift)
  when "--run" then opt[:run] = Integer(ARGV.shift)
  when "--setup-warm" then opt[:setup_warm] = Integer(ARGV.shift)
  when "--tag" then opt[:tag] = ARGV.shift
  when "--load-wait" then opt[:load_wait] = Integer(ARGV.shift)
  else abort "unknown option #{a}"
  end
end

if WIN
  HTTPD = "C:/opt/httpd/current/bin/httpd.exe"
  OHA = "C:/opt/oha/1.17.0/oha.exe"
  RUBY = "C:/opt/ruby/4.0.9/bin/ruby.exe"
  APP = "#{REPO}/test/rails"
  MODRB = "#{REPO}/build/mod_rb.so"
  SPOOL = "#{REPO}/build/spool"
  ROOT = "C:/var/log/mod_rb-bench"
  SHARED = ROOT
  PWSH = "pwsh"
  CONF = { inst: "#{CONF_DIR}/mod_rb-bench-win-instance.conf", front: "#{CONF_DIR}/mod_rb-bench-win-front.conf" }
  APP_ENV = {}
else
  H = ENV.fetch("HOME")
  HTTPD_ROOT = "#{H}/opt/httpd-2.4.69"
  HTTPD = "#{HTTPD_ROOT}/bin/httpd"
  OHA = "#{H}/opt/oha/1.17.0/oha"
  RUBY = "#{H}/.local/share/mise/installs/ruby/4.0.9/bin/ruby"
  APP = "#{H}/bench/rails"
  MODRB = "#{H}/build/mod_rb-linux/mod_rb.so"
  SPOOL = "#{H}/bench/spool"
  ROOT = "#{H}/bench/results"
  SHARED = "/mnt/c/var/log/mod_rb-bench"
  PWSH = "/mnt/c/Program Files/PowerShell/7/pwsh.exe"
  CONF = { inst: "#{CONF_DIR}/mod_rb-bench-linux-instance.conf", front: "#{CONF_DIR}/mod_rb-bench-linux-front.conf",
           passenger: "#{CONF_DIR}/mod_rb-bench-linux-passenger.conf" }
  APP_ENV = { "BUNDLE_PATH" => "#{H}/.cache/rbtest-bundle" }
  PASSENGER = "#{H}/.cache/bench-gems/gems/passenger-6.2.2"
end
BUNDLE = "#{File.dirname(RUBY)}/bundle"
PORTS = [8130, 8131, 8132, 8133, 8134].freeze

SETUPS = {
  "A" => { base: "http://127.0.0.1:8133/rbtest", parts: [[:httpd, :inst, %w[INPROC], "A.pid", 8133]] },
  "B" => { base: "http://127.0.0.1:8130/rbtest",
           parts: [[:httpd, :inst, [], "B-instance.pid", 8131], [:httpd, :front, [], "front.pid", 8130]] },
  "C" => { base: "http://127.0.0.1:8130/rbtest",
           parts: [[:puma, 8132], [:httpd, :front, %w[TO_PUMA], "front.pid", 8130]] },
  "P" => { base: "http://127.0.0.1:8132", parts: [[:puma, 8132]] },
  "D" => { base: "http://127.0.0.1:8134/rbtest", parts: [[:httpd, :passenger, [], "D.pid", 8134]], linux: true },
  # Like for like against D: 3 event children, RubyThreads 1 each (run only
  # when named with --setups).
  "A3" => { base: "http://127.0.0.1:8133/rbtest", parts: [[:httpd, :inst, %w[INPROC A3], "A.pid", 8133]], linux: true,
            extra: true, children: 3 }
}.freeze
ROUTES = {
  "rack" => "/bench/rack", "hello" => "/bench/hello", "json" => "/bench/json",
  "view" => "/render/4", "mb1" => "/data/1024", "upload" => "/raw", "slow" => "/bench/hello"
}.freeze

setups = opt[:setups] || SETUPS.keys.reject { |k| (SETUPS[k][:linux] && WIN) || SETUPS[k][:extra] }
setups.each { |s| abort "unknown setup #{s}" unless SETUPS[s] && !(SETUPS[s][:linux] && WIN) }
opt[:routes].each { |r| abort "unknown route #{r}" unless ROUTES[r] }

RUN_ID = "#{Time.now.strftime('%Y%m%d-%H%M%S')}-#{PLAT}-#{opt[:tag]}"
OUT = "#{ROOT}/#{RUN_ID}"
FileUtils.mkdir_p(OUT)
ENV["BENCH_OUT"] = OUT
ENV["BENCH_CONF"] = CONF_DIR
# The paths the confs take from the environment (no machine paths in conf/).
ENV["BENCH_APP"] = APP
ENV["BENCH_MODULE"] = MODRB
ENV["BENCH_SPOOL"] = SPOOL
unless WIN
  ENV["BENCH_HTTPD_ROOT"] = HTTPD_ROOT
  ENV["BENCH_BUNDLE"] = APP_ENV.fetch("BUNDLE_PATH")
  ENV["BENCH_RUBY"] = RUBY
  ENV["BENCH_PASSENGER"] = PASSENGER
end
LOG = File.open("#{OUT}/driver.log", "a")
LOG.sync = true

def say(msg)
  line = "#{Time.now.strftime('%H:%M:%S')} #{msg}"
  puts line
  LOG.puts line
end

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

def pwsh(script)
  IO.popen([PWSH, "-NoProfile", "-NonInteractive", "-Command", script], err: File::NULL, &:read).to_s.strip
end

# --- guards -----------------------------------------------------------------
LOCK = "#{SHARED}/driver.lock"
SOAK_LAST_DAY = Date.new(2026, 12, 11)

def other_driver_running?
  if WIN
    system("wsl.exe", "-d", "archlinux", "--", "pgrep", "-f", "bench\\.rb linux", out: File::NULL, err: File::NULL)
  else
    pwsh("@(Get-CimInstance Win32_Process | Where-Object { $_.Name -eq 'ruby.exe' -and $_.CommandLine -match 'bench\\.rb\\s+win' }).Count").to_i.positive?
  end
end

def check_other!
  return unless other_driver_running?

  say "the other platform's driver is running; stopping (the two never overlap)"
  raise SystemExit, 2
end

# The soak's daily run (12:30) gets 12:20-12:45 to itself up to 2026-12-11.
# Returns the end of a window that [now, now + secs] would overlap, or nil.
def soak_window(secs)
  t = Time.now
  ((t.to_date)..((t + secs).to_date)).each do |d|
    next if d > SOAK_LAST_DAY

    ws = Time.new(d.year, d.month, d.day, 12, 20, 0)
    we = Time.new(d.year, d.month, d.day, 12, 45, 0)
    return [ws, we] if t < we && t + secs > ws
  end
  nil
end

def soak_wait(secs)
  while (w = soak_window(secs))
    say "soak window #{w[0].strftime('%H:%M')}-#{w[1].strftime('%H:%M')}: waiting until #{(w[1] + 5).strftime('%H:%M:%S')}"
    sleep([(w[1] + 5) - Time.now, 1].max)
  end
end

# --- the machine-wide timing lock -------------------------------------------
# C:\var\lock\timing.lock, shared by every session that times anything on
# this machine; WSL takes the same file through /mnt/c. Taken by creating the
# file with O_CREAT|O_EXCL, which is atomic on NTFS and through WSL's drvfs
# (CreateFile CREATE_NEW); flock isn't used because it doesn't cross the
# WSL/Windows boundary. Held for one cell (warm-up through measurement),
# released between cells. Contents, one line:
#   session=<name> pid=<pid> platform=<win|wsl> since=<time>
# A holder's line is logged as it stands (whatever another session wrote). A
# lock left by a dead bench.rb (its own format, pid gone) is removed; any
# other lock is waited for, never removed, and the wait doesn't count
# against the load guard (the guard runs after the lock is taken).
TIMING_LOCK = WIN ? "C:/var/lock/timing.lock" : "/mnt/c/var/lock/timing.lock"
LOCK_LINE = "session=mod_rb-bench:#{RUN_ID} pid=#{Process.pid} platform=#{WIN ? 'win' : 'wsl'}"

def timing_lock_holder
  File.read(TIMING_LOCK).strip
rescue SystemCallError
  nil
end

def dead_bench_lock?(holder)
  m = holder.match(/\Asession=mod_rb-bench:\S+ pid=(\d+) platform=(win|wsl)\b/) or return false
  pid = m[1]
  alive = if m[2] == (WIN ? "win" : "wsl")
            WIN ? !pwsh("Get-Process -Id #{pid} -ErrorAction SilentlyContinue").empty? : File.exist?("/proc/#{pid}")
          elsif WIN
            system("wsl.exe", "-d", "archlinux", "--", "kill", "-0", pid, out: File::NULL, err: File::NULL)
          else
            !pwsh("Get-Process -Id #{pid} -ErrorAction SilentlyContinue").empty?
          end
  !alive
end

def timing_lock_acquire
  FileUtils.mkdir_p(File.dirname(TIMING_LOCK))
  waited = nil
  logged = nil
  loop do
    begin
      File.open(TIMING_LOCK, File::WRONLY | File::CREAT | File::EXCL) do |f|
        f.write("#{LOCK_LINE} since=#{Time.now.strftime('%FT%T%z')}\n")
      end
      say "  timing lock taken after waiting #{(now - waited).round} s" if waited
      return
    rescue Errno::EEXIST, Errno::EACCES
      holder = timing_lock_holder
      if holder.nil? || holder.empty? # being written or being removed
        sleep 0.2
        next
      end
      if dead_bench_lock?(holder)
        say "  timing lock: removing a dead bench driver's lock (#{holder})"
        File.delete(TIMING_LOCK) rescue nil
        next
      end
      waited ||= now
      if logged.nil? || now - logged >= 300
        say "  timing lock held by #{holder}; waiting"
        logged = now
      end
      sleep 5
    end
  end
end

def timing_lock_release
  File.delete(TIMING_LOCK) if timing_lock_holder.to_s.start_with?("#{LOCK_LINE} ")
rescue SystemCallError
  nil
end

# Takes the lock for one timed piece of work, outside the soak window: if
# waiting for the lock pushed the work into the window, it lets go and waits.
def timed(secs)
  loop do
    soak_wait(secs)
    check_other!
    timing_lock_acquire
    break unless soak_window(secs)

    timing_lock_release
  end
  yield
ensure
  timing_lock_release
end

# The host's CPU (Windows counters; WSL's VM is part of the host) over 5 s.
def load_sample
  j = pwsh(<<~PS)
    $n = (Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
    $s = (Get-Counter '\\Processor(_Total)\\% Processor Time','\\Process(*)\\% Processor Time' -SampleInterval 5 -MaxSamples 1 -ErrorAction SilentlyContinue).CounterSamples
    $t = ($s | Where-Object { $_.Path -like '*processor(_total)*' }).CookedValue
    $p = $s | Where-Object { $_.Path -like '*\\process(*' -and $_.InstanceName -notin '_total','idle' } |
         Sort-Object CookedValue -Descending | Select-Object -First 5 |
         ForEach-Object { @{ name = $_.InstanceName; pct = [math]::Round($_.CookedValue / $n, 1) } }
    @{ total = [math]::Round($t, 1); top = @($p) } | ConvertTo-Json -Compress -Depth 3
  PS
  JSON.parse(j)
rescue JSON::ParserError
  { "total" => 100.0, "top" => [], "error" => j[0, 200] }
end

# Two samples, 5 s apart; nil if the host stays at 10 % or more (the last
# busy sample is kept for the log).
def load_ok!
  2.times do |i|
    l = load_sample
    return l if l["total"] < 10.0

    $last_busy = l
    sleep 5 if i.zero?
  end
  nil
end

def busy_text(l) = "host CPU #{l['total']} % (top: #{l['top'].map { |x| "#{x['name']} #{x['pct']}" }.join(', ')})"

LOAD_WAIT_MAX = 3600 # per cell, then the cell is skipped

# --- processes ----------------------------------------------------------------
def port_open?(port)
  TCPSocket.new("127.0.0.1", port).close
  true
rescue SystemCallError
  false
end

def wait_200(url, secs)
  t = now
  until now - t > secs
    begin
      return true if Net::HTTP.get_response(URI(url)).code == "200"
    rescue StandardError
      nil
    end
    sleep 0.5
  end
  false
end

def pid_alive?(pid)
  WIN ? !pwsh("Get-Process -Id #{pid} -ErrorAction SilentlyContinue").empty? : File.exist?("/proc/#{pid}")
end

def start_part(part, name)
  kind = part[0]
  if kind == :puma
    env = { "RAILS_ENV" => "development", "RAILS_RELATIVE_URL_ROOT" => "/rbtest" }.merge(APP_ENV)
    pid = spawn(env, RUBY, BUNDLE, "exec", "puma", "-b", "tcp://127.0.0.1:#{part[1]}", "-t", "3:3", "-w", "0",
                "-e", "development", "-C", "#{HERE}/puma.rb", "config.ru", chdir: APP, out: "#{OUT}/#{name}-puma.log", err: [:child, :out],
                unsetenv_others: false)
    { kind: :puma, pid: pid, port: part[1] }
  else
    _, conf, defs, pidfile, port = part
    d = defs.flat_map { ["-D", _1] }
    ok = system(HTTPD, "-t", "-f", CONF.fetch(conf), *d, out: File::NULL, err: "#{OUT}/#{name}-configtest.log")
    raise "config test failed: #{conf} #{defs.join(' ')}" unless ok

    pf = "#{OUT}/#{pidfile}"
    File.delete(pf) if File.exist?(pf)
    if WIN
      pid = spawn(HTTPD, "-f", CONF.fetch(conf), *d, out: "#{OUT}/#{name}-httpd.log", err: [:child, :out])
    else
      system(HTTPD, "-f", CONF.fetch(conf), *d, "-k", "start")
      t = now
      sleep 0.2 until File.exist?(pf) || now - t > 30
      pid = File.read(pf).to_i
    end
    { kind: :httpd, pid: pid, port: port, conf: conf, defs: d }
  end
end

def stop_part(h)
  if h[:kind] == :puma
    Process.kill(WIN ? :KILL : :TERM, h[:pid]) rescue nil
    Process.wait(h[:pid]) rescue nil
  elsif WIN
    pwsh("$e=[System.Threading.EventWaitHandle]::OpenExisting('ap#{h[:pid]}_shutdown'); [void]$e.Set(); $e.Dispose()")
    t = now
    sleep 0.3 while Process.wait(h[:pid], Process::WNOHANG).nil? && now - t < 60
  else
    system(HTTPD, "-f", CONF.fetch(h[:conf]), *h[:defs], "-k", "stop")
    t = now
    sleep 0.3 while File.exist?("/proc/#{h[:pid]}") && now - t < 60
  end
  t = now
  sleep 0.3 while port_open?(h[:port]) && now - t < 30
end

def start_setup(name)
  busy = PORTS.select { port_open?(_1) }
  raise "ports in use before #{name}: #{busy.join(', ')}" unless busy.empty?

  log = "#{APP}/log/development.log"
  File.truncate(log, 0) if File.exist?(log)
  handles = []
  elog = "#{OUT}/A_error.log"
  elog_at = File.exist?(elog) ? File.size(elog) : 0
  SETUPS[name][:parts].each do |part|
    h = start_part(part, name)
    handles << h
    path = part[0] == :puma ? "" : (part[1] == :front ? "/rbtest" : "/rbtest")
    url = "http://127.0.0.1:#{h[:port]}#{path}/bench/rack"
    raise "#{name}: #{url} not answering 200" unless wait_200(url, 180)
  end
  if (want = SETUPS[name][:children])
    # Every child must exist and have loaded the app before measuring.
    t = now
    loop do
      kids = Dir["/proc/[0-9]*/stat"].count { (File.read(_1).split(") ", 2)[1].split[1].to_i rescue 0) == handles[0][:pid] }
      apps = File.binread(elog)[elog_at..].to_s.scan("mod_rb: loaded app from").size
      if kids == want && apps == want
        say "  #{name}: #{kids} children, #{apps} loaded apps (error log)"
        break
      end
      raise "#{name}: #{kids} children, #{apps} loaded apps after 180 s (want #{want})" if now - t > 180
      sleep 1
    end
  end
  handles
rescue StandardError
  handles&.reverse_each { stop_part(_1) }
  raise
end

# Every process of a setup: the roots and their descendants (and, for
# Passenger, its agents and their descendants). memory in bytes, cpu in s.
def sample(handles)
  roots = handles.map { _1[:pid] }
  if WIN
    j = pwsh(<<~PS)
      $all = Get-CimInstance Win32_Process
      $set = [System.Collections.Generic.HashSet[int]]::new()
      foreach ($r in @(#{roots.join(',')})) { [void]$set.Add($r) }
      do { $added = $false
        foreach ($p in $all) { if ($set.Contains([int]$p.ParentProcessId) -and $set.Add([int]$p.ProcessId)) { $added = $true } }
      } while ($added)
      @($all | Where-Object { $set.Contains([int]$_.ProcessId) } | ForEach-Object {
        @{ pid = $_.ProcessId; ppid = $_.ParentProcessId; name = $_.Name; ws = $_.WorkingSetSize;
           priv = $_.PrivatePageCount; cpu = ($_.KernelModeTime + $_.UserModeTime) / 1e7 } }) | ConvertTo-Json -Compress
    PS
    list = JSON.parse(j.empty? ? "[]" : j)
    list = [list] if list.is_a?(Hash)
    list
  else
    hz = 100.0
    procs = Dir["/proc/[0-9]*"].filter_map do |d|
      st = File.read("#{d}/stat") rescue next
      rest = st[(st.rindex(")") + 2)..].split
      { "pid" => d[6..].to_i, "ppid" => rest[1].to_i, "name" => st[/\((.*)\)/m, 1],
        "cmd" => (File.read("#{d}/cmdline").tr("\0", " ") rescue ""),
        "cpu" => (rest[11].to_i + rest[12].to_i) / hz }
    end
    set = roots.to_set
    procs.each { |p| set << p["pid"] if p["cmd"] =~ /Passenger/ && p["cmd"] !~ /bench\.rb/ } if handles.any? { _1[:conf] == :passenger }
    loop do
      added = procs.select { set.include?(_1["ppid"]) && !set.include?(_1["pid"]) }
      break if added.empty?

      added.each { set << _1["pid"] }
    end
    procs.select { set.include?(_1["pid"]) }.map do |p|
      s = File.read("/proc/#{p['pid']}/status") rescue ""
      r = File.read("/proc/#{p['pid']}/smaps_rollup") rescue ""
      p.merge("rss" => s[/VmRSS:\s+(\d+)/, 1].to_i * 1024, "hwm" => s[/VmHWM:\s+(\d+)/, 1].to_i * 1024,
              "pss" => r[/^Pss:\s+(\d+)/, 1].to_i * 1024)
    end
  end
end

def mem_total(s) = s.sum { WIN ? _1["priv"].to_i : _1["rss"].to_i }
def pss_total(s) = s.sum { _1["pss"].to_i }

def cpu_delta(a, b)
  before = a.to_h { [_1["pid"], _1["cpu"].to_f] }
  b.sum { _1["cpu"].to_f - before.fetch(_1["pid"], 0.0) }
end

# --- oha ------------------------------------------------------------------------
# HTTP/1.1 with keep-alive on every setup (ab's HTTP/1.0 cost Passenger its
# keep-alive on chunked Rails responses). Pinned at 4 worker threads; a cell
# whose client used more than 80 % of those 4 cores is flagged client-bound.
OHA_THREADS = 4

def oha(url, c, secs, stem, post: nil, n: nil)
  args = ["--no-tui", "--worker-threads", OHA_THREADS.to_s, "-c", c.to_s, "-t", "60s", "--output-format", "json"]
  args += n ? ["-n", n.to_s] : ["-z", "#{secs}s", "-w"]
  args += ["-m", "POST", "-D", post, "-T", "application/octet-stream"] if post
  args << url
  if WIN
    cpu = pwsh("$p = Start-Process -FilePath '#{OHA}' -ArgumentList '#{args.join(' ')}' -NoNewWindow -PassThru " \
               "-RedirectStandardOutput '#{stem}.oha.json' -RedirectStandardError '#{stem}.err'; $null = $p.Handle; " \
               "$p.WaitForExit(); [Console]::Out.Write($p.TotalProcessorTime.TotalSeconds)").to_f
  else
    t0 = Process.times
    pid = spawn(OHA, *args, out: "#{stem}.oha.json", err: "#{stem}.err")
    Process.wait(pid)
    t1 = Process.times
    cpu = (t1.cutime + t1.cstime) - (t0.cutime + t0.cstime)
  end
  r = parse_oha(stem)
  cores = r["secs"].positive? ? cpu / r["secs"] : 0.0
  r.merge("client_cpu_s" => cpu.round(2), "client_cores" => cores.round(2),
          "client_bound" => cores > 0.8 * OHA_THREADS)
end

def parse_oha(stem)
  j = (JSON.parse(File.read("#{stem}.oha.json")) rescue {})
  s = j["summary"] || {}
  lp = j["latencyPercentiles"] || {}
  codes = j["statusCodeDistribution"] || {}
  errs = j["errorDistribution"] || {}
  ms = ->(v) { v && (v * 1000).round(2) }
  {
    "complete" => codes.values.sum, "failed" => errs.values.sum, "errors" => errs, "statuses" => codes,
    "non2xx" => codes.reject { |k, _| k.start_with?("2") }.values.sum,
    "secs" => s["total"].to_f.round(3), "rps" => s["requestsPerSec"].to_f.round(1),
    "p50" => ms[lp["p50"]], "p95" => ms[lp["p95"]], "p99" => ms[lp["p99"]], "max" => ms[s["slowest"]],
    "client_error" => (File.read("#{stem}.err").strip rescue "")[0, 300]
  }
end

# --- preflight ------------------------------------------------------------------
UPLOAD = "#{ROOT}/upload-10m.bin"
unless File.exist?(UPLOAD) && File.size(UPLOAD) == 10_000_000
  File.binwrite(UPLOAD, Random.new(7).bytes(10_000_000))
end

# One request with Net::HTTP (status, framing, size), then a few through oha
# (the client every cell uses): the route passes if all are 200 with no error.
def preflight(base, route, dir)
  uri = URI(base + ROUTES[route])
  one = Net::HTTP.start(uri.host, uri.port, read_timeout: 60) do |h|
    r = if route == "upload"
          h.post(uri.request_uri, File.binread(UPLOAD), "Content-Type" => "application/octet-stream")
        else
          h.get(uri.request_uri)
        end
    { "status" => r.code, "content_length" => r["content-length"],
      "chunked" => r["transfer-encoding"].to_s.match?(/chunked/i), "bytes" => r.body.to_s.bytesize }
  end
  o = oha(base + ROUTES[route], 1, nil, "#{dir}/preflight-#{route}", post: route == "upload" ? UPLOAD : nil,
          n: route == "upload" ? 2 : 10)
  one.merge("oha_statuses" => o["statuses"], "oha_errors" => o["errors"],
            "ok" => one["status"] == "200" && o["statuses"].keys == ["200"] && o["failed"].zero?)
rescue StandardError => e
  { "status" => e.class.name, "ok" => false }
end

# --- versions -------------------------------------------------------------------
def versions
  lock = File.read("#{APP}/Gemfile.lock")
  gem_v = ->(g) { lock[/^    #{g} \(([^)]+)\)/, 1] }
  hv = `"#{HTTPD}" -V 2>&1`
  v = {
    "platform" => PLAT, "run_id" => RUN_ID, "started" => Time.now.to_s,
    "ruby" => `"#{RUBY}" -v`.strip,
    "railties" => gem_v["railties"], "actionpack" => gem_v["actionpack"], "rack" => gem_v["rack"], "puma" => gem_v["puma"],
    "httpd" => hv[/Server version:\s*(.*)/, 1], "apr" => hv[/Server loaded:\s*(.*)/, 1], "mpm" => hv[/Server MPM:\s*(.*)/, 1],
    "client" => `"#{OHA}" --version`.strip, "client_sha256" => Digest::SHA256.file(OHA).hexdigest,
    "client_worker_threads" => OHA_THREADS,
    "mod_rb_svnversion" => (IO.popen(["svnversion", REPO], err: File::NULL, &:read).strip rescue "?"),
    "mod_rb_so" => MODRB, "mod_rb_sha256" => Digest::SHA256.file(MODRB).hexdigest,
    "app" => APP, "rails_env" => "development", "threads" => "3 per setup (RubyThreads 3, Puma -t 3:3; D: 3 processes x 1; A3: 3 children x RubyThreads 1)",
    # Requests per keep-alive connection, read from the files the servers load.
    "keepalive" => CONF.to_h { |k, f| ["httpd #{File.basename(f)}", "MaxKeepAliveRequests #{File.read(f)[/^MaxKeepAliveRequests\s+(\d+)/, 1] || File.read("#{CONF_DIR}/mod_rb-bench-linux-common.conf")[/^MaxKeepAliveRequests\s+(\d+)/, 1]} (0 = unlimited)"] }
                    .merge("puma" => "#{File.read("#{HERE}/puma.rb")[/^max_keep_alive\s+(.*)$/, 1]} (test/bench/puma.rb; Puma's default 999)")
  }
  if WIN
    v["os"] = pwsh("(Get-CimInstance Win32_OperatingSystem).Caption + ' ' + [Environment]::OSVersion.Version")
    v["cpu"] = pwsh("(Get-CimInstance Win32_Processor).Name")
  else
    v["os"] = "WSL #{`uname -r`.strip}"
    v["cpu"] = File.read("/proc/cpuinfo")[/model name\s*:\s*(.*)/, 1]
    v["passenger"] = IO.popen({ "GEM_HOME" => "#{H}/.cache/bench-gems" }, [RUBY, "#{PASSENGER}/bin/passenger-config", "--version"], &:read).strip
    v["app_source_svnversion"] = (File.read("#{APP}/.bench-source") rescue "?").strip
  end
  v
end

NOTES = <<~MD
  # Notes for this run
  - Every setup runs the same app (test/rails, development mode) with 3 app threads (Passenger: 3 processes x 1 thread, open-source Passenger has no threaded mode).
  - `bench/rack` is answered in config.ru before Rails: no reloader check, no log line, no middleware. It is the cell that shows server overhead; every other route pays Rails' development-mode cost, which is the same under every server.
  - Rails development mode costs about 12 CPU-ms per request on Windows against 2.4 on Linux (same app, same Ruby version), independent of the server (dry runs 2026-12-04: hello at c=3, 11.5-12.2 CPU-s per 1,000 requests on Windows A/B/P, 2.35 on WSL A).
  - Client: oha #{OHA_THREADS} worker threads, HTTP/1.1 keep-alive; `client_bound` marks a cell whose client used over 80 % of those cores.
  - Compare within a platform only.
MD

# --- keep-alive proof -------------------------------------------------------------
# Connections in TIME_WAIT on a port (either end), as "local-remote" pairs.
def time_wait(port)
  if WIN
    pwsh("Get-NetTCPConnection -State TimeWait -ErrorAction SilentlyContinue | " \
         "Where-Object { $_.LocalPort -eq #{port} -or $_.RemotePort -eq #{port} } | " \
         "ForEach-Object { '' + $_.LocalPort + '-' + $_.RemotePort }").split
  else
    IO.popen(["ss", "-Htan", "state", "time-wait", "( sport = :#{port} or dport = :#{port} )"], &:read)
      .lines.map { _1.split.values_at(2, 3).join("-") }
  end
end

# 300 requests on one connection (oha -c 1) to bench/rack; counts the
# connections closed meanwhile on each port of the setup (client side and,
# behind a front, the backend side). Unlimited keep-alive: 1 on the
# client-facing port (oha closing at the end), 0 on a backend.
def keepalive_probe(name, base, dir)
  ports = SETUPS[name][:parts].map { _1[0] == :puma ? _1[1] : _1[4] }
  before = ports.to_h { [_1, time_wait(_1)] }
  timed(60) { oha(base + ROUTES["rack"], 1, nil, "#{dir}/keepalive", n: 300) }
  sleep 1
  closed = ports.to_h { |p| [p, (time_wait(p) - before[p]).size] }
  File.write("#{dir}/keepalive.json", JSON.generate(closed))
  say "  keep-alive: 300 requests on one client connection closed " +
      closed.map { |p, n| "#{n} connection(s) on :#{p}" }.join(", ")
end

# --- one setup ------------------------------------------------------------------
COLS = %w[phase round setup route c rps p50 p95 p99 max complete failed non2xx secs server_cpu_s cpu_per_1k
          client_cpu_s client_cores client_bound mem_before mem_after pss_after nprocs host_cpu host_busy bytes].freeze
SUMMARY = "#{OUT}/summary.csv"

# Starts the setup, preflights pre_routes, warms it up, runs cells
# [[route, c], ...], stops it. Returns { ok:, preflight:, rows: }.
def run_setup(name, phase, round, pre_routes, cells, opt)
  base = SETUPS[name][:base]
  soak_wait(opt[:setup_warm] + 240)
  check_other!
  say "#{phase} #{round} setup #{name}: starting (#{base})"
  handles = start_setup(name)
  rows = []
  begin
    dir = "#{OUT}/#{phase}#{round}/#{name}"
    FileUtils.mkdir_p(dir)
    mem = { "start" => sample(handles) }
    pre = pre_routes.to_h { [_1, preflight(base, _1, dir)] }
    File.write("#{dir}/preflight.json", JSON.pretty_generate(pre))
    pre.each do |r, p|
      say format("  preflight %-6s %s  status %s  %s  %s bytes  oha %s%s", r, p["ok"] ? "ok  " : "FAIL", p["status"],
                 p["chunked"] ? "chunked" : "length #{p['content_length']}", p["bytes"], p["oha_statuses"].inspect,
                 p["oha_errors"].to_h.empty? ? "" : " errors #{p['oha_errors']}")
    end
    keepalive_probe(name, base, dir) if phase == "check"
    timed(opt[:setup_warm] + 30) { oha(base + ROUTES["hello"], 3, opt[:setup_warm], "#{dir}/setup-warm") }
    mem["after_warm"] = sample(handles)
    say "  after setup warm-up: #{mem['after_warm'].size} processes, #{(mem_total(mem['after_warm']) / 1048576.0).round(1)} MiB"
    cell_len = opt[:warm] + opt[:run] + 30

    cells.each do |route, c|
      p = pre[route]
      unless p && p["ok"]
        say "  #{route}: preflight failed; cell skipped"
        next
      end
      # Lock, load check, warm-up and measurement. A busy host lets go of
      # the lock, waits a minute and tries again, for up to LOAD_WAIT_MAX.
      busy_since = nil
      busy_logged = nil
      forced = false
      loop do
        res = timed(cell_len + 30) do
          host = load_ok!
          # Past --load-wait the cell runs anyway and is flagged HOST-BUSY.
          host ||= forced ? $last_busy.merge("busy" => true) : nil
          next :busy unless host
          stem = "#{dir}/#{route}-c#{c}"
          post = route == "upload" ? UPLOAD : nil
          oha(base + ROUTES[route], c, opt[:warm], "#{stem}-warm", post: post)
          slow = nil
          if route == "slow"
            slow = IO.popen([RbConfig.ruby, "#{HERE}/slowup.rb", base + "/raw", (opt[:run] + 5).to_s], err: "#{stem}-slowup.err")
            sleep 3
          end
          s0 = sample(handles)
          r = oha(base + ROUTES[route], c, opt[:run], stem, post: post)
          s1 = sample(handles)
          if slow
            r["slowup"] = (JSON.parse(slow.read) rescue nil)
            slow.close
          end
          cpu = cpu_delta(s0, s1)
          row = r.merge("phase" => phase, "round" => round, "setup" => name, "route" => route, "c" => c,
                        "server_cpu_s" => cpu.round(2),
                        "cpu_per_1k" => r["complete"].positive? ? (cpu * 1000 / r["complete"]).round(3) : nil,
                        "mem_before" => mem_total(s0), "mem_after" => mem_total(s1), "pss_after" => (WIN ? nil : pss_total(s1)), "nprocs" => s1.size,
                        "host_cpu" => host["total"], "host_busy" => host["busy"] ? true : false, "bytes" => p["bytes"])
          rows << row
          File.write("#{stem}.json", JSON.pretty_generate(row.merge("host" => host, "procs_before" => s0, "procs_after" => s1)))
          File.open(SUMMARY, "a") { |f| f.puts COLS.map { row[_1] }.join(",") }
          say format("  %-6s c=%-3d %8.1f req/s  p50 %6.1f  p95 %6.1f  p99 %6.1f ms  failed %d  non2xx %d  " \
                     "cpu/1k %s s  client %.2f cores%s  mem %.1f MiB  host %.1f %%%s%s",
                     route, c, r["rps"], r["p50"].to_f, r["p95"].to_f, r["p99"].to_f, r["failed"], r["non2xx"],
                     row["cpu_per_1k"].inspect, r["client_cores"], r["client_bound"] ? " CLIENT-BOUND" : "",
                     row["mem_after"] / 1048576.0, host["total"], host["busy"] ? " HOST-BUSY" : "", r["slowup"] ? "  slowup #{r['slowup']}" : "")
          :done
        end
        break unless res == :busy

        busy_since ||= now
        if now - busy_since >= opt[:load_wait]
          say "  #{route} c=#{c}: host busy for #{(now - busy_since).round} s (#{busy_text($last_busy)}); running it anyway (HOST-BUSY)"
          forced = true
          next
        end
        if busy_logged.nil? || now - busy_logged >= 600
          say "  #{route} c=#{c}: #{busy_text($last_busy)}; lock released, retrying every minute"
          busy_logged = now
        end
        sleep 60
      end
    end
    mem["end"] = sample(handles)
    File.write("#{dir}/memory.json", JSON.pretty_generate(mem))
  ensure
    handles&.reverse_each { stop_part(_1) }
    say "#{phase} #{round} setup #{name}: stopped"
  end
  { ok: pre.values.all? { _1["ok"] }, preflight: pre, rows: rows }
rescue StandardError => e
  say "#{phase} #{round} setup #{name}: FAILED: #{e.class}: #{e.message}"
  { ok: false, preflight: {}, rows: rows || [] }
end

# --- main -------------------------------------------------------------------------
FileUtils.mkdir_p(SHARED)
check_other!
File.write(LOCK, "#{PLAT} pid #{Process.pid} #{RUN_ID}\n")
at_exit do
  File.delete(LOCK) if File.exist?(LOCK) && File.read(LOCK).start_with?("#{PLAT} pid #{Process.pid} ")
  timing_lock_release
end

V = versions
File.write("#{OUT}/versions.json", JSON.pretty_generate(V))
File.write("#{OUT}/notes.md", NOTES)
say "run #{RUN_ID}: setups #{setups.join(',')}, routes #{opt[:routes].join(',')}, c #{opt[:conc].join(',')}, " \
    "rounds #{opt[:rounds]}, warm #{opt[:warm]} s, run #{opt[:run]} s"
V.each { |k, val| say "  #{k}: #{val}" }
File.write(SUMMARY, COLS.join(",") + "\n")

# The check: every setup, every route's preflight, one hello cell at c=3
# (the dry run). Its verdict opens the log; a setup that fails it is left
# out of the rounds.
check = setups.to_h { |name| [name, run_setup(name, "check", 1, opt[:routes], [["hello", 3]], opt)] }
say "CHECK (one hello cell at c=3 per setup, every route preflighted with oha):"
check.each do |name, res|
  row = res[:rows].first
  verdict = res[:ok] && row && row["failed"].zero? && row["non2xx"].zero? ? "PASS" : (res[:ok] ? "NO CELL (host load; kept for the rounds)" : "FAIL (left out of the rounds)")
  bad = res[:preflight].reject { _2["ok"] }.keys
  say format("  CHECK %s %s  %s", name, verdict,
             row ? format("%.1f req/s  p99 %.1f ms  failed %d  client %.2f cores", row["rps"], row["p99"].to_f, row["failed"], row["client_cores"]) : "no cell (load or preflight)") +
      (bad.empty? ? "" : "  preflight failed: #{bad.join(', ')}")
end
setups = setups.select { |n| check[n][:ok] }
say "rounds use: #{setups.join(', ')}"

all_rows = []
if opt[:rounds].positive?
  cells = opt[:routes].flat_map { |r| (%w[upload slow].include?(r) ? [3] : opt[:conc]).map { [r, _1] } }
  opt[:rounds].times do |ri|
    setups.rotate(ri).each { |name| all_rows.concat(run_setup(name, "r", ri + 1, opt[:routes], cells, opt)[:rows]) }
  end
end

# Result tables: per route and concurrency, each setup's median [min-max]
# over the rounds (req/s, p99, server CPU per 1k requests).
unless all_rows.empty?
  med = ->(a) { a = a.compact.sort; a.empty? ? nil : (a.size.odd? ? a[a.size / 2] : (a[a.size / 2 - 1] + a[a.size / 2]) / 2.0) }
  rng = ->(a, d) { a = a.compact; a.empty? ? "-" : format("%.#{d}f [%.#{d}f–%.#{d}f]", med.(a), a.min, a.max) }
  out = ["# #{RUN_ID}", "", "median [min–max] over #{opt[:rounds]} rounds; #{opt[:warm]} s warm-up, #{opt[:run]} s measured per cell", ""]
  all_rows.group_by { [_1["route"], _1["c"]] }.sort_by { |(r, c), _| [opt[:routes].index(r), c] }.each do |(route, c), rs|
    out << "## #{route}, c=#{c}" << ""
    out << "| setup | n | req/s | p99 ms | server CPU-s per 1k | mem MiB #{WIN ? 'private' : 'RSS / PSS'} | procs | failed | flags |" << "|---|---|---|---|---|---|---|---|---|"
    setups.each do |name|
      x = rs.select { _1["setup"] == name }
      next if x.empty?
      flags = []
      flags << "#{x.count { _1['host_busy'] }} HOST-BUSY" if x.any? { _1["host_busy"] }
      flags << "#{x.count { _1['client_bound'] }} CLIENT-BOUND" if x.any? { _1["client_bound"] }
      out << "| #{name} | #{x.size} | #{rng.(x.map { _1['rps'] }, 1)} | #{rng.(x.map { _1['p99'] }, 1)} | " \
             "#{rng.(x.map { _1['cpu_per_1k'] }, 3)} | #{rng.(x.map { _1['mem_after'] / 1048576.0 }, 1)}#{WIN ? '' : " / #{rng.(x.map { _1['pss_after'].to_i / 1048576.0 }, 1)}"} | #{x.map { _1['nprocs'] }.uniq.join(',')} | #{x.sum { _1['failed'].to_i + _1['non2xx'].to_i }} | #{flags.join(', ')} |"
    end
    out << ""
  end
  File.write("#{OUT}/tables.md", out.join("\n"))
  say "tables: #{OUT}/tables.md"
  out.each { say _1 }
end

unless WIN
  # Passenger's instance directories (PassengerInstanceRegistryDir is the run
  # directory) can vanish while they are copied, so they stay behind.
  FileUtils.mkdir_p("#{SHARED}/#{RUN_ID}")
  Dir.children(OUT).reject { _1.start_with?("passenger.") }.each { FileUtils.cp_r("#{OUT}/#{_1}", "#{SHARED}/#{RUN_ID}") }
  say "copied to #{SHARED}/#{RUN_ID}"
end
say "done: #{OUT}"
