require "timeout"

# Rows that can tie up workers or memory. The front lets only the internal
# nets reach /heavy; nothing here is capped to the public limits.
#
# Not ActionController::Live (that is HeavyStreamController): under Live the
# action runs on a thread of its own, so `kill` would kill that thread and
# leave the response's stream open forever (HeavyStreamController#live_kill,
# kept as its own row), instead of testing a kill of the request's thread.
class HeavyController < ApplicationController
  RELOAD_FILE = "tmp/reload.txt" # in config.watchable_files

  # The token changes each time development mode reloads the app's code.
  def reload_token
    render plain: "#{ReloadMarker::TOKEN}\n"
  end

  # Makes the next request reload (development mode).
  def reload_touch
    path = Rails.root.join(RELOAD_FILE)
    path.dirname.mkpath
    File.write(path, "#{Process.clock_gettime(Process::CLOCK_REALTIME, :nanosecond)}\n")
    render plain: "touched\n"
  end

  # Finding 34: the env keys request headers became (HTTP_*, CONTENT_*), so
  # a row can check that a header name with "_" doesn't override one with
  # "-" (X_Forwarded_For vs X-Forwarded-For).
  def header_env
    keys = request.env.keys.grep(/\A(?:HTTP_|CONTENT_)/).sort
    render json: keys.to_h { |k| [k, request.env[k].to_s] }
  end

  # Finding 35: rack.errors kept past its request. errors_keep saves the
  # request's rack.errors in a global; errors_use (a later request) writes to
  # it; errors_thread writes to its own from a thread 0.5 s after answering.
  # mod_rb logs those lines at server level, naming the request they belong
  # to ("after its request ended"); before the finding 35 fix they went
  # through freed memory.
  def errors_keep
    $rbtest_kept_errors = request.env["rack.errors"]
    render plain: "kept\n"
  end

  def errors_use
    tag = params[:tag].to_s[/\A[\w-]{1,40}\z/] or return head(:bad_request)
    kept = $rbtest_kept_errors or return head(:conflict)
    kept.puts "f35 #{tag} late"
    render plain: "used\n"
  end

  def errors_thread
    tag = params[:tag].to_s[/\A[\w-]{1,40}\z/] or return head(:bad_request)
    errors = request.env["rack.errors"]
    Thread.new { sleep 0.5; errors.puts "f35 #{tag} thread" }
    render plain: "started\n"
  end

  # Finding 29: tagged lines on the process's stdout and stderr, so a row
  # can find each one in the server's log: puts, $stderr, a Logger on
  # STDOUT (Rails' production logger), control characters, a line written
  # in two parts, a child process, and optionally a long line (long=bytes),
  # a burst (burst=lines) and an abort_on_exception thread (abort=1, which
  # ends the VM after the response: RubyAppAbort, finding 33).
  def output
    tag = params[:tag].to_s[/\A[\w-]{1,40}\z/] or return head(:bad_request)
    long = int_param(:long, 0, 1_000_000)
    burst = int_param(:burst, 0, 1_000_000)

    $stdout.puts "f29 #{tag} puts"
    $stderr.puts "f29 #{tag} stderr"
    ActiveSupport::Logger.new(STDOUT).info("f29 #{tag} logger")
    STDOUT.write "f29 #{tag} esc \e[31mred\e[0m bell\a cr\rend\n"
    STDOUT.write "f29 #{tag} part1 "
    STDOUT.write "part2\n"
    system("echo f29 #{tag} child")
    STDOUT.write "f29 #{tag} long #{"x" * long}\n" if long > 0
    burst.times { |i| STDOUT.write "f29 #{tag} burst #{i}\n" }
    # Each stream has its own reader: a row waits for both last lines.
    $stdout.puts "f29 #{tag} fin"
    $stderr.puts "f29 #{tag} end"

    if params[:abort] == "1"
      Thread.new do
        Thread.current.report_on_exception = true
        Thread.current.abort_on_exception = true
        sleep 0.3
        $stdout.puts "f29 #{tag} last"
        raise "f29 #{tag} abort"
      end
    end

    render plain: "wrote #{tag}\n"
  end

  # The action itself is slow (RubyTimeout before the commit).
  def slow
    sleep float_param(:s, 1.0, 0.0, 600.0)
    render plain: "slept\n"
  end

  # A stream with long gaps (RubyIdleTimeout after the commit).
  def slow_body
    n = int_param(:n, 1, 1000)
    gap = float_param(:gap, 4.0, 0.0, 600.0)
    headers["content-type"] = "text/plain"
    self.response_body = Enumerator.new do |y|
      n.times { |i| y << "tick #{i}\n"; sleep gap if i < n - 1 }
    end
  end

  def raise_action
    raise "heavy/raise: raised in the action"
  end

  # A stream that raises after its first chunk: a cut-off 200.
  def raise_in_body
    headers["content-type"] = "text/plain"
    self.response_body = Enumerator.new do |y|
      y << "first chunk\n"
      raise "heavy/raise_in_body: raised after the first chunk"
    end
  end

  def kill
    Thread.current.kill
    render plain: "not reached\n"
  end

  # Finding 51: a full, immediate GC, so a handle count before and after it shows
  # what only GC releases (a dead Thread's interrupt event). The counts prove it ran.
  def gc
    before = GC.count
    GC.start(full_mark: true, immediate_sweep: true)
    render plain: "gc #{before} -> #{GC.count}\n"
  end

  # The Gemfile the app's bundle came from, its root and the working directory:
  # the app's own Gemfile in config.ru mode and in Ruby-file mode (-D FILE_MODE),
  # where the working directory is httpd's, not the app's (no RubyAppDir).
  def bundle
    gemfile = Bundler.default_gemfile.to_s
    render json: { gemfile: gemfile, root: Rails.root.to_s, cwd: Dir.pwd,
                   own: File.identical?(gemfile, Rails.root.join("Gemfile").to_s) }
  end

  # Rescues the timeout (mod_rb's ModRb::Timeout < Timeout::Error) and answers.
  def swallow
    begin
      sleep float_param(:s, 7.0, 0.0, 600.0)
    rescue Timeout::Error => e
      logger.info("heavy/swallow rescued #{e.class}")
    end
    render plain: "swallowed\n"
  end

  def huge_data
    mb = int_param(:mb, 1, RbTest::HEAVY_MAX_MB)
    send_data Fixtures::LINE * (mb * Fixtures::MIB / Fixtures::LINE.bytesize),
              type: "application/octet-stream", disposition: "inline"
  end

  def huge_file
    send_file Fixtures.path(int_param(:mb, 1, RbTest::HEAVY_MAX_MB)),
              type: "application/octet-stream", disposition: "inline"
  end
end
