# Finding 37: a response with the status :s (100..599) whose body looks like a
# second response. Sent as a final response, a 1xx with this body makes a
# client take the 1xx as interim and read the body as the next response
# (X-Smuggled). mod_rb refuses 1xx before the commit (500, its body never
# sent). Served by a Rack endpoint (routes.rb), so Rails doesn't treat the
# status itself.
class StatusBody
  FAKE = "HTTP/1.1 200 OK\r\nX-Smuggled: yes\r\nContent-Length: 4\r\n\r\nEVIL".freeze

  def self.call(env)
    s = env["action_dispatch.request.path_parameters"][:s].to_i.clamp(100, 599)
    [s, { "content-type" => "text/plain" }, [FAKE]]
  end
end
