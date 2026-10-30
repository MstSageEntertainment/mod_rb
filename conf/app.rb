# A minimal Rack application: an object responding to #call.
lambda do |env|
  body = "SCRIPT_NAME=#{env["SCRIPT_NAME"]}\nPATH_INFO=#{env["PATH_INFO"]}\n"
  [200, { "content-type" => "text/plain" }, [body]]
end
