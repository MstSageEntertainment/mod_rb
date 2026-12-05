# Step 5b: Streaming Bodies (Rack 3, SPEC.rdoc:248-252). The body is a
# lambda: it responds to call and not to each, so the server calls it with a
# stream. Mounted behind Rack::Lint (routes.rb), which checks the stream's
# eight methods, that call runs once and never after close, and that close
# reaches the body. Each body closes its stream in an ensure, as apps do.
#
# Modes (heavy/call/:mode):
#   steps        n writes ("line i\n"), gap seconds apart
#   raise_mid    two writes (write and <<), then a raise: cut off
#   raise_first  a raise before any write: 500
#   empty        writes nothing; the status from ?status, Content-Length 0
#   flush        flush, gap seconds, then one write: headers before the body
#   close_write  a write from another thread (ThreadError), a write, then
#                close_write, a write after it (IOError), then gap seconds
#                more; both outcomes go to rack.errors as "f5b TAG ..."
#   echo         POST: the request body read through stream.read, written back
#   idle         one write, gap seconds (past RubyIdleTimeout), one more
#   rescue       a write, a raise the body rescues, an error line, close
#                inside the rescue ($! set there), then a normal return:
#                a complete response with both writes
class StreamCallBody
  MODES = %w[steps raise_mid raise_first empty flush close_write echo idle rescue].freeze

  def self.call(env)
    mode = env["action_dispatch.request.path_parameters"][:mode].to_s
    return [404, { "content-type" => "text/plain" }, ["unknown mode\n"]] unless MODES.include?(mode)

    q = Rack::Utils.parse_query(env["QUERY_STRING"])
    n = q.fetch("n", "5").to_i.clamp(0, 1000)
    gap = q.fetch("gap", "0.3").to_f.clamp(0.0, 10.0)
    tag = q["tag"].to_s[/\A[\w-]{1,40}\z/] || "untagged"
    status = mode == "empty" ? q.fetch("status", "200").to_i.clamp(200, 599) : 200
    errors = env["rack.errors"]

    body = lambda do |stream|
      case mode
      when "steps"
        n.times do |i|
          sleep gap if i > 0
          stream.write("line #{i}\n")
        end
      when "raise_mid"
        stream.write("one\n")
        stream << "two\n"
        raise "heavy/call/raise_mid: raised after two writes"
      when "raise_first"
        raise "heavy/call/raise_first: raised before any write"
      when "empty"
        nil
      when "flush"
        stream.flush
        sleep gap
        stream.write("late\n")
      when "close_write"
        other = Thread.new { stream.write("x") rescue $!.class.name }.value
        errors.puts "f5b #{tag} other thread: #{other}"
        stream.write("done\n")
        stream.close_write
        after = begin
          stream.write("x")
          "no error"
        rescue IOError => e
          e.class.name
        end
        errors.puts "f5b #{tag} after close_write: #{after}"
        sleep gap
      when "echo"
        while (piece = stream.read(16_384))
          stream.write(piece)
        end
      when "idle"
        stream.write("first\n")
        sleep gap
        stream.write("second\n")
      when "rescue"
        stream.write("before\n")
        begin
          raise "heavy/call/rescue: raised and rescued"
        rescue => e
          stream.write("rescued: #{e.message}\n")
          stream.close
        end
      end
    ensure
      stream.close
    end

    [status, { "content-type" => "text/plain" }, body]
  end
end
