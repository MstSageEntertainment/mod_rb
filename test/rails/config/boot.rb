ENV["BUNDLE_GEMFILE"] ||= File.expand_path("../Gemfile", __dir__)
# Stage D: the optional :cable group only with RBTEST_CABLE=1 (see Gemfile).
if ENV["RBTEST_CABLE"] == "1"
  ENV["BUNDLE_WITH"] = [ENV["BUNDLE_WITH"], "cable"].compact.reject(&:empty?).join(":")
end
require "bundler/setup"
