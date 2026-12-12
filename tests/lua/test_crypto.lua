local c_mod = require("crypto")
assert(c_mod == crypto)
assert(type(crypto.now()) == "number" and crypto.now() > 1700000000)

-- 1. SHA-256 standard test vectors
assert(crypto.sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
assert(crypto.sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")

-- 2. HMAC-SHA256 RFC 4231 Test Case 2
assert(
  crypto.hmac_sha256_hex("Jefe", "what do ya want for nothing?")
    == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
)

-- 3. Constant-time equality
assert(crypto.constant_time_eq("secret-token", "secret-token") == true)
assert(crypto.constant_time_eq("secret-token", "secret-tokeN") == false)
assert(crypto.constant_time_eq("short", "longer") == false)

-- 4. GitHub webhook X-Hub-Signature-256 verification
local secret = "my-webhook-secret"
local payload = '{"action":"opened","number":42}'
local expected_mac = crypto.hmac_sha256_hex(secret, payload)
assert(crypto.verify_github_sig(secret, payload, "sha256=" .. expected_mac) == true)
assert(crypto.verify_github_sig(secret, payload, "sha256=" .. expected_mac:upper()) == true)
assert(crypto.verify_github_sig("wrong-secret", payload, "sha256=" .. expected_mac) == false)
assert(crypto.verify_github_sig(secret, payload .. " ", "sha256=" .. expected_mac) == false)
assert(crypto.verify_github_sig(secret, payload, "sha1=" .. expected_mac) == false)
assert(crypto.verify_github_sig(secret, payload, "invalid") == false)

-- 5. Base64 and Base64URL encoding
assert(crypto.base64_encode("hello world") == "aGVsbG8gd29ybGQ=")
assert(crypto.base64url_encode("hello world") == "aGVsbG8gd29ybGQ")
assert(crypto.base64url_encode("\xfb\xff\xfe") == "-__-")

-- 6. RS256 signing, verification, and GitHub App JWT generation
-- Throwaway RSA-2048 keypair generated solely for offline unit tests.
local priv_pem = table.concat({
  "-----BEGIN " .. "PRIVATE KEY-----",
  "MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQDpbYrNsGipLXFi",
  "RGuQpATiqNamNKDEzouo4JFnR7vFP2Rwl9k0dG+AIp5+f31XYavwp6xnje6v/LuF",
  "ljncQZNwr5xUso66ANKYJntvmaHkZYKSoZ/SUv6H/MtE1blK+nL8RXdpz98rlIAR",
  "U2qnpSozy98JnJRQWxnhczgLE1vLD8GnaRebIawHPQZ6HHsNQbvJ+HxYLvU9npRf",
  "I80bTHO9bFK2R4N7oQ1I5FJaWZJQJ77PfvMYLekZERGGNGAX2iEqRMP7E8+D5JBn",
  "lZCxqeh15YILN/3ZK+E/xKsT2cYcYQSM3ZdAy6DPGBil2H2mK3O3sLceG5GoHJLK",
  "wg0HryXJAgMBAAECggEAA7Au5sQYS0AEEBzrpCvrRdeMGLExLxriWwc9VOftwBaZ",
  "1CuaC3mhf2FMpswF43kQGevUTgiQkmhIYDp47JF+rmOf8TinB6pWqX/GKIPBapXu",
  "A7oZB9421lg4r/w+gsBFS9YfJmVZ7drZUSzDvSVfbtUUT5cRQtnFpWnII2ipZSJx",
  "X8fxr6QkTh3md2HTmHiJorJ0//hKGj1uDcN4hw/7vFUqunJlP4pWwQYDu1tyBMY4",
  "DF9IUXwLMS/iPMTx1JgkIbmG/ipR2v4aJnsheSQt3iy4dRO/iz/KKV9u4jKUAdVJ",
  "DJ/FR3NaxbjcKFbuqBwRp5tRHdql2B6uxLfoZbiHJwKBgQD0h7esJosTvP0ATYGq",
  "J074X97eY1BwyP21nXGDPXFePUnBsn8YDzll3V+OdV0cbeomC9sTCQgYRWNKkegB",
  "e1hvaJwx0oLi6VeAACUnd0kQL/48A3VJ3kFKpLk4YPoMxaAcNOZI1DeFu03iUGP3",
  "7LHme/4UEbLgerYSWUBkCBHzfwKBgQD0YIKz3u/bGZ6wsE1wx0J3dXMQMR7HEzbc",
  "uyORjaEJTvYsvMyS/r1eJvimYgmYEeVhvASdvLuW62S9xOj2BrI3yOmJdUBypTEv",
  "aPoAldA3fYHBceRrTAv8TEfUsMgv543ijmZValIKvdjUA1rP4ZfFbuFOlFEIgTPZ",
  "OJn7qbjqtwKBgGKXtf67K6gxsvDET1uDrduHDB0ufeh7oY/wgywfQe51V5+5kHTq",
  "7oGb2ENgHsKvrpDYhuQN6C2hDH+shJbUXLvOuet8rTlAS/9YD6Lx/YuBTkh0PH4k",
  "Fr8521RYBXnQ1NWKnq8OobRR6P0u3J/B15jOtYrx9+V6lJ6hTc0HU/WRAoGAUDvD",
  "jeS7IVdnB6HKuyVgyDHShlVqQngngg8bHXW/knvPTV7rV7O1Xs0yxAXaGoh9pDoD",
  "1foaKPG+EKQuzF/kcXZQXqYVc86SuHsh4cFOLHnTeTy4fxXntX0h9E3aXAgNSH3y",
  "UUboCsjMAMfdL/VkTBkcdh0yAbXR3Ra9T6gooz8CgYAMjgCBphHtX2O4K7pm1Gs/",
  "mqjYNIPY5IfwGQMP7QUKUjIpbkxdWevmhFSt1Dj1VVCET/VTjze/onf/jpAPVWDk",
  "kSvjgOc9+yWpCLZ+7c2mG3OY3Ae2o3fgQnp/2pcrSxlrHk0yCDTol039ANLxfAqr",
  "MZS71ECcj75KnOfoIglOig==",
  "-----END " .. "PRIVATE KEY-----",
}, "\n") .. "\n"

local pub_pem = table.concat({
  "-----BEGIN PUBLIC KEY-----",
  "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA6W2KzbBoqS1xYkRrkKQE",
  "4qjWpjSgxM6LqOCRZ0e7xT9kcJfZNHRvgCKefn99V2Gr8KesZ43ur/y7hZY53EGT",
  "cK+cVLKOugDSmCZ7b5mh5GWCkqGf0lL+h/zLRNW5Svpy/EV3ac/fK5SAEVNqp6Uq",
  "M8vfCZyUUFsZ4XM4CxNbyw/Bp2kXmyGsBz0Gehx7DUG7yfh8WC71PZ6UXyPNG0xz",
  "vWxStkeDe6ENSORSWlmSUCe+z37zGC3pGRERhjRgF9ohKkTD+xPPg+SQZ5WQsano",
  "deWCCzf92SvhP8SrE9nGHGEEjN2XQMugzxgYpdh9pitzt7C3HhuRqBySysINB68l",
  "yQIDAQAB",
  "-----END PUBLIC KEY-----",
}, "\n") .. "\n"

local raw_sig = assert(crypto.sign_rs256(priv_pem, "test-message"))
assert(#raw_sig == 256, "RSA-2048 signature must be 256 bytes")
assert(assert(crypto.verify_rs256(pub_pem, "test-message", raw_sig)) == true)
assert(assert(crypto.verify_rs256(priv_pem, "test-message", raw_sig)) == true)
local v_tampered, v_err = crypto.verify_rs256(pub_pem, "tampered", raw_sig)
assert(v_tampered == false and v_err == nil)

-- Verify GitHub App JWT structure and signature
local jwt = assert(crypto.github_app_jwt("123456", priv_pem, 1800000000))
local h_b64, p_b64, s_b64 = jwt:match("^([A-Za-z0-9_%-]+)%.([A-Za-z0-9_%-]+)%.([A-Za-z0-9_%-]+)$")
assert(h_b64 and p_b64 and s_b64, "JWT must have 3 base64url segments")
assert(h_b64 == crypto.base64url_encode('{"alg":"RS256","typ":"JWT"}'))
assert(p_b64 == crypto.base64url_encode('{"iat":1799999940,"exp":1800000540,"iss":"123456"}'))

-- Confirm JWT signature matches independent RS256 sign (RSASSA-PKCS1-v1_5 is deterministic)
local expected_jwt_sig = crypto.base64url_encode(assert(crypto.sign_rs256(priv_pem, h_b64 .. "." .. p_b64)))
assert(s_b64 == expected_jwt_sig, "JWT signature mismatch")

-- Reject malformed app_id
local bad_jwt, bad_err = crypto.github_app_jwt('123"bad', priv_pem, 1800000000)
assert(bad_jwt == nil and type(bad_err) == "string")

print("crypto tests ok")
