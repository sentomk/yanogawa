-- OpenRouter Chat Completions and multi-turn tool-use client for Yanogawa.

local M = {}
local Client = {}
Client.__index = Client

function M.new(cfg, opts)
  opts = opts or {}
  local self = setmetatable({
    cfg = cfg,
    http_request = opts.http_request or http.request,
    sleep_fn = opts.sleep_fn or sys.sleep_ms,
    backoff_ms = opts.backoff_ms or 1000,
  }, Client)
  return self
end

local function is_retryable_status(status)
  return status == 429 or status == 500 or status == 502 or status == 503 or status == 504
end

local function normalize_tool_calls(raw_calls)
  local out = {}
  if type(raw_calls) ~= "table" then
    return out
  end
  for i = 1, #raw_calls do
    local tc = raw_calls[i]
    local fn = tc["function"] or {}
    local raw_args = fn.arguments or ""
    local parsed_args = nil
    local args_err = nil

    if raw_args == "" then
      parsed_args = {}
    else
      local decoded, err = json.decode(raw_args)
      if decoded ~= nil and type(decoded) == "table" then
        parsed_args = decoded
      else
        args_err = err or "tool arguments must decode to a JSON object"
      end
    end

    out[#out + 1] = {
      id = tc.id or ("call_" .. tostring(i)),
      name = fn.name or "",
      arguments_raw = raw_args,
      arguments = parsed_args,
      arguments_err = args_err,
      raw = tc,
    }
  end
  return out
end

function Client:chat(opts)
  local api_key = opts.api_key or self.cfg.openrouter_api_key
  if not api_key or api_key == "" then
    return nil, "OPENROUTER_API_KEY is not configured"
  end

  local model = opts.model or self.cfg.review_model
  if not model or model == "" then
    return nil, "LLM model is not configured"
  end

  local payload = {
    model = model,
    messages = json.array(opts.messages or {}),
  }
  if opts.tools and #opts.tools > 0 then
    payload.tools = json.array(opts.tools)
  end
  if opts.tool_choice ~= nil then
    payload.tool_choice = opts.tool_choice
  end
  if opts.reasoning_effort and opts.reasoning_effort ~= "" then
    payload.reasoning = { effort = opts.reasoning_effort }
  end
  if opts.temperature ~= nil then
    payload.temperature = opts.temperature
  end
  if opts.max_tokens ~= nil then
    payload.max_tokens = opts.max_tokens
  end

  local body_str, enc_err = json.encode(payload)
  if not body_str then
    return nil, "failed to encode LLM request JSON: " .. tostring(enc_err)
  end

  local url = self.cfg.openrouter_api_base .. "/chat/completions"
  local headers = {
    ["Authorization"] = "Bearer " .. api_key,
    ["Content-Type"] = "application/json",
    ["Accept"] = "application/json",
    ["HTTP-Referer"] = "https://yanogawa.sentomk.me",
    ["X-Title"] = "Yanogawa",
  }

  local max_attempts = opts.retries or 3
  local last_resp, last_err = nil, nil

  for attempt = 1, max_attempts do
    local resp, err = self.http_request({
      url = url,
      method = "POST",
      headers = headers,
      body = body_str,
      timeout_ms = opts.timeout_ms or 120000,
      max_body_bytes = opts.max_body_bytes or (4 * 1024 * 1024),
    })
    if resp then
      last_resp = resp
      last_err = nil
      if not is_retryable_status(resp.status) or attempt == max_attempts then
        break
      end
      local retry_after = resp.headers and tonumber(resp.headers["retry-after"])
      if retry_after and retry_after > 0 and self.backoff_ms > 0 then
        local wait_ms = math.min(retry_after * 1000, 15000)
        self.sleep_fn(wait_ms)
      elseif self.backoff_ms > 0 then
        self.sleep_fn(self.backoff_ms * attempt)
      end
    else
      last_resp = nil
      last_err = err
      if attempt == max_attempts then
        break
      end
      if self.backoff_ms > 0 then
        self.sleep_fn(self.backoff_ms * attempt)
      end
    end
  end

  if not last_resp then
    return nil, "OpenRouter request failed: " .. tostring(last_err)
  end

  if last_resp.status < 200 or last_resp.status >= 300 then
    local snippet = last_resp.body or ""
    if #snippet > 500 then
      snippet = snippet:sub(1, 500)
    end
    return nil, string.format("OpenRouter HTTP %d: %s", last_resp.status, snippet)
  end

  local decoded, dec_err = json.decode(last_resp.body)
  if not decoded or type(decoded) ~= "table" then
    return nil, "failed to decode OpenRouter response: " .. tostring(dec_err)
  end
  if decoded.error then
    local emsg = type(decoded.error) == "table" and (decoded.error.message or json.encode(decoded.error))
      or tostring(decoded.error)
    return nil, "OpenRouter API error: " .. tostring(emsg)
  end

  local choice = decoded.choices and decoded.choices[1]
  if not choice or type(choice.message) ~= "table" then
    return nil, "OpenRouter response missing choices[1].message"
  end

  local msg = choice.message
  local content = type(msg.content) == "string" and msg.content or ""
  local usage = decoded.usage or {}

  return {
    content = content,
    tool_calls = normalize_tool_calls(msg.tool_calls),
    finish_reason = choice.finish_reason or "",
    model = decoded.model or model,
    usage = {
      prompt_tokens = tonumber(usage.prompt_tokens) or 0,
      completion_tokens = tonumber(usage.completion_tokens) or 0,
      total_tokens = tonumber(usage.total_tokens) or 0,
    },
    raw = decoded,
  }
end

-- Call OpenRouter Decisions API (System-One calibrated decisions via Jev).
-- opts = { model?, state, questions, timeout_ms?, retries? }
function Client:decide(opts)
  local api_key = opts.api_key or self.cfg.openrouter_api_key
  if not api_key or api_key == "" then
    return nil, "OPENROUTER_API_KEY is not configured"
  end

  local model = opts.model or self.cfg.decision_model
  if not model or model == "" then
    return nil, "decision model is not configured"
  end

  local payload = {
    model = model,
    state = tostring(opts.state or ""),
    questions = opts.questions or {},
  }
  local body_str, enc_err = json.encode(payload)
  if not body_str then
    return nil, "failed to encode Decisions request JSON: " .. tostring(enc_err)
  end

  local url = self.cfg.openrouter_decisions_url
    or (self.cfg.openrouter_api_base:gsub("/api/v1$", "") .. "/api/alpha/decisions")
  local headers = {
    ["Authorization"] = "Bearer " .. api_key,
    ["Content-Type"] = "application/json",
    ["Accept"] = "application/json",
    ["HTTP-Referer"] = "https://yanogawa.sentomk.me",
    ["X-Title"] = "Yanogawa",
  }

  local max_attempts = opts.retries or 3
  local last_resp, last_err = nil, nil

  for attempt = 1, max_attempts do
    local resp, err = self.http_request({
      url = url,
      method = "POST",
      headers = headers,
      body = body_str,
      timeout_ms = opts.timeout_ms or 20000,
      max_body_bytes = opts.max_body_bytes or (256 * 1024),
    })
    if resp then
      last_resp = resp
      last_err = nil
      if not is_retryable_status(resp.status) or attempt == max_attempts then
        break
      end
      local retry_after = resp.headers and tonumber(resp.headers["retry-after"])
      if retry_after and retry_after > 0 and self.backoff_ms > 0 then
        self.sleep_fn(math.min(retry_after * 1000, 15000))
      elseif self.backoff_ms > 0 then
        self.sleep_fn(self.backoff_ms * attempt)
      end
    else
      last_resp = nil
      last_err = err
      if attempt == max_attempts then
        break
      end
      if self.backoff_ms > 0 then
        self.sleep_fn(self.backoff_ms * attempt)
      end
    end
  end

  if not last_resp then
    return nil, "OpenRouter Decisions request failed: " .. tostring(last_err)
  end
  if last_resp.status < 200 or last_resp.status >= 300 then
    local snippet = (last_resp.body or ""):sub(1, 500)
    return nil, string.format("OpenRouter Decisions HTTP %d: %s", last_resp.status, snippet)
  end

  local decoded, dec_err = json.decode(last_resp.body)
  if not decoded or type(decoded) ~= "table" then
    return nil, "failed to decode Decisions response: " .. tostring(dec_err)
  end
  if decoded.error then
    local emsg = type(decoded.error) == "table" and (decoded.error.message or json.encode(decoded.error))
      or tostring(decoded.error)
    return nil, "OpenRouter Decisions error: " .. tostring(emsg)
  end
  if type(decoded.answers) ~= "table" then
    return nil, "OpenRouter Decisions response missing answers table"
  end

  local usage = decoded.usage or {}
  return {
    answers = decoded.answers,
    model = decoded.model or model,
    usage = {
      input_tokens = tonumber(usage.input_tokens) or tonumber(usage.prompt_tokens) or 0,
      output_tokens = tonumber(usage.output_tokens) or tonumber(usage.completion_tokens) or 0,
      cost = tonumber(usage.cost) or 0,
    },
    raw = decoded,
  }
end

local function encode_tool_output(val)
  if type(val) == "string" then
    return val
  end
  if type(val) == "table" then
    local s, err = json.encode(val)
    if s then
      return s
    end
    return '{"error":"failed to encode tool output: ' .. tostring(err) .. '"}'
  end
  return tostring(val)
end

-- Execute a multi-turn tool-use conversation.
-- Tool handlers return `result, err`. If `result == nil and err ~= nil`, the
-- error is returned to the model as a tool response so it can self-correct.
-- When a tool listed in `opts.terminal_tools` returns a non-nil result, the
-- loop terminates immediately and returns that result.
function Client:run_tool_loop(opts)
  local messages = {}
  for i = 1, #(opts.messages or {}) do
    messages[i] = opts.messages[i]
  end

  local handlers = opts.handlers or {}
  local terminal_tools = opts.terminal_tools or {}
  local max_turns = opts.max_turns or 12

  local total_usage = {
    prompt_tokens = 0,
    completion_tokens = 0,
    total_tokens = 0,
  }

  for turn = 1, max_turns do
    local res, err = self:chat({
      model = opts.model,
      messages = messages,
      tools = opts.tools,
      tool_choice = opts.tool_choice,
      reasoning_effort = opts.reasoning_effort,
      temperature = opts.temperature,
      max_tokens = opts.max_tokens,
      timeout_ms = opts.timeout_ms,
      retries = opts.retries,
    })
    if not res then
      return nil, err
    end

    total_usage.prompt_tokens = total_usage.prompt_tokens + res.usage.prompt_tokens
    total_usage.completion_tokens = total_usage.completion_tokens + res.usage.completion_tokens
    total_usage.total_tokens = total_usage.total_tokens + res.usage.total_tokens

    if #res.tool_calls == 0 then
      return {
        content = res.content,
        terminal_tool = nil,
        terminal_result = nil,
        turns = turn,
        usage = total_usage,
        model = res.model,
        messages = messages,
      }
    end

    local raw_calls = {}
    for i = 1, #res.tool_calls do
      local tc = res.tool_calls[i]
      raw_calls[i] = {
        id = tc.id,
        type = "function",
        ["function"] = {
          name = tc.name,
          arguments = tc.arguments_raw,
        },
      }
    end

    messages[#messages + 1] = {
      role = "assistant",
      content = res.content ~= "" and res.content or json.null,
      tool_calls = json.array(raw_calls),
    }

    for i = 1, #res.tool_calls do
      local tc = res.tool_calls[i]
      local tool_reply = nil

      if tc.arguments_err then
        tool_reply = encode_tool_output({
          error = "invalid JSON arguments: " .. tostring(tc.arguments_err),
        })
      else
        local fn = handlers[tc.name]
        if type(fn) ~= "function" then
          tool_reply = encode_tool_output({
            error = "unknown tool: " .. tostring(tc.name),
          })
        else
          local ok, val, tool_err = pcall(fn, tc.arguments)
          if not ok then
            tool_reply = encode_tool_output({
              error = "tool execution error: " .. tostring(val),
            })
          elseif val == nil and tool_err ~= nil then
            tool_reply = encode_tool_output({
              error = tostring(tool_err),
            })
          else
            if terminal_tools[tc.name] then
              return {
                content = res.content,
                terminal_tool = tc.name,
                terminal_result = val,
                turns = turn,
                usage = total_usage,
                model = res.model,
                messages = messages,
              }
            end
            tool_reply = encode_tool_output(val)
          end
        end
      end

      messages[#messages + 1] = {
        role = "tool",
        tool_call_id = tc.id,
        content = tool_reply,
      }
    end
  end

  return nil, string.format("tool loop exceeded max_turns (%d)", max_turns)
end

return M
