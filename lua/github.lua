-- GitHub App REST and GraphQL client for Yanogawa.
-- Handles RS256 App JWT generation, installation token caching, retries,
-- persistent PR comments, reviews, checks, tail-capped CI logs, and merges.

local config = require("config")

local M = {}
local Client = {}
Client.__index = Client

-- Exact UTC ISO-8601 timestamp ("YYYY-MM-DDTHH:MM:SSZ") to Unix epoch seconds.
function M.parse_iso8601(ts)
  if type(ts) ~= "string" then
    return nil
  end
  local y, mo, d, h, mi, s = ts:match("^(%d%d%d%d)%-(%d%d)%-(%d%d)T(%d%d):(%d%d):(%d%d)Z$")
  if not y then
    return nil
  end
  y, mo, d = tonumber(y), tonumber(mo), tonumber(d)
  h, mi, s = tonumber(h), tonumber(mi), tonumber(s)

  -- Howard Hinnant civil-date algorithm (days since 1970-01-01).
  if mo <= 2 then
    y = y - 1
  end
  local era = math.floor(y / 400)
  local yoe = y - era * 400
  local m_adj = mo > 2 and (mo - 3) or (mo + 9)
  local doy = math.floor((153 * m_adj + 2) / 5) + d - 1
  local doe = yoe * 365 + math.floor(yoe / 4) - math.floor(yoe / 100) + doy
  local days = era * 146097 + doe - 719468
  return days * 86400 + h * 3600 + mi * 60 + s
end

function M.url_encode_segment(s)
  return (
    tostring(s):gsub("([^A-Za-z0-9%._~%-])", function(c)
      return string.format("%%%02X", string.byte(c))
    end)
  )
end

function M.url_encode_ref(ref)
  local parts = {}
  for seg in tostring(ref):gmatch("[^/]+") do
    parts[#parts + 1] = M.url_encode_segment(seg)
  end
  return table.concat(parts, "/")
end

function M.new(cfg, opts)
  opts = opts or {}
  local self = setmetatable({
    cfg = cfg,
    http_request = opts.http_request or http.request,
    now_fn = opts.now_fn or crypto.now,
    sleep_fn = opts.sleep_fn or sys.sleep_ms,
    backoff_ms = opts.backoff_ms or 500,
    _token_cache = {},
  }, Client)
  return self
end

function Client:_app_jwt()
  local app_id = self.cfg.github_app_id
  if not app_id or app_id == "" then
    return nil, "GITHUB_APP_ID is not configured"
  end
  local pem, err = config.resolve_private_key(self.cfg)
  if not pem then
    return nil, err
  end
  return crypto.github_app_jwt(tostring(app_id), pem, self.now_fn())
end

function Client:get_installation_token(installation_id)
  if installation_id == nil then
    if self.cfg.github_token and self.cfg.github_token ~= "" then
      return self.cfg.github_token
    end
    return nil, "installation_id is required when GITHUB_TOKEN is not set"
  end

  local key = tostring(installation_id)
  local now = self.now_fn()
  local cached = self._token_cache[key]
  if cached and cached.expires_at > now + 120 then
    return cached.token
  end

  local jwt, jwt_err = self:_app_jwt()
  if not jwt then
    return nil, jwt_err
  end

  local resp, req_err = self.http_request({
    url = self.cfg.github_api_base .. "/app/installations/" .. key .. "/access_tokens",
    method = "POST",
    headers = {
      ["Authorization"] = "Bearer " .. jwt,
      ["Accept"] = "application/vnd.github+json",
      ["X-GitHub-Api-Version"] = "2022-11-28",
      ["User-Agent"] = "Yanogawa/0.1",
    },
    body = "{}",
    timeout_ms = 20000,
  })
  if not resp then
    return nil, "installation token request failed: " .. tostring(req_err)
  end
  if resp.status < 200 or resp.status >= 300 then
    return nil, string.format("installation token HTTP %d: %s", resp.status, resp.body or "")
  end

  local data, dec_err = json.decode(resp.body)
  if not data or type(data.token) ~= "string" then
    return nil, "invalid installation token response: " .. tostring(dec_err)
  end

  local expires_at = M.parse_iso8601(data.expires_at) or (now + 3000)
  self._token_cache[key] = {
    token = data.token,
    expires_at = expires_at,
  }
  return data.token
end

local function should_retry(method, status)
  if status == 502 or status == 503 or status == 504 then
    return true
  end
  if status == 500 and (method == "GET" or method == "HEAD") then
    return true
  end
  return false
end

function Client:request(opts)
  local method = (opts.method or "GET"):upper()
  local token, tok_err = self:get_installation_token(opts.installation_id)
  if not token then
    return nil, tok_err
  end

  local headers = {
    ["Authorization"] = "Bearer " .. token,
    ["Accept"] = opts.accept or "application/vnd.github+json",
    ["X-GitHub-Api-Version"] = "2022-11-28",
    ["User-Agent"] = "Yanogawa/0.1",
  }
  if opts.headers then
    for k, v in pairs(opts.headers) do
      headers[k] = v
    end
  end

  local body_str = opts.body
  if type(body_str) == "table" then
    local encoded, enc_err = json.encode(body_str)
    if not encoded then
      return nil, "failed to encode JSON body: " .. tostring(enc_err)
    end
    body_str = encoded
    if not headers["Content-Type"] then
      headers["Content-Type"] = "application/json"
    end
  end

  local url = opts.url or (self.cfg.github_api_base .. opts.path)
  local max_attempts = opts.retries or 3
  local last_resp, last_err = nil, nil

  for attempt = 1, max_attempts do
    local resp, err = self.http_request({
      url = url,
      method = method,
      headers = headers,
      body = body_str,
      timeout_ms = opts.timeout_ms or 30000,
      max_body_bytes = opts.max_body_bytes,
      body_mode = opts.body_mode,
      follow_redirects = opts.follow_redirects,
    })
    if resp then
      last_resp = resp
      last_err = nil
      if not should_retry(method, resp.status) or attempt == max_attempts then
        break
      end
    else
      last_resp = nil
      last_err = err
      if attempt == max_attempts then
        break
      end
    end
    if self.backoff_ms > 0 then
      self.sleep_fn(self.backoff_ms * attempt)
    end
  end

  if not last_resp then
    return nil, "GitHub API request failed: " .. tostring(last_err)
  end

  local status = last_resp.status
  if opts.allow_statuses and opts.allow_statuses[status] then
    -- Caller explicitly handles this non-2xx status.
  elseif status < 200 or status >= 300 then
    local detail = last_resp.body or ""
    if #detail > 400 then
      detail = detail:sub(1, 400)
    end
    return nil, string.format("GitHub API %s %s failed (HTTP %d): %s", method, opts.path or url, status, detail), status
  end

  if opts.raw or status == 204 or not last_resp.body or last_resp.body == "" then
    return last_resp.body or "", nil, status, last_resp
  end

  local ct = last_resp.headers and last_resp.headers["content-type"] or ""
  if ct == "" or ct:find("json", 1, true) then
    local decoded, dec_err = json.decode(last_resp.body)
    if not decoded then
      return nil, "failed to decode GitHub JSON response: " .. tostring(dec_err), status
    end
    return decoded, nil, status, last_resp
  end

  return last_resp.body, nil, status, last_resp
end

function Client:get_pr(owner, repo, pr_number, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/pulls/%d", owner, repo, pr_number),
    installation_id = installation_id,
  })
end

function Client:get_pr_diff(owner, repo, pr_number, installation_id, max_bytes)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/pulls/%d", owner, repo, pr_number),
    accept = "application/vnd.github.v3.diff",
    raw = true,
    max_body_bytes = max_bytes or (4 * 1024 * 1024),
    installation_id = installation_id,
  })
end

function Client:list_pr_files(owner, repo, pr_number, installation_id)
  local all = {}
  for page = 1, 10 do
    local items, err = self:request({
      method = "GET",
      path = string.format("/repos/%s/%s/pulls/%d/files?per_page=100&page=%d", owner, repo, pr_number, page),
      installation_id = installation_id,
    })
    if not items then
      return nil, err
    end
    for i = 1, #items do
      all[#all + 1] = items[i]
    end
    if #items < 100 then
      break
    end
  end
  return all
end

function Client:list_issue_comments(owner, repo, pr_number, installation_id)
  local all = {}
  for page = 1, 10 do
    local items, err = self:request({
      method = "GET",
      path = string.format("/repos/%s/%s/issues/%d/comments?per_page=100&page=%d", owner, repo, pr_number, page),
      installation_id = installation_id,
    })
    if not items then
      return nil, err
    end
    for i = 1, #items do
      all[#all + 1] = items[i]
    end
    if #items < 100 then
      break
    end
  end
  return all
end

function Client:create_issue_comment(owner, repo, pr_number, body, installation_id)
  return self:request({
    method = "POST",
    path = string.format("/repos/%s/%s/issues/%d/comments", owner, repo, pr_number),
    body = { body = body },
    installation_id = installation_id,
  })
end

function Client:update_issue_comment(owner, repo, comment_id, body, installation_id)
  return self:request({
    method = "PATCH",
    path = string.format("/repos/%s/%s/issues/comments/%d", owner, repo, comment_id),
    body = { body = body },
    installation_id = installation_id,
  })
end

-- Update an existing bot comment matching marker in place, or create a new one.
function Client:upsert_persistent_comment(owner, repo, pr_number, marker, body, installation_id)
  local comments, err = self:list_issue_comments(owner, repo, pr_number, installation_id)
  if not comments then
    return nil, err
  end

  local bot_login = (self.cfg.bot_login or ""):lower()
  for i = #comments, 1, -1 do
    local c = comments[i]
    local login = (c.user and c.user.login or ""):lower()
    if (bot_login == "" or login == bot_login) and type(c.body) == "string" and c.body:find(marker, 1, true) then
      return self:update_issue_comment(owner, repo, c.id, body, installation_id)
    end
  end

  return self:create_issue_comment(owner, repo, pr_number, body, installation_id)
end

-- Update an existing persistent comment if one already exists; return nil
-- without creating a new comment when none is found.
function Client:update_existing_persistent_comment(owner, repo, pr_number, marker, body, installation_id)
  local comments, err = self:list_issue_comments(owner, repo, pr_number, installation_id)
  if not comments then
    return nil, err
  end

  local bot_login = (self.cfg.bot_login or ""):lower()
  for i = #comments, 1, -1 do
    local c = comments[i]
    local login = (c.user and c.user.login or ""):lower()
    if (bot_login == "" or login == bot_login) and type(c.body) == "string" and c.body:find(marker, 1, true) then
      return self:update_issue_comment(owner, repo, c.id, body, installation_id)
    end
  end

  return nil, nil
end

function Client:submit_review(owner, repo, pr_number, commit_id, event, body, comments, installation_id)
  local payload = {
    commit_id = commit_id,
    event = event,
    body = body or "",
  }
  if comments and #comments > 0 then
    payload.comments = json.array(comments)
  end
  return self:request({
    method = "POST",
    path = string.format("/repos/%s/%s/pulls/%d/reviews", owner, repo, pr_number),
    body = payload,
    installation_id = installation_id,
  })
end

function Client:list_check_runs(owner, repo, ref, installation_id)
  local res, err = self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/commits/%s/check-runs?per_page=100", owner, repo, M.url_encode_segment(ref)),
    installation_id = installation_id,
  })
  if not res then
    return nil, err
  end
  return res.check_runs or {}
end

function Client:get_job_logs_tail(owner, repo, job_id, max_bytes, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/actions/jobs/%d/logs", owner, repo, job_id),
    raw = true,
    body_mode = "tail",
    max_body_bytes = max_bytes or (256 * 1024),
    follow_redirects = true,
    timeout_ms = 60000,
    installation_id = installation_id,
  })
end

function Client:merge_pr(owner, repo, pr_number, expected_sha, merge_method, installation_id)
  local payload = {
    merge_method = merge_method or "squash",
  }
  if expected_sha and expected_sha ~= "" then
    payload.sha = expected_sha
  end
  return self:request({
    method = "PUT",
    path = string.format("/repos/%s/%s/pulls/%d/merge", owner, repo, pr_number),
    body = payload,
    installation_id = installation_id,
  })
end

function Client:delete_branch(owner, repo, branch, installation_id)
  return self:request({
    method = "DELETE",
    path = string.format("/repos/%s/%s/git/refs/heads/%s", owner, repo, M.url_encode_ref(branch)),
    installation_id = installation_id,
  })
end

function Client:graphql(query, variables, installation_id)
  local payload = { query = query }
  if variables then
    payload.variables = variables
  end
  local res, err = self:request({
    method = "POST",
    path = "/graphql",
    body = payload,
    installation_id = installation_id,
  })
  if not res then
    return nil, err
  end
  if res.errors and #res.errors > 0 then
    local msg = res.errors[1].message or "GraphQL error"
    return nil, "GitHub GraphQL error: " .. tostring(msg)
  end
  return res.data
end

function Client:resolve_review_thread(thread_id, installation_id)
  local query = [[
    mutation($threadId: ID!) {
      resolveReviewThread(input: { threadId: $threadId }) {
        thread { id isResolved }
      }
    }
  ]]
  return self:graphql(query, { threadId = thread_id }, installation_id)
end

function Client:get_repo(owner, repo, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s", owner, repo),
    installation_id = installation_id,
  })
end

function Client:list_open_prs(owner, repo, installation_id, opts)
  opts = opts or {}
  local qs = "state=open&sort=updated&direction=desc&per_page=" .. tostring(opts.per_page or 30)
  if opts.base and opts.base ~= "" then
    qs = qs .. "&base=" .. M.url_encode_segment(opts.base)
  end
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/pulls?%s", owner, repo, qs),
    installation_id = installation_id,
  })
end

function Client:list_pr_reviews(owner, repo, pr_number, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/pulls/%d/reviews?per_page=100", owner, repo, pr_number),
    installation_id = installation_id,
  })
end

function Client:get_combined_status(owner, repo, ref, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/commits/%s/status", owner, repo, M.url_encode_segment(ref)),
    installation_id = installation_id,
  })
end

function Client:get_branch(owner, repo, branch, installation_id)
  return self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/branches/%s", owner, repo, M.url_encode_ref(branch)),
    installation_id = installation_id,
  })
end

function Client:get_branch_protection(owner, repo, branch, installation_id)
  local data, err, status = self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/branches/%s/protection", owner, repo, M.url_encode_ref(branch)),
    allow_statuses = { [404] = true, [403] = true },
    installation_id = installation_id,
  })
  if not data then
    return nil, err
  end
  if status == 404 or status == 403 then
    return nil, nil, status
  end
  return data, nil, status
end

function Client:get_branch_rules(owner, repo, branch, installation_id)
  local data, err, status = self:request({
    method = "GET",
    path = string.format("/repos/%s/%s/rules/branches/%s", owner, repo, M.url_encode_ref(branch)),
    allow_statuses = { [404] = true, [403] = true },
    installation_id = installation_id,
  })
  if not data then
    return nil, err
  end
  if status == 404 or status == 403 then
    return {}, nil, status
  end
  return type(data) == "table" and data or {}, nil, status
end

function Client:list_review_threads(owner, repo, pr_number, installation_id)
  local query = [[
    query($owner: String!, $repo: String!, $number: Int!) {
      repository(owner: $owner, name: $repo) {
        pullRequest(number: $number) {
          reviewThreads(first: 100) {
            nodes {
              id
              isResolved
              comments(first: 10) {
                nodes {
                  author { login }
                  body
                }
              }
            }
          }
        }
      }
    }
  ]]
  local data, err = self:graphql(query, {
    owner = owner,
    repo = repo,
    number = pr_number,
  }, installation_id)
  if not data then
    return nil, err
  end
  local pr = data.repository and data.repository.pullRequest
  local nodes = pr and pr.reviewThreads and pr.reviewThreads.nodes
  return type(nodes) == "table" and nodes or {}
end

return M
