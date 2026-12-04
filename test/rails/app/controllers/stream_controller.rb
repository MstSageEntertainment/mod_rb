class StreamController < ApplicationController
  include ActionController::Live

  # Server-sent events (stream): n events, gap seconds apart, n * gap capped.
  def sse
    n = int_param(:n, 1, 100)
    gap = float_param(:gap, 0.5, 0.0, RbTest::PUBLIC_MAX_SECONDS / n)
    send_events(n, gap)
  end

  # render stream: true (stream): the layout's head goes out before the body.
  def template_stream
    render stream: true
  end

  private

  def send_events(n, gap)
    response.headers["content-type"] = "text/event-stream"
    response.headers["cache-control"] = "no-cache"
    sse = ActionController::Live::SSE.new(response.stream)
    n.times do |i|
      sse.write({ n: i, t: Time.now.utc.strftime("%H:%M:%S.%L") })
      sleep gap if gap > 0 && i < n - 1
    end
  ensure
    sse&.close
  end
end
