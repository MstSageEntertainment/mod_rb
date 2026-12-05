require_relative "boot"
require "rails"
require "action_controller/railtie"
require "action_view/railtie"
require "propshaft"

module RbTest
  # Stage D (Action Cable over solid_cable/MySQL), only with RBTEST_CABLE=1.
  # Without it nothing below is required and app/cable is ignored, so the app
  # is the r51 app: no Active Record, Active Job or Action Cable loaded.
  CABLE = ENV["RBTEST_CABLE"] == "1"
  # Finding 18: heavy/crash/:kind (CrashController) only with RBTEST_CRASH=1.
  CRASH = ENV["RBTEST_CRASH"] == "1"
end

if RbTest::CABLE
  require "active_record/railtie"
  require "active_job/railtie"
  require "action_cable/engine"
  require "solid_cable"
end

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

    if CABLE
      # Never check pending migrations per request (the generated development.rb
      # sets :page_load; this app has none, but say so).
      config.active_record.migration_error = false
      # The in-app mount (/cable_inapp) only on request: the Stage D row that
      # shows mod_rb without rack.hijack. The cable itself runs on Puma
      # (cable/config.ru) behind the front.
      config.action_cable.mount_path = ENV["RBTEST_CABLE_INAPP"] == "1" ? "/cable_inapp" : nil
      config.action_cable.allowed_request_origins =
        ENV.fetch("RBTEST_CABLE_ORIGINS", "http://127.0.0.1:8110,http://localhost:8110").split(",")
    else
      Rails.autoloaders.main.ignore(File.join(config.root, "app", "cable"))
    end
  end
end

# Finding 18: a crash while the app loads (under mod_rb: on the VM thread).
Process.kill(:SEGV, Process.pid) if ENV["RBTEST_CRASH_LOAD"] == "segv"
