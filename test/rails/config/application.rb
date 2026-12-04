require_relative "boot"
require "rails"
require "action_controller/railtie"
require "action_view/railtie"
require "propshaft"

module RbTest
  # Limits for the public routes; /heavy has its own (internal nets only).
  PUBLIC_MAX_BYTES = 10 * 1024 * 1024
  PUBLIC_MAX_SECONDS = 5.0
  HEAVY_MAX_MB = 1024

  class Application < Rails::Application
    config.load_defaults 8.1
    config.root = File.expand_path("..", __dir__)
    config.eager_load = false
    config.enable_reloading = true
    config.consider_all_requests_local = true
    config.action_controller.perform_caching = false
    config.session_store :cookie_store, key: "_rbtest_session"
    config.active_support.deprecation = :log
    config.log_level = :info
    # heavy/reload_touch writes it, so a row can force a development reload.
    config.watchable_files << File.join(config.root, "tmp", "reload.txt")
    # Hosts: Rails' development defaults plus RAILS_DEVELOPMENT_HOSTS.
  end
end
