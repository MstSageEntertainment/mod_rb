# Stage D: the standalone Action Cable server, as the Rails guide runs it.
# From test/rails, with BUNDLE_WITH=cable (see cable/puma.rb):
#   bundle exec puma -C cable/puma.rb cable/config.ru
# RBTEST_CABLE_ENV_FILE names a NAME=VALUE file (the database password); its
# values go into ENV here, are never printed, and don't override ENV.
ENV["RBTEST_CABLE"] = "1"
if (env_file = ENV["RBTEST_CABLE_ENV_FILE"])
  File.foreach(env_file) do |line|
    name, value = line.chomp.split("=", 2)
    next if value.nil? || name.strip.empty? || name.start_with?("#")

    ENV[name.strip] ||= value
  end
end

require_relative "../config/environment"
Rails.application.eager_load!
run ActionCable.server
