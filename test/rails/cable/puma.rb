# Stage D: Puma for the standalone Action Cable server (cable/config.ru).
# From test/rails, with RBTEST_CABLE_ENV_FILE naming the password file and
# BUNDLE_WITH=cable (bundle exec sets Bundler up before config.ru runs, so
# boot.rb's own BUNDLE_WITH comes too late):
#   bundle exec puma -C cable/puma.rb cable/config.ru
bind "tcp://127.0.0.1:8112"
threads 3, 3
environment "development"
# check/cable_rows.rb's C9 kills the server through it and starts it again
pidfile "tmp/pids/cable-puma.pid"
