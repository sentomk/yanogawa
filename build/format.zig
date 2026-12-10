const std = @import("std");

pub fn register(b: *std.Build) void {
    const fmt_step = b.step("fmt", "Format first-party source files");
    addTasks(b, fmt_step, false);

    const fmt_check_step = b.step("fmt-check", "Verify source formatting without modifying files");
    addTasks(b, fmt_check_step, true);
}

fn addTasks(b: *std.Build, parent: *std.Build.Step, check: bool) void {
    const zig_fmt = b.addFmt(.{
        .paths = &.{ b.path("build.zig"), b.path("build") },
        .check = check,
    });
    parent.dependOn(&zig_fmt.step);

    const c_files = collectSourceFiles(b, &.{ "src", "tests" }, &.{ ".c", ".h", ".cc", ".cpp", ".hpp" });
    if (c_files.len > 0) {
        const clang_cmd = b.addSystemCommand(&.{ "clang-format", "--style=file" });
        if (check) {
            clang_cmd.addArgs(&.{ "--dry-run", "--Werror" });
        } else {
            clang_cmd.addArg("-i");
        }
        for (c_files) |rel_path| {
            clang_cmd.addFileArg(b.path(rel_path));
        }
        parent.dependOn(&clang_cmd.step);
    }

    const stylua_cmd = b.addSystemCommand(&.{"stylua"});
    if (check) stylua_cmd.addArg("--check");
    stylua_cmd.addArg("lua");
    parent.dependOn(&stylua_cmd.step);

    const biome_cmd = b.addSystemCommand(&.{ "biome", "format" });
    if (!check) biome_cmd.addArg("--write");
    biome_cmd.addArgs(&.{
        "web/app.js",
        "web/style.css",
        "yanogawa.example.json",
        "biome.json",
    });
    parent.dependOn(&biome_cmd.step);

    if (b.graph.host.result.os.tag != .windows) {
        const sh_cmd = b.addSystemCommand(&.{ "bash", "-n", "deploy/cutover.sh" });
        parent.dependOn(&sh_cmd.step);
    }
}

fn collectSourceFiles(
    b: *std.Build,
    dir_names: []const []const u8,
    exts: []const []const u8,
) []const []const u8 {
    const io = b.graph.io;
    var list: std.ArrayList([]const u8) = .empty;

    for (dir_names) |dir_name| {
        var dir = b.root.openDir(io, dir_name, .{ .iterate = true }) catch |err| {
            if (err == error.FileNotFound) continue;
            std.debug.panic("failed to open {s}: {s}", .{ dir_name, @errorName(err) });
        };
        defer dir.close(io);

        var walker = dir.walk(b.allocator) catch @panic("OOM");
        defer walker.deinit();

        while (walker.next(io) catch |err| {
            std.debug.panic("failed to walk {s}: {s}", .{ dir_name, @errorName(err) });
        }) |entry| {
            if (entry.kind != .file) continue;
            for (exts) |ext| {
                if (std.mem.endsWith(u8, entry.path, ext)) {
                    list.append(b.allocator, b.pathJoin(&.{ dir_name, entry.path })) catch @panic("OOM");
                    break;
                }
            }
        }
    }

    std.mem.sort([]const u8, list.items, {}, struct {
        fn lessThan(_: void, lhs: []const u8, rhs: []const u8) bool {
            return std.mem.order(u8, lhs, rhs) == .lt;
        }
    }.lessThan);

    return list.items;
}
