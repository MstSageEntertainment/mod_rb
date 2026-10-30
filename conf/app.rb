# A minimal Rack application: an object responding to #call.
lambda do |env|
  headers = {
    "content-type" => "text/plain; charset=utf-8",
    "x-powered-by" => "mod_rb",
    "set-cookie"   => "a=1\nb=2"
  }
  [200, headers, ["Hello from Rack\n"]]
end
