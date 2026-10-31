# A minimal Rack application: an object responding to #call.
lambda do |env|
  sleep 5
  env["rack.errors"].puts "warning from the the app"
  [200, { "content-type" => "text/plain" }, ["ok\n"]]
end
