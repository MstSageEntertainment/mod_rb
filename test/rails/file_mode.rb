# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Ruby-file-mode load of the test app (conf/mod_rb-railstest.conf -D FILE_MODE,
# release-check's file-win step): a RubyApp file that evaluates to the app's
# Rack app. A real Rails app that runs its own bundler/setup inside the load,
# the path finding 21 fixed; it is the Ruby-file-mode regression row.
#
# RAILS_ENV: `||=` here, so a RAILS_ENV already in the environment wins (the
# fixture sets it with RubyEnv). config/boot sets BUNDLE_GEMFILE to this app's
# Gemfile unless the environment already has one, then runs bundler/setup, so
# the rack in Gemfile.lock is the one activated before rack is required. The
# working directory is left alone: the FILE_MODE block sets no RubyAppDir.
root = __dir__

ENV["RAILS_ENV"] ||= "development"

require File.join(root, "config/boot")
require "rack/builder"

Rack::Builder.parse_file(File.join(root, "config.ru"))
