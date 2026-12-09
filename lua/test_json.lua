local j = require("json")
assert(j == json, "json module must be available globally and via require")

-- 1. Empty array vs empty object distinction (critical for LLM tool schemas)
local enc_empty_obj = assert(json.encode({}))
assert(enc_empty_obj == "{}", "plain {} must encode as {}, got: " .. enc_empty_obj)

local enc_empty_arr = assert(json.encode(json.array()))
assert(enc_empty_arr == "[]", "json.array() must encode as [], got: " .. enc_empty_arr)

local dec_empty_arr = assert(json.decode("[]"))
assert(json.is_array(dec_empty_arr), "decoded [] must be tagged as array")
assert(assert(json.encode(dec_empty_arr)) == "[]", "decoded [] must round-trip as []")

local dec_empty_obj = assert(json.decode("{}"))
assert(not json.is_array(dec_empty_obj), "decoded {} must not be tagged as array")
assert(assert(json.encode(dec_empty_obj)) == "{}", "decoded {} must round-trip as {}")

-- 2. Tool-calling schema shape with empty required array
local schema = {
  type = "object",
  properties = json.object({}),
  required = json.array(),
}
local schema_s = assert(json.encode(schema))
local schema_rt = assert(json.decode(schema_s))
assert(schema_rt.type == "object")
assert(json.is_array(schema_rt.required) and #schema_rt.required == 0)
assert(assert(json.encode(schema_rt.required)) == "[]")

-- 3. json.null round-trip (inside objects and arrays)
local nulled = assert(json.decode('{"a":null,"b":[1,null,true,"hi"]}'))
assert(nulled.a == json.null, "decoded null must equal json.null")
assert(nulled.b[1] == 1 and nulled.b[2] == json.null and nulled.b[3] == true and nulled.b[4] == "hi")
local nulled_rt = assert(json.decode(assert(json.encode(nulled))))
assert(nulled_rt.a == json.null and nulled_rt.b[2] == json.null)

-- 4. Numbers (int vs float) and UTF-8 / escaping
local vals = assert(json.decode('{"i":-42,"big":9007199254740992,"f":3.5,"s":"line1\\n\\t\\"ok\\" 日本語"}'))
assert(math.type(vals.i) == "integer" and vals.i == -42)
assert(math.type(vals.big) == "integer" and vals.big == 9007199254740992)
assert(math.type(vals.f) == "float" and vals.f == 3.5)
assert(vals.s == 'line1\n\t"ok" 日本語')

-- 5. Pretty output
local pretty = assert(json.encode({ k = json.array({ 1, 2 }) }, { pretty = true }))
assert(pretty:find("\n", 1, true) ~= nil, "pretty output must contain newlines")

-- 6. Error paths (must return nil, err instead of crashing)
local v1, e1 = json.decode("{invalid")
assert(v1 == nil and type(e1) == "string", "invalid JSON must return nil, err")

local v2, e2 = json.encode(0 / 0)
assert(v2 == nil and type(e2) == "string", "NaN must fail to encode")

local v3, e3 = json.encode(1 / 0)
assert(v3 == nil and type(e3) == "string", "Inf must fail to encode")

local cyclic = {}
cyclic.self = cyclic
local v4, e4 = json.encode(cyclic)
assert(v4 == nil and type(e4) == "string", "cyclic table must hit max depth error")

local mixed = { [1] = "a", foo = "bar" }
local v5, e5 = json.encode(mixed)
assert(v5 == nil and type(e5) == "string", "mixed integer/string table must fail to encode")

print("json tests ok")
