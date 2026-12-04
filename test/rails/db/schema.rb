# Stage D only (RBTEST_CABLE=1): solid_cable 4.1.0's table, from its
# installer template (lib/generators/solid_cable/install/templates/db/cable_schema.rb).
# Load with: RBTEST_CABLE=1 bundle exec rake db:prepare (from test/rails).
ActiveRecord::Schema[8.1].define(version: 1) do
  create_table "solid_cable_messages", force: :cascade do |t|
    t.binary "channel", limit: 1024, null: false
    t.binary "payload", limit: 536870912, null: false
    t.datetime "created_at", null: false
    t.integer "channel_hash", limit: 8, null: false
    t.index ["channel_hash"], name: "index_solid_cable_messages_on_channel_hash"
    t.index ["created_at"], name: "index_solid_cable_messages_on_created_at"
  end
end
