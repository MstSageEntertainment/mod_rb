# The heavy rows that need ActionController::Live (internal nets only).
class HeavyStreamController < ApplicationController
  include ActionController::Live

  # Server-sent events with no time cap.
  def sse_long
    n = int_param(:n, 1, 100_000)
    gap = float_param(:gap, 1.0, 0.0, 600.0)
    response.headers["content-type"] = "text/event-stream"
    response.headers["cache-control"] = "no-cache"
    sse = ActionController::Live::SSE.new(response.stream)
    n.times do |i|
      sse.write({ n: i, t: Time.now.utc.strftime("%H:%M:%S.%L") })
      sleep gap if i < n - 1
    end
  ensure
    sse&.close
  end
end
