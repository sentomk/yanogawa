-- SQLite schema migrations and core state helpers for Yanogawa.
-- The memories table is intentionally repo-agnostic: no repo name, owner, or
-- repository path columns are stored.

local M = {}

M.SCHEMA_VERSION = 2

local MIGRATION_V2 = [[
CREATE TABLE IF NOT EXISTS ui_jobs (
  id TEXT PRIMARY KEY,
  kind TEXT NOT NULL CHECK (kind IN ('review', 'chat')),
  status TEXT NOT NULL DEFAULT 'queued'
    CHECK (status IN ('queued', 'running', 'done', 'failed')),
  request_json TEXT NOT NULL,
  result_json TEXT,
  error TEXT,
  created_at INTEGER NOT NULL DEFAULT (unixepoch()),
  updated_at INTEGER NOT NULL DEFAULT (unixepoch())
);
]]

local MIGRATION_V1 = [[
CREATE TABLE IF NOT EXISTS memories (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  scope TEXT NOT NULL,
  topic TEXT NOT NULL,
  visibility TEXT NOT NULL DEFAULT 'public'
    CHECK (visibility IN ('public', 'owner_only')),
  rule TEXT NOT NULL,
  rationale TEXT NOT NULL DEFAULT '',
  confidence REAL NOT NULL DEFAULT 0.8
    CHECK (confidence >= 0.0 AND confidence <= 1.0),
  evidence_count INTEGER NOT NULL DEFAULT 1
    CHECK (evidence_count >= 1),
  active INTEGER NOT NULL DEFAULT 1
    CHECK (active IN (0, 1)),
  created_at INTEGER NOT NULL DEFAULT (unixepoch()),
  updated_at INTEGER NOT NULL DEFAULT (unixepoch()),
  UNIQUE (scope, topic)
);

CREATE INDEX IF NOT EXISTS idx_memories_active_vis
  ON memories (active, visibility, scope, confidence DESC);

CREATE TABLE IF NOT EXISTS deliveries (
  delivery_id TEXT PRIMARY KEY,
  event TEXT NOT NULL,
  repo TEXT NOT NULL,
  pr_number INTEGER,
  status TEXT NOT NULL DEFAULT 'processing'
    CHECK (status IN ('processing', 'done', 'failed')),
  received_at INTEGER NOT NULL DEFAULT (unixepoch()),
  finished_at INTEGER
);

CREATE TABLE IF NOT EXISTS merge_claims (
  repo TEXT NOT NULL,
  base_branch TEXT NOT NULL,
  pr_number INTEGER NOT NULL,
  head_sha TEXT NOT NULL,
  claimed_at INTEGER NOT NULL DEFAULT (unixepoch()),
  expires_at INTEGER NOT NULL,
  PRIMARY KEY (repo, base_branch)
);

CREATE TABLE IF NOT EXISTS pr_runs (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  repo TEXT NOT NULL,
  pr_number INTEGER NOT NULL,
  head_sha TEXT NOT NULL,
  kind TEXT NOT NULL
    CHECK (kind IN ('review', 'ci_feedback', 'memory_distill')),
  status TEXT NOT NULL DEFAULT 'running'
    CHECK (status IN ('running', 'completed', 'failed')),
  comment_id INTEGER,
  model TEXT NOT NULL DEFAULT '',
  input_tokens INTEGER NOT NULL DEFAULT 0,
  output_tokens INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL DEFAULT (unixepoch()),
  updated_at INTEGER NOT NULL DEFAULT (unixepoch())
);

CREATE INDEX IF NOT EXISTS idx_pr_runs_lookup
  ON pr_runs (repo, pr_number, kind, head_sha);
]]

function M.current_version(conn)
  local row, err = conn:query_one("PRAGMA user_version;")
  if err then
    return nil, err
  end
  return row and row.user_version or 0
end

function M.migrate(conn)
  return conn:transaction(function(c)
    local ver, err = M.current_version(c)
    if err then
      error(err)
    end
    if ver < 1 then
      assert(c:exec(MIGRATION_V1))
      assert(c:exec("PRAGMA user_version = 1;"))
    end
    if ver < 2 then
      assert(c:exec(MIGRATION_V2))
      assert(c:exec("PRAGMA user_version = 2;"))
    end
    return M.SCHEMA_VERSION
  end)
end

-- Upsert a repo-agnostic engineering preference. Reinforces evidence_count on conflict.
function M.upsert_memory(conn, mem)
  assert(type(mem) == "table", "memory entry must be a table")
  local sql = [[
    INSERT INTO memories (scope, topic, visibility, rule, rationale, confidence)
    VALUES (:scope, :topic, :visibility, :rule, :rationale, :confidence)
    ON CONFLICT (scope, topic) DO UPDATE SET
      visibility = excluded.visibility,
      rule = excluded.rule,
      rationale = excluded.rationale,
      confidence = excluded.confidence,
      evidence_count = memories.evidence_count + 1,
      active = 1,
      updated_at = unixepoch()
  ]]
  return conn:execute(sql, {
    scope = mem.scope,
    topic = mem.topic,
    visibility = mem.visibility or "public",
    rule = mem.rule,
    rationale = mem.rationale or "",
    confidence = mem.confidence or 0.8,
  })
end

-- Fetch active memories visible for a PR review.
-- External PRs only receive 'public' engineering standards; owner PRs also get 'owner_only'.
function M.load_memories(conn, opts)
  local is_owner = opts and opts.is_owner or false
  local min_conf = (opts and opts.min_confidence) or 0.0
  local limit = (opts and opts.limit) or 50

  if is_owner then
    return conn:query(
      [[
        SELECT id, scope, topic, visibility, rule, rationale, confidence, evidence_count
        FROM memories
        WHERE active = 1 AND confidence >= :min_conf
        ORDER BY confidence DESC, evidence_count DESC, updated_at DESC
        LIMIT :limit
      ]],
      { min_conf = min_conf, limit = limit }
    )
  end

  return conn:query(
    [[
      SELECT id, scope, topic, visibility, rule, rationale, confidence, evidence_count
      FROM memories
      WHERE active = 1 AND visibility = 'public' AND confidence >= :min_conf
      ORDER BY confidence DESC, evidence_count DESC, updated_at DESC
      LIMIT :limit
    ]],
    { min_conf = min_conf, limit = limit }
  )
end

-- Atomically claim a webhook delivery ID. Returns true if newly claimed, false if duplicate.
function M.claim_delivery(conn, delivery_id, event, repo, pr_number)
  local changes, err = conn:execute(
    [[
      INSERT OR IGNORE INTO deliveries (delivery_id, event, repo, pr_number)
      VALUES (?, ?, ?, ?)
    ]],
    { delivery_id, event, repo, pr_number or db.null }
  )
  if changes == nil then
    return nil, err
  end
  return changes == 1
end

-- Atomically claim a base branch for auto-merge serialization.
-- Succeeds if unclaimed, expired, or already held by the same PR.
function M.claim_merge_base(conn, repo, base_branch, pr_number, head_sha, ttl_secs)
  local ttl = ttl_secs or 900
  return conn:transaction(function(c)
    assert(
      c:execute(
        "DELETE FROM merge_claims WHERE repo = ? AND base_branch = ? AND expires_at <= unixepoch()",
        { repo, base_branch }
      )
    )

    local existing, err = c:query_one(
      "SELECT pr_number, head_sha FROM merge_claims WHERE repo = ? AND base_branch = ?",
      { repo, base_branch }
    )
    if err then
      error(err)
    end
    if existing and existing.pr_number ~= pr_number then
      return false
    end

    assert(c:execute(
      [[
        INSERT INTO merge_claims (repo, base_branch, pr_number, head_sha, claimed_at, expires_at)
        VALUES (?, ?, ?, ?, unixepoch(), unixepoch() + ?)
        ON CONFLICT (repo, base_branch) DO UPDATE SET
          head_sha = excluded.head_sha,
          claimed_at = unixepoch(),
          expires_at = unixepoch() + ?
      ]],
      { repo, base_branch, pr_number, head_sha, ttl, ttl }
    ))
    return true
  end)
end

function M.release_merge_base(conn, repo, base_branch, pr_number)
  local changes, err = conn:execute(
    "DELETE FROM merge_claims WHERE repo = ? AND base_branch = ? AND pr_number = ?",
    { repo, base_branch, pr_number }
  )
  if changes == nil then
    return nil, err
  end
  return changes > 0
end

return M
