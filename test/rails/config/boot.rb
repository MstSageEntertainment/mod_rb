ENV["BUNDLE_GEMFILE"] ||= File.expand_path("../Gemfile", __dir__)
# Stage D: the optional :cable group only with RBTEST_CABLE=1 (see Gemfile).
if ENV["RBTEST_CABLE"] == "1"
  ENV["BUNDLE_WITH"] = [ENV["BUNDLE_WITH"], "cable"].compact.reject(&:empty?).join(":")
end
# Finding 18: the optional :crash group (Fiddle) only with RBTEST_CRASH=1.
if ENV["RBTEST_CRASH"] == "1"
  ENV["BUNDLE_WITH"] = [ENV["BUNDLE_WITH"], "crash"].compact.reject(&:empty?).join(":")
end
require "bundler/setup"
