# A minimal Rack application: an object responding to #call.
lambda do |env|
  body = env.sort.map { |k, v| "#{k}=#{v}\n" }.join
  body << "BODY=#{env["rack.input"].read.inspect}\n"
  [200, { "content-type" => "text/plain" }, [body]]
end
