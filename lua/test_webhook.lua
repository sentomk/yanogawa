local webhook = require("webhook")
local schema = require("db.schema")

-- Test webhook.handle deduplication and delivery status tracking against a temp SQLite DB.
local db_path = "/tmp/yanogawa-test-webhook.sqlite3"
local orig_dispatch = webhook.dispatch
local dispatch_count = 0

webhook.dispatch = function(ctx)
  dispatch_count = dispatch_count + 1
  assert(ctx.event == "ping")
  assert(ctx.repo == "sentomk/yanogawa")
  return true
end

local job = {
  event = "ping",
  delivery_id = "test-deliv-unit-1",
  body = json.encode({ repository = { full_name = "sentomk/yanogawa" } }),
}

-- Override config.load temporarily to use isolated temp DB.
local config = require("config")
local orig_load = config.load
config.load = function()
  return { db_path = db_path, owner = "sentomk" }
end

local conn_clean <close> = assert(db.open(db_path))
assert(schema.migrate(conn_clean))
assert(conn_clean:execute("DELETE FROM deliveries WHERE delivery_id = ?", { job.delivery_id }))
conn_clean:close()

-- First delivery invokes dispatch and marks status = 'done'.
webhook.handle(job)
assert(dispatch_count == 1)

-- Duplicate delivery is silently skipped without calling dispatch again.
webhook.handle(job)
assert(dispatch_count == 1)

local conn_check <close> = assert(db.open(db_path))
local row =
  assert(conn_check:query_one("SELECT status, repo FROM deliveries WHERE delivery_id = ?", { job.delivery_id }))
assert(row.status == "done" and row.repo == "sentomk/yanogawa")
assert(conn_check:execute("DELETE FROM deliveries WHERE delivery_id = ?", { job.delivery_id }))
conn_check:close()

config.load = orig_load
webhook.dispatch = orig_dispatch

print("webhook tests ok")
