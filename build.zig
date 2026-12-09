const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const mod = b.createModule(.{
        .root_source_file = null,
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });

    const exe = b.addExecutable(.{
        .name = "yanogawa",
        .root_module = mod,
    });

    mod.addIncludePath(b.path("src"));
    mod.addIncludePath(b.path("third_party/lua"));
    mod.addIncludePath(b.path("third_party/yyjson"));
    mod.addIncludePath(b.path("third_party/sqlite"));

    const os_tag = target.result.os.tag;

    // Compile Lua 5.5 core and safe standard libraries only.
    // Omit liolib.c, loslib.c, ldblib.c, linit.c, and dlopen support.
    const lua_flags: []const []const u8 = if (os_tag == .windows) &.{
        "-std=c99",
        "-Wno-deprecated-declarations",
    } else &.{
        "-std=c99",
        "-DLUA_USE_POSIX",
        "-Wno-deprecated-declarations",
    };
    mod.addCSourceFiles(.{
        .root = b.path("third_party/lua"),
        .files = &.{
            // Core VM
            "lapi.c",
            "lcode.c",
            "lctype.c",
            "ldebug.c",
            "ldo.c",
            "ldump.c",
            "lfunc.c",
            "lgc.c",
            "llex.c",
            "lmem.c",
            "lobject.c",
            "lopcodes.c",
            "lparser.c",
            "lstate.c",
            "lstring.c",
            "ltable.c",
            "ltm.c",
            "lundump.c",
            "lvm.c",
            "lzio.c",
            // Safe standard libraries
            "lauxlib.c",
            "lbaselib.c",
            "lcorolib.c",
            "lmathlib.c",
            "loadlib.c",
            "lstrlib.c",
            "ltablib.c",
            "lutf8lib.c",
        },
        .flags = lua_flags,
    });

    mod.addCSourceFiles(.{
        .root = b.path("third_party/yyjson"),
        .files = &.{
            "yyjson.c",
        },
        .flags = &.{
            "-std=c99",
        },
    });

    mod.addCSourceFiles(.{
        .root = b.path("third_party/sqlite"),
        .files = &.{
            "sqlite3.c",
        },
        .flags = &.{
            "-std=c99",
            "-DSQLITE_THREADSAFE=1",
            "-DSQLITE_DEFAULT_FOREIGN_KEYS=1",
            "-DSQLITE_DEFAULT_MEMSTATUS=0",
            "-DSQLITE_DQS=0",
            "-DSQLITE_OMIT_DEPRECATED",
            "-DSQLITE_OMIT_LOAD_EXTENSION",
            "-DSQLITE_ENABLE_FTS5",
            "-Wno-deprecated-declarations",
        },
    });

    const c_flags: []const []const u8 = &.{
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
    };
    mod.addCSourceFiles(.{
        .root = b.path("src"),
        .files = &.{
            "main.c",
            "lua_env.c",
            "mod_db.c",
            "mod_json.c",
            "mod_sandbox.c",
        },
        .flags = c_flags,
    });

    if (os_tag == .linux) {
        mod.addCSourceFiles(.{
            .root = b.path("src/sandbox"),
            .files = &.{
                "posix.c",
                "linux.c",
            },
            .flags = c_flags,
        });
    } else if (os_tag == .macos) {
        mod.addCSourceFiles(.{
            .root = b.path("src/sandbox"),
            .files = &.{
                "posix.c",
                "darwin.c",
            },
            .flags = c_flags,
        });
    } else if (os_tag == .windows) {
        mod.addCSourceFiles(.{
            .root = b.path("src/sandbox"),
            .files = &.{
                "windows.c",
            },
            .flags = c_flags,
        });
    }

    b.installArtifact(exe);

    const run_cmd = b.addRunArtifact(exe);
    run_cmd.step.dependOn(b.getInstallStep());
    run_cmd.addPassthruArgs();
    const run_step = b.step("run", "Run yanogawa");
    run_step.dependOn(&run_cmd.step);
}
