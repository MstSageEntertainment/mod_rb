# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# A minimal Rack application: an object responding to #call.
lambda do |env|
  sleep 5
  body = env.sort.map { |k, v| "#{k}=#{v}\n" }.join
  [200, { "content-type" => "text/plain" }, [body]]
end
