require_relative "config/environment"
require_relative "config/bench_rack"

use BenchRack
run Rails.application
