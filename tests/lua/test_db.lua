local db_mod = require("db")
local schema = require("db.schema")
assert(db_mod == db)
assert(type(db.version) == "string" and #db.version > 0)
assert(db.null ~= nil)

-- 1. In-memory DB tests: migrations, bindings, visibility isolation, dedup, merge claims
do
  local conn <close> = assert(db.open(":memory:"))
  assert(conn:is_open() == true)

  -- Idempotent migration
  local v1 = assert(schema.migrate(conn))
  assert(v1 == schema.SCHEMA_VERSION)
  assert(assert(schema.current_version(conn)) == schema.SCHEMA_VERSION)
  assert(assert(schema.migrate(conn)) == schema.SCHEMA_VERSION)

  -- Verify memories schema has no repo column
  local cols = assert(conn:query("PRAGMA table_info(memories);"))
  for _, col in ipairs(cols) do
    assert(col.name ~= "repo" and col.name ~= "repository", "memories table must be repo-agnostic")
  end

  -- Insert public and owner_only memories, plus conflict reinforcement
  assert(schema.upsert_memory(conn, {
    scope = "style",
    topic = "prose.no_em_dash",
    visibility = "public",
    rule = "Avoid em-dashes in review comments; prefer short sentences.",
    rationale = "Improves readability in concise reviews.",
    confidence = 0.9,
  }))
  assert(schema.upsert_memory(conn, {
    scope = "tone",
    topic = "owner.persona",
    visibility = "owner_only",
    rule = "Use restrained familiar phrasing for owner PRs.",
    rationale = "Owner preference.",
    confidence = 0.95,
  }))
  -- Reinforce existing memory -> evidence_count becomes 2
  assert(schema.upsert_memory(conn, {
    scope = "style",
    topic = "prose.no_em_dash",
    visibility = "public",
    rule = "Avoid em-dashes in review comments; prefer short sentences.",
    rationale = "Confirmed across reviews.",
    confidence = 0.92,
  }))

  -- External PR must only see public memories
  local ext_mems = assert(schema.load_memories(conn, { is_owner = false }))
  assert(#ext_mems == 1, "external PR must not receive owner_only memories")
  assert(ext_mems[1].topic == "prose.no_em_dash")
  assert(ext_mems[1].evidence_count == 2)
  assert(math.abs(ext_mems[1].confidence - 0.92) < 1e-6)

  -- Owner PR sees both public and owner_only memories
  local owner_mems = assert(schema.load_memories(conn, { is_owner = true }))
  assert(#owner_mems == 2)
  assert(owner_mems[1].topic == "owner.persona")
  assert(owner_mems[2].topic == "prose.no_em_dash")

  -- CHECK constraint rejects invalid visibility
  local ok_bad, err_bad = schema.upsert_memory(conn, {
    scope = "style",
    topic = "invalid.vis",
    visibility = "secret",
    rule = "Should fail CHECK constraint.",
  })
  assert(ok_bad == nil and type(err_bad) == "string")

  -- Webhook delivery deduplication
  local d1, e1 = schema.claim_delivery(conn, "deliv-1", "pull_request", "sentomk/anybind", 6)
  assert(d1 == true and e1 == nil)
  local d1_dup, e1_dup = schema.claim_delivery(conn, "deliv-1", "pull_request", "sentomk/anybind", 6)
  assert(d1_dup == false and e1_dup == nil)
  local d2, e2 = schema.claim_delivery(conn, "deliv-2", "check_suite", "sentomk/anybind", nil)
  assert(d2 == true and e2 == nil)

  -- Base-branch merge claim serialization
  local c1, ce1 = schema.claim_merge_base(conn, "sentomk/anybind", "main", 6, "sha-aaa", 60)
  assert(c1 == true and ce1 == nil)
  -- Another PR cannot steal an active claim
  local c2, ce2 = schema.claim_merge_base(conn, "sentomk/anybind", "main", 7, "sha-bbb", 60)
  assert(c2 == false and ce2 == nil)
  -- Same PR can refresh its own claim with a newer head_sha
  local c3, ce3 = schema.claim_merge_base(conn, "sentomk/anybind", "main", 6, "sha-aaa2", 60)
  assert(c3 == true and ce3 == nil)
  -- Release by wrong PR fails; release by owning PR succeeds
  local r1, re1 = schema.release_merge_base(conn, "sentomk/anybind", "main", 7)
  assert(r1 == false and re1 == nil)
  local r2, re2 = schema.release_merge_base(conn, "sentomk/anybind", "main", 6)
  assert(r2 == true and re2 == nil)
  local c4, ce4 = schema.claim_merge_base(conn, "sentomk/anybind", "main", 7, "sha-bbb", 60)
  assert(c4 == true and ce4 == nil)

  -- PR runs + positional NULL binding + transaction rollback
  local changes, rowid = assert(
    conn:execute(
      "INSERT INTO pr_runs (repo, pr_number, head_sha, kind, comment_id, model) VALUES (?, ?, ?, ?, ?, ?)",
      { "sentomk/anybind", 6, "sha-aaa2", "review", db.null, "anthropic/claude-sonnet-5.5" }
    )
  )
  assert(changes == 1 and rowid >= 1)

  local run = assert(conn:query_one("SELECT * FROM pr_runs WHERE id = ?", { rowid }))
  assert(run.comment_id == nil)
  assert(run.status == "running")

  local tx_ok, tx_err = conn:transaction(function(c)
    assert(c:execute("UPDATE pr_runs SET status = 'completed' WHERE id = ?", { rowid }))
    error("forced rollback")
  end)
  assert(tx_ok == nil and tx_err:find("forced rollback", 1, true) ~= nil)

  local after_rb = assert(conn:query_one("SELECT status FROM pr_runs WHERE id = ?", { rowid }))
  assert(after_rb.status == "running", "transaction rollback must revert update")
end

-- 2. File-backed WAL mode + two concurrent handles
do
  local db_path = "/tmp/yanogawa-test-wal.sqlite3"
  local c1 <close> = assert(db.open(db_path))
  local jm = assert(c1:query_one("PRAGMA journal_mode;"))
  assert(jm.journal_mode == "wal", "expected WAL mode, got: " .. tostring(jm.journal_mode))

  assert(schema.migrate(c1))
  assert(c1:execute("DELETE FROM deliveries WHERE delivery_id = ?", { "wal-test-1" }))
  assert(assert(schema.claim_delivery(c1, "wal-test-1", "issue_comment", "sentomk/yanogawa", 1)) == true)

  local c2 <close> = assert(db.open(db_path))
  local row = assert(c2:query_one("SELECT event, repo FROM deliveries WHERE delivery_id = ?", { "wal-test-1" }))
  assert(row.event == "issue_comment" and row.repo == "sentomk/yanogawa")

  assert(c1:execute("DELETE FROM deliveries WHERE delivery_id = ?", { "wal-test-1" }))
  c2:close()
  c1:close()
  assert(c1:is_open() == false)
  local closed_ok, closed_err = c1:exec("SELECT 1;")
  assert(closed_ok == nil and closed_err:find("closed", 1, true) ~= nil)
end

print("db tests ok (SQLite " .. db.version .. ")")
