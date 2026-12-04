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
