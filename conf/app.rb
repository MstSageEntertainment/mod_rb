# A minimal Rack application: an object responding to #call.
lambda do |env|
  [200, { "content-type" => "text/plain" }, ["Hello from Rack\n"]]
end
