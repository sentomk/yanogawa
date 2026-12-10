local http_mod = require("http")
assert(http_mod == http)

local blocked_urls = {
  "http://127.0.0.1:1/",
  "https://127.0.0.1:443/",
  "http://169.254.169.254/latest/meta-data/",
  "http://10.0.0.1/",
  "http://172.16.0.1/",
  "http://192.168.1.1/",
  "http://[::1]:1/",
  "http://[fc00::1]/",
  "http://[::ffff:127.0.0.1]/",
}

for _, url in ipairs(blocked_urls) do
  local resp, err = http.request({ url = url, timeout_ms = 1000 })
  assert(resp == nil, "expected SSRF block for " .. url)
  assert(
    type(err) == "string" and err:find("blocked private or loopback IP", 1, true) ~= nil,
    "unexpected error for " .. url .. ": " .. tostring(err)
  )
end

-- Explicit allow_private=true bypasses the SSRF IP gate (connect fails normally instead)
local r_allow, err_allow = http.request({
  url = "http://127.0.0.1:1/",
  allow_private = true,
  timeout_ms = 500,
})
assert(r_allow == nil)
assert(
  type(err_allow) == "string" and err_allow:find("blocked private or loopback IP", 1, true) == nil,
  "allow_private should bypass SSRF check, got: " .. tostring(err_allow)
)

print("http security tests ok")
