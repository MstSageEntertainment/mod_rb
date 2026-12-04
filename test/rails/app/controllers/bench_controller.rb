# The benchmark's Rails cells (test/bench): the same work under every server.
# bench/rack is answered in config.ru, before Rails (config/bench_rack.rb).
class BenchController < ApplicationController
  # GET bench/hello: plain text through the whole controller stack (finite).
  def hello
    render plain: "hello\n"
  end

  # About 1 KB of JSON, built once.
  JSON_DOC = {
    "items" => Array.new(20) { |i| { "id" => i, "name" => "item #{i}", "tags" => %w[a b c] } }
  }.freeze

  # GET bench/json: about 1 KB of JSON (finite).
  def json
    render json: JSON_DOC
  end
end
