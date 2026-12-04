# Stage D (heavy/cable): broadcasts from a request, so they run in the
# server's request threads (mod_rb workers) and solid_cable's writer thread.
class CableController < ApplicationController
  skip_forgery_protection

  # POST heavy/cable/broadcast?stream=S&n=N: N messages {"seq", "t"} to S
  def broadcast
    stream = params[:stream].to_s.empty? ? "rbtest_echo" : params[:stream].to_s
    return head :unprocessable_entity unless stream.match?(EchoChannel::STREAM)

    n = int_param(:n, 1, 1000)
    n.times do |i|
      ActionCable.server.broadcast(stream, { "seq" => i, "t" => Process.clock_gettime(Process::CLOCK_REALTIME) })
    end
    render plain: "broadcast #{n} to #{stream}\n"
  end

  # POST heavy/cable/thread_abort?after=S: starts a thread with
  # abort_on_exception = true (as solid_cable's writer does) that raises
  # RbTestThreadAbort after S seconds (0..5, default 0.2), so Ruby forwards the
  # exception to the main thread: mod_rb's VM thread, Puma's launcher. Answers
  # 202 at once; the row then looks at the log and at the next requests.
  class RbTestThreadAbort < StandardError; end

  def thread_abort
    after = float_param(:after, 0.2, 0.0, 5.0)
    Thread.new do
      Thread.current.name = "rbtest_thread_abort"
      Thread.current.abort_on_exception = true
      sleep after
      raise RbTestThreadAbort, "rbtest thread_abort after #{after}s"
    end
    render plain: "thread started, raises after #{after}s\n", status: :accepted
  end

  # GET heavy/cable/status: the pool and the message table
  def status
    render json: {
      pool: ActiveRecord::Base.connection_pool.stat,
      messages: SolidCable::Message.count,
      threads: Thread.list.size
    }
  end
end
