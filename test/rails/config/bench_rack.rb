# GET bench/rack, the benchmark's server-overhead cell: answered before Rails,
# so no reloader check, log line or middleware runs; every other path goes to
# the app. Matches PATH_INFO, so it works mounted (mod_rb and Passenger,
# SCRIPT_NAME /rbtest) and at the root (Puma). Finite (an Array with Content-Length).
class BenchRack
  BODY = "hello\n".freeze
  HEADERS = { "content-type" => "text/plain", "content-length" => BODY.bytesize.to_s }.freeze

  def initialize(app)
    @app = app
  end

  def call(env)
    return @app.call(env) unless env["PATH_INFO"] == "/bench/rack"

    [200, HEADERS.dup, [BODY]]
  end
end
