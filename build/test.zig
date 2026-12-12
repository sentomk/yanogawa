const std = @import("std");

pub const Options = struct {
    exe: *std.Build.Step.Compile,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    cpp_flags: []const []const u8,
    sanitize: bool,
    stack_protector: bool,
};

const offline_lua_tests: []const []const u8 = &.{
    "tests/lua/smoke.lua",
    "tests/lua/test_json.lua",
    "tests/lua/test_db.lua",
    "tests/lua/test_crypto.lua",
    "tests/lua/test_sandbox.lua",
    "tests/lua/test_http_security.lua",
    "tests/lua/test_clients.lua",
    "tests/lua/test_gates.lua",
    "tests/lua/test_webhook.lua",
    "tests/lua/test_agent_review.lua",
    "tests/lua/test_review_infra.lua",
};

const live_lua_tests: []const []const u8 = &.{
    "tests/lua/test_http.lua",
};

pub fn register(b: *std.Build, opts: Options) void {
    const test_step = b.step("test", "Run C++ unit tests and all offline Lua test suites");

    const raii_mod = b.createModule(.{
        .root_source_file = null,
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
        .link_libcpp = true,
        .stack_protector = opts.stack_protector,
        .sanitize_c = if (opts.sanitize) .full else null,
    });
    raii_mod.addIncludePath(b.path("src"));
    raii_mod.addIncludePath(b.path("third_party/mbedtls/include"));
    raii_mod.addCSourceFiles(.{
        .root = b.path("third_party/mbedtls/library"),
        .files = &.{"platform_util.c"},
        .flags = &.{ "-std=c99", "-Wno-deprecated-declarations" },
    });
    raii_mod.addCSourceFiles(.{
        .root = b.path("tests"),
        .files = &.{"raii_test.cpp"},
        .flags = opts.cpp_flags,
    });

    const raii_exe = b.addExecutable(.{
        .name = "raii_test",
        .root_module = raii_mod,
    });
    const run_raii = b.addRunArtifact(raii_exe);
    test_step.dependOn(&run_raii.step);

    const http_policy_mod = b.createModule(.{
        .root_source_file = null,
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
        .link_libcpp = true,
        .stack_protector = opts.stack_protector,
        .sanitize_c = if (opts.sanitize) .full else null,
    });
    http_policy_mod.addIncludePath(b.path("src"));
    http_policy_mod.addCSourceFiles(.{
        .root = b.path("tests"),
        .files = &.{"http_policy_test.cpp"},
        .flags = opts.cpp_flags,
    });
    const http_policy_exe = b.addExecutable(.{
        .name = "http_policy_test",
        .root_module = http_policy_mod,
    });
    const run_http_policy = b.addRunArtifact(http_policy_exe);
    test_step.dependOn(&run_http_policy.step);

    const server_auth_mod = b.createModule(.{
        .root_source_file = null,
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
        .link_libcpp = true,
        .stack_protector = opts.stack_protector,
        .sanitize_c = if (opts.sanitize) .full else null,
    });
    server_auth_mod.addIncludePath(b.path("src"));
    server_auth_mod.addIncludePath(b.path("third_party/mbedtls/include"));
    server_auth_mod.addIncludePath(b.path("third_party/mbedtls/library"));
    server_auth_mod.addCSourceFiles(.{
        .root = b.path("third_party/mbedtls/library"),
        .files = &.{
            "platform_util.c",
            "sha256.c",
        },
        .flags = &.{ "-std=c99", "-Wno-deprecated-declarations" },
    });
    server_auth_mod.addCSourceFiles(.{
        .root = b.path("tests"),
        .files = &.{"server_auth_test.cpp"},
        .flags = opts.cpp_flags,
    });
    const server_auth_exe = b.addExecutable(.{
        .name = "server_auth_test",
        .root_module = server_auth_mod,
    });
    const run_server_auth = b.addRunArtifact(server_auth_exe);
    test_step.dependOn(&run_server_auth.step);

    const server_config_mod = b.createModule(.{
        .root_source_file = null,
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
        .link_libcpp = true,
        .stack_protector = opts.stack_protector,
        .sanitize_c = if (opts.sanitize) .full else null,
    });
    server_config_mod.addIncludePath(b.path("src"));
    server_config_mod.addIncludePath(b.path("third_party/yyjson"));
    server_config_mod.addIncludePath(b.path("third_party/mbedtls/include"));
    server_config_mod.addCSourceFiles(.{
        .root = b.path("third_party/mbedtls/library"),
        .files = &.{"platform_util.c"},
        .flags = &.{ "-std=c99", "-Wno-deprecated-declarations" },
    });
    server_config_mod.addCSourceFiles(.{
        .root = b.path("third_party/yyjson"),
        .files = &.{"yyjson.c"},
        .flags = &.{"-std=c99"},
    });
    server_config_mod.addCSourceFiles(.{
        .root = b.path("tests"),
        .files = &.{"server_config_test.cpp"},
        .flags = opts.cpp_flags,
    });
    const server_config_exe = b.addExecutable(.{
        .name = "server_config_test",
        .root_module = server_config_mod,
    });
    const run_server_config = b.addRunArtifact(server_config_exe);
    test_step.dependOn(&run_server_config.step);

    for (offline_lua_tests) |script| {
        const run_lua = b.addRunArtifact(opts.exe);
        run_lua.addArgs(&.{ "--file", script });
        test_step.dependOn(&run_lua.step);
    }

    const run_mem_limit = b.addRunArtifact(opts.exe);
    run_mem_limit.addArgs(&.{ "--file", "tests/lua/test_mem_limit.lua" });
    run_mem_limit.setEnvironmentVariable("YANOGAWA_LUA_MEM_LIMIT_BYTES", "2097152");
    test_step.dependOn(&run_mem_limit.step);

    // Verify single-binary embedded Lua fallback works with no lua/ dir on disk.
    const run_embedded = b.addRunArtifact(opts.exe);
    run_embedded.addArgs(&.{
        "--eval",
        "for _, m in ipairs({'config','db.schema','diff','gates','github','llm','prompts.yanogawa','ui_api','webhook','worktree','agent.review','agent.memory','agent.ci_feedback'}) do assert(type(require(m)) == 'table', m) end print('embedded lua modules ok')",
    });
    run_embedded.setEnvironmentVariable("YANOGAWA_LUA_DIR", "/nonexistent-yanogawa-lua-dir");
    test_step.dependOn(&run_embedded.step);

    const live_step = b.step("test-live", "Run live-network Lua tests (requires internet access)");
    for (live_lua_tests) |script| {
        const run_lua = b.addRunArtifact(opts.exe);
        run_lua.addArgs(&.{ "--file", script });
        live_step.dependOn(&run_lua.step);
    }
}
