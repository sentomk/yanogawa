// Scan unified diff hunks without allocating objects for individual lines.
#include "mod_diff.h"

#include <charconv>
#include <new>
#include <string_view>

extern "C" {
#include "lauxlib.h"
}

namespace {
using View = std::string_view;
using Number = lua_Unsigned;
constexpr char kBodyType[] = "yanogawa.diff.body";

View next_line(View &input) {
  const size_t nl = input.find('\n');
  View line = input.substr(0, nl);
  input.remove_prefix(line.size() + (nl != View::npos));
  if (line.ends_with('\r'))
    line.remove_suffix(1);
  return line;
}

struct Range {
  Number start = 0;
  Number count = 1;
};

bool read_number(View &text, Number &n) {
  const auto [end, err] =
      std::from_chars(text.data(), text.data() + text.size(), n);
  if (err != std::errc{} || n > LUA_MAXINTEGER)
    return false;
  text.remove_prefix(end - text.data());
  return true;
}

bool read_range(View &text, Range &r) {
  if (!read_number(text, r.start))
    return false;
  if (text.starts_with(',')) {
    text.remove_prefix(1);
    // The Lua parser also accepts an empty count and defaults it to one.
    if (!text.empty() && text.front() >= '0' && text.front() <= '9')
      return read_number(text, r.count);
  }
  return true;
}

struct Header {
  Range left;
  Range right;
  View suffix;
};

bool read_header(View text, Header &h) {
  if (!text.starts_with("@@ -"))
    return false;
  text.remove_prefix(4);
  if (!read_range(text, h.left) || !text.starts_with(" +"))
    return false;
  text.remove_prefix(2);
  if (!read_range(text, h.right) || !text.starts_with(" @@"))
    return false;
  h.suffix = text.substr(3);
  return true;
}

struct Counts {
  Number left = 0;
  Number right = 0;
  Number additions = 0;
  Number deletions = 0;
};

// On return, input starts at the next header, metadata line, or EOF.
// Count observed lines so truncated hunks authorize only lines actually seen.
template <class Visitor>
Counts scan_body(View &input, const Header &h, Visitor visit) {
  Counts seen;
  while (!input.empty() &&
         (seen.left < h.left.count || seen.right < h.right.count)) {
    View rest = input;
    View line = next_line(rest);
    Header next{};
    if (line.starts_with("diff --git ") || read_header(line, next))
      break;
    input = rest;
    const char op = line.empty() ? ' ' : line.front();
    if (op == '\\') {
      visit(op, 0, line);
      continue;
    }
    if (op != ' ' && op != '+' && op != '-')
      continue;
    Number number =
        op == '-' ? h.left.start + seen.left : h.right.start + seen.right;
    visit(op, number, line.empty() ? line : line.substr(1));
    seen.left += op != '+';
    seen.right += op != '-';
    seen.additions += op == '+';
    seen.deletions += op == '-';
  }
  return seen;
}

// Trivially destructible userdata. Its single Lua uservalue keeps the source
// string alive, including when a caller retains just one hunk.
struct Body {
  Header header;
  View text;
  size_t rendered_size;
};

// Use the same byte layout for measurement and output, including padding.
template <class Append>
void annotated_line(char op, Number number, View text, Append append) {
  if (op == '\\') {
    append("        | ");
  } else {
    char digits[32];
    const auto end = std::to_chars(digits, digits + sizeof(digits), number).ptr;
    View decimal(digits, end - digits);
    append(op == '-' ? "L:" : "R:");
    if (decimal.size() < 5)
      append(View("     ").substr(decimal.size()));
    append(decimal);
    append(" | ");
    append(View(&op, 1));
  }
  append(text);
  append("\n");
}

void integer_field(lua_State *L, const char *name, lua_Integer value) {
  lua_pushinteger(L, value);
  lua_setfield(L, -2, name);
}

bool is_metadata(View line) {
  return line.starts_with("diff --git ") || line.starts_with("--- ") ||
         line.starts_with("+++ ") || line.starts_with("new file mode ") ||
         line.starts_with("deleted file mode ") ||
         line.starts_with("rename from ") || line.starts_with("rename to ") ||
         line.starts_with("Binary files ") || line == "GIT binary patch";
}

// next_section(raw, byte_offset) -> next_offset, metadata_string | hunk_table
int next_section(lua_State *L) {
  size_t size;
  const char *data = luaL_checklstring(L, 1, &size);
  const lua_Integer offset = luaL_checkinteger(L, 2);
  luaL_argcheck(L, offset >= 0 && static_cast<Number>(offset) <= size, 2,
                "offset out of bounds");
  View input(data + offset, size - offset);
  while (!input.empty()) {
    View line = next_line(input);
    Header h{};
    if (!read_header(line, h)) {
      if (!is_metadata(line))
        continue;
      lua_pushinteger(L, size - input.size());
      lua_pushlstring(L, line.data(), line.size());
      return 2;
    }
    View body = input;
    size_t rendered_size = 0;
    const Counts seen =
        scan_body(input, h, [&](char op, Number number, View text) {
          annotated_line(op, number, text,
                         [&](View part) { rendered_size += part.size(); });
        });
    body = body.substr(0, body.size() - input.size());
    if ((seen.left && seen.left - 1 > LUA_MAXINTEGER - h.left.start) ||
        (seen.right && seen.right - 1 > LUA_MAXINTEGER - h.right.start))
      return luaL_error(L, "diff line number out of range");

    lua_pushinteger(L, size - input.size());
    lua_createtable(L, 0, 11);
    integer_field(L, "rendered_size", rendered_size);
    integer_field(L, "old_start", h.left.start);
    integer_field(L, "old_count", h.left.count);
    integer_field(L, "new_start", h.right.start);
    integer_field(L, "new_count", h.right.count);
    integer_field(L, "left_count", seen.left);
    integer_field(L, "right_count", seen.right);
    integer_field(L, "additions", seen.additions);
    integer_field(L, "deletions", seen.deletions);
    lua_pushlstring(L, h.suffix.data(), h.suffix.size());
    lua_setfield(L, -2, "header");
    void *storage = lua_newuserdatauv(L, sizeof(Body), 1);
    new (storage) Body{h, body, rendered_size};
    luaL_setmetatable(L, kBodyType);
    lua_pushvalue(L, 1);
    lua_setiuservalue(L, -2, 1);
    lua_setfield(L, -2, "body");
    return 2;
  }
  return 0;
}

// The caller only renders hunks belonging to a file that fits the budget.
int render_body(lua_State *L) {
  const auto &b = *static_cast<const Body *>(luaL_checkudata(L, 1, kBodyType));
  luaL_Buffer buffer;
  luaL_buffinitsize(L, &buffer, b.rendered_size);
  View input = b.text;
  scan_body(input, b.header, [&](char op, Number number, View text) {
    annotated_line(op, number, text, [&](View part) {
      luaL_addlstring(&buffer, part.data(), part.size());
    });
  });
  luaL_pushresult(&buffer);
  return 1;
}
} // namespace

extern "C" int yg_luaopen_diff_core(lua_State *L) {
  luaL_newmetatable(L, kBodyType);
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_pop(L, 1);
  static const luaL_Reg funcs[] = {{"next_section", next_section},
                                   {"render_body", render_body},
                                   {nullptr, nullptr}};
  luaL_newlib(L, funcs);
  return 1;
}
