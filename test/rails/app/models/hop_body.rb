# Finding 36: a response with one hop-by-hop header of the app's own (?h=te,
# conn, ka, upgrade, pconn or tecodings). Those belong to the connection,
# which httpd frames and manages, so mod_rb drops them (with a log line). The
# body is a plain Array, so httpd frames it itself. A Rack endpoint
# (routes.rb), so Rails doesn't touch the headers.
class HopBody
  HEADERS = {
    "te" => { "transfer-encoding" => "chunked" },
    "conn" => { "connection" => "close" },
    "ka" => { "keep-alive" => "timeout=999, max=999" },
    "upgrade" => { "upgrade" => "modrb-hop-test" },
    "pconn" => { "proxy-connection" => "modrb-hop-test" },
    "tecodings" => { "te" => "modrb-hop-test" }
  }.freeze

  def self.call(env)
    h = env["QUERY_STRING"].to_s[/\Ah=(\w+)\z/, 1]
    extra = HEADERS[h] or return [400, { "content-type" => "text/plain" }, ["h?\n"]]
    [200, { "content-type" => "text/plain", "x-hop" => h }.merge(extra), ["0123456789"]]
  end
end
