local http_mod = require("http")
assert(http_mod == http)

-- 1. Input validation (offline)
local r1, e1 = http.request({ url = "ftp://example.com/file" })
assert(r1 == nil and type(e1) == "string", "non-http scheme must fail")

local r2, e2 = http.request({
  url = "http://127.0.0.1:1/",
  headers = { ["X-Bad"] = "foo\r\nInjected: yes" },
})
assert(r2 == nil and e2:find("invalid characters", 1, true) ~= nil, "CRLF injection must be blocked")

local r3, e3 = http.request({
  url = "http://127.0.0.1:1/",
  body_mode = "middle",
})
assert(r3 == nil and e3:find("body_mode", 1, true) ~= nil)

-- 2. Live HTTPS TLS verification + response parsing
local resp = assert(http.request({
  url = "https://example.com/",
  timeout_ms = 15000,
}))
assert(resp.status == 200, "expected 200 from example.com, got " .. tostring(resp.status))
assert(resp.body:find("Example Domain", 1, true) ~= nil)
assert(resp.truncated == false)
assert(type(resp.headers["content-type"]) == "string")
assert(resp.final_url == "https://example.com/")

-- 3. Head and tail truncation caps against live HTTPS response
local r_head = assert(http.request({
  url = "https://example.com/",
  max_body_bytes = 15,
  body_mode = "head",
  timeout_ms = 15000,
}))
assert(r_head.status == 200)
assert(r_head.truncated == true)
assert(r_head.body == resp.body:sub(1, 15))

local r_tail = assert(http.request({
  url = "https://example.com/",
  max_body_bytes = 15,
  body_mode = "tail",
  timeout_ms = 15000,
}))
assert(r_tail.status == 200)
assert(r_tail.truncated == true)
assert(r_tail.body == resp.body:sub(-15))

print("http tests ok (TLS + head/tail verified)")
