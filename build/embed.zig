const std = @import("std");

const EmbeddedMod = struct {
    rel_path: []const u8,
    mod_name: []const u8,
    data: []const u8,
};

pub fn register(b: *std.Build, mod: *std.Build.Module) void {
    const io = b.graph.io;
    var lua_dir = b.root.openDir(io, "lua", .{ .iterate = true }) catch |err| {
        std.debug.panic("failed to open lua/: {s}", .{@errorName(err)});
    };
    defer lua_dir.close(io);

    var walker = lua_dir.walk(b.allocator) catch @panic("OOM");
    defer walker.deinit();

    var mods: std.ArrayList(EmbeddedMod) = .empty;
    while (walker.next(io) catch |err| {
        std.debug.panic("failed to walk lua/: {s}", .{@errorName(err)});
    }) |entry| {
        if (entry.kind != .file) continue;
        if (!std.mem.endsWith(u8, entry.path, ".lua")) continue;
        if (std.mem.startsWith(u8, entry.basename, "test_") or std.mem.eql(u8, entry.basename, "smoke.lua")) {
            continue;
        }

        const rel_copy = b.allocator.dupe(u8, entry.path) catch @panic("OOM");
        const mod_name = pathToModuleName(b.allocator, rel_copy);
        const data = lua_dir.readFileAlloc(io, rel_copy, b.allocator, .limited(2 * 1024 * 1024)) catch |err| {
            std.debug.panic("failed to read lua/{s}: {s}", .{ rel_copy, @errorName(err) });
        };

        mods.append(b.allocator, .{
            .rel_path = rel_copy,
            .mod_name = mod_name,
            .data = data,
        }) catch @panic("OOM");
    }

    std.mem.sort(EmbeddedMod, mods.items, {}, struct {
        fn lessThan(_: void, lhs: EmbeddedMod, rhs: EmbeddedMod) bool {
            return std.mem.order(u8, lhs.mod_name, rhs.mod_name) == .lt;
        }
    }.lessThan);

    var out: std.ArrayList(u8) = .empty;
    appendSlice(b.allocator, &out,
        \\#ifndef YANOGAWA_EMBEDDED_LUA_H
        \\#define YANOGAWA_EMBEDDED_LUA_H
        \\
        \\#include <stddef.h>
        \\
        \\typedef struct {
        \\  const char *name;
        \\  const char *chunk_name;
        \\  const unsigned char *data;
        \\  size_t len;
        \\} YgEmbeddedLuaMod;
        \\
        \\
    );

    var num_buf: [128]u8 = undefined;
    for (mods.items, 0..) |m, idx| {
        const hdr = std.fmt.bufPrint(&num_buf, "static const unsigned char yg_emb_lua_{d}[] = {{\n", .{idx}) catch unreachable;
        appendSlice(b.allocator, &out, hdr);
        for (m.data, 0..) |byte, bi| {
            if (bi % 16 == 0) appendSlice(b.allocator, &out, "  ");
            const bstr = std.fmt.bufPrint(&num_buf, "0x{x:0>2},", .{byte}) catch unreachable;
            appendSlice(b.allocator, &out, bstr);
            if (bi % 16 == 15 or bi + 1 == m.data.len) {
                appendSlice(b.allocator, &out, "\n");
            } else {
                appendSlice(b.allocator, &out, " ");
            }
        }
        appendSlice(b.allocator, &out, "};\n\n");
    }

    appendSlice(b.allocator, &out, "static const YgEmbeddedLuaMod yg_embedded_lua_mods[] = {\n");
    for (mods.items, 0..) |m, idx| {
        appendSlice(b.allocator, &out, "  {\"");
        appendSlice(b.allocator, &out, m.mod_name);
        appendSlice(b.allocator, &out, "\", \"@embedded/");
        appendPosixPath(b.allocator, &out, m.rel_path);
        appendSlice(b.allocator, &out, "\", ");
        const ref = std.fmt.bufPrint(&num_buf, "yg_emb_lua_{d}, {d}u}},\n", .{ idx, m.data.len }) catch unreachable;
        appendSlice(b.allocator, &out, ref);
    }
    appendSlice(b.allocator, &out,
        \\};
        \\
        \\#define YG_EMBEDDED_LUA_COUNT (sizeof(yg_embedded_lua_mods) / sizeof(yg_embedded_lua_mods[0]))
        \\
        \\#endif
        \\
    );

    const wf = b.addWriteFiles();
    _ = wf.add("embedded_lua.h", out.items);
    mod.addIncludePath(wf.getDirectory());
    mod.addCMacro("YG_HAS_EMBEDDED_LUA", "1");
}

fn appendSlice(alloc: std.mem.Allocator, list: *std.ArrayList(u8), s: []const u8) void {
    list.appendSlice(alloc, s) catch @panic("OOM");
}

fn appendPosixPath(alloc: std.mem.Allocator, list: *std.ArrayList(u8), path: []const u8) void {
    for (path) |ch| {
        list.append(alloc, if (ch == '\\') '/' else ch) catch @panic("OOM");
    }
}

fn pathToModuleName(alloc: std.mem.Allocator, rel_path: []const u8) []const u8 {
    var trimmed = rel_path[0 .. rel_path.len - 4]; // strip ".lua"
    if (std.mem.endsWith(u8, trimmed, "/init") or std.mem.endsWith(u8, trimmed, "\\init")) {
        trimmed = trimmed[0 .. trimmed.len - 5];
    }
    const buf = alloc.alloc(u8, trimmed.len) catch @panic("OOM");
    for (trimmed, 0..) |ch, i| {
        buf[i] = if (ch == '/' or ch == '\\') '.' else ch;
    }
    return buf;
}
