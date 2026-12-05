require_relative "config/environment"
require_relative "config/bench_rack"

# The one-off Lint run over every row (step 5b; conf/mod_rb-railstest.conf -D LINT).
use Rack::Lint if ENV["RBTEST_LINT"] == "1"
use BenchRack
run Rails.application
