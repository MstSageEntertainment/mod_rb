# Stage D: subscribe to a stream (param "stream", default "rbtest_echo").
#   echo: back to this client only (no database)
#   say:  broadcast to the stream through solid_cable (MySQL round trip)
class EchoChannel < ApplicationCable::Channel
  STREAM = /\A[\w:.-]{1,64}\z/

  def subscribed
    @stream = params[:stream].to_s.empty? ? "rbtest_echo" : params[:stream].to_s
    return reject unless @stream.match?(STREAM)

    stream_from @stream
  end

  def echo(data)
    transmit(data.except("action"))
  end

  def say(data)
    ActionCable.server.broadcast(@stream, data.except("action"))
  end
end
