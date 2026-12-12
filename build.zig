const std = @import("std");
const embed = @import("build/embed.zig");
const format = @import("build/format.zig");
const tests = @import("build/test.zig");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const sanitize = b.option(bool, "sanitize", "Enable UBSan for C/C++ builds") orelse false;
    const strip = b.option(bool, "strip", "Strip debug symbols from the built binary") orelse false;

    const os_tag = target.result.os.tag;
    const harden_linux = os_tag == .linux and optimize != .debug;

    const mod = b.createModule(.{
        .root_source_file = null,
        .target = target,
        .optimize = optimize,
        .link_libc = true,
        .link_libcpp = true,
        .strip = strip,
        .stack_protector = if (harden_linux) true else null,
        .sanitize_c = if (sanitize) .full else null,
    });

    const exe = b.addExecutable(.{
        .name = "yanogawa",
        .root_module = mod,
    });
    if (harden_linux) {
        exe.link_z_relro = true;
        exe.link_z_lazy = false;
        exe.pie = true;
    }

    mod.addIncludePath(b.path("src"));
    mod.addIncludePath(b.path("third_party/lua"));
    mod.addIncludePath(b.path("third_party/yyjson"));
    mod.addIncludePath(b.path("third_party/sqlite"));
    mod.addIncludePath(b.path("third_party/mongoose"));
    mod.addIncludePath(b.path("third_party/mbedtls/include"));
    mod.addIncludePath(b.path("third_party/mbedtls/library"));

    embed.register(b, mod);

    mod.addCMacro("MG_TLS", "MG_TLS_MBED");
    if (os_tag != .windows) {
        mod.addCMacro("MBEDTLS_THREADING_C", "1");
        mod.addCMacro("MBEDTLS_THREADING_PTHREAD", "1");
    }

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

    const mbedtls_flags: []const []const u8 = &.{
        "-std=c99",
        "-Wno-deprecated-declarations",
    };
    mod.addCSourceFiles(.{
        .root = b.path("third_party/mbedtls/library"),
        .files = &.{
            "aes.c",
            "aesce.c",
            "aesni.c",
            "aria.c",
            "asn1parse.c",
            "asn1write.c",
            "base64.c",
            "bignum.c",
            "bignum_core.c",
            "bignum_mod.c",
            "bignum_mod_raw.c",
            "block_cipher.c",
            "camellia.c",
            "ccm.c",
            "chacha20.c",
            "chachapoly.c",
            "cipher.c",
            "cipher_wrap.c",
            "cmac.c",
            "constant_time.c",
            "ctr_drbg.c",
            "debug.c",
            "des.c",
            "dhm.c",
            "ecdh.c",
            "ecdsa.c",
            "ecjpake.c",
            "ecp.c",
            "ecp_curves.c",
            "ecp_curves_new.c",
            "entropy.c",
            "entropy_poll.c",
            "error.c",
            "gcm.c",
            "hkdf.c",
            "hmac_drbg.c",
            "lmots.c",
            "lms.c",
            "md.c",
            "md5.c",
            "memory_buffer_alloc.c",
            "mps_reader.c",
            "mps_trace.c",
            "net_sockets.c",
            "nist_kw.c",
            "oid.c",
            "padlock.c",
            "pem.c",
            "pk.c",
            "pk_ecc.c",
            "pk_wrap.c",
            "pkcs12.c",
            "pkcs5.c",
            "pkcs7.c",
            "pkparse.c",
            "pkwrite.c",
            "platform.c",
            "platform_util.c",
            "poly1305.c",
            "psa_crypto.c",
            "psa_crypto_aead.c",
            "psa_crypto_cipher.c",
            "psa_crypto_client.c",
            "psa_crypto_driver_wrappers_no_static.c",
            "psa_crypto_ecp.c",
            "psa_crypto_ffdh.c",
            "psa_crypto_hash.c",
            "psa_crypto_mac.c",
            "psa_crypto_pake.c",
            "psa_crypto_random.c",
            "psa_crypto_rsa.c",
            "psa_crypto_se.c",
            "psa_crypto_slot_management.c",
            "psa_crypto_storage.c",
            "psa_its_file.c",
            "psa_util.c",
            "ripemd160.c",
            "rsa.c",
            "rsa_alt_helpers.c",
            "sha1.c",
            "sha256.c",
            "sha3.c",
            "sha512.c",
            "ssl_cache.c",
            "ssl_ciphersuites.c",
            "ssl_client.c",
            "ssl_cookie.c",
            "ssl_debug_helpers_generated.c",
            "ssl_msg.c",
            "ssl_ticket.c",
            "ssl_tls.c",
            "ssl_tls12_client.c",
            "ssl_tls12_server.c",
            "ssl_tls13_client.c",
            "ssl_tls13_generic.c",
            "ssl_tls13_keys.c",
            "ssl_tls13_server.c",
            "threading.c",
            "timing.c",
            "version.c",
            "version_features.c",
            "x509.c",
            "x509_create.c",
            "x509_crl.c",
            "x509_crt.c",
            "x509_csr.c",
            "x509write.c",
            "x509write_crt.c",
            "x509write_csr.c",
        },
        .flags = mbedtls_flags,
    });

    const mongoose_flags: []const []const u8 = if (os_tag == .linux) &.{
        "-std=gnu99",
        "-D_GNU_SOURCE",
        "-Wno-deprecated-declarations",
    } else &.{
        "-std=c99",
        "-Wno-deprecated-declarations",
    };
    mod.addCSourceFiles(.{
        .root = b.path("third_party/mongoose"),
        .files = &.{
            "mongoose.c",
        },
        .flags = mongoose_flags,
    });

    const c_flags: []const []const u8 = if (harden_linux) &.{
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        "-fstack-protector-strong",
    } else &.{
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
            "mod_crypto.c",
            "mod_db.c",
            "mod_git.c",
            "mod_json.c",
            "mod_sandbox.c",
            "mod_sys.c",
        },
        .flags = c_flags,
    });

    const cpp_flags: []const []const u8 = if (harden_linux) &.{
        "-std=c++23",
        "-fno-exceptions",
        "-fno-rtti",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        "-fstack-protector-strong",
    } else &.{
        "-std=c++23",
        "-fno-exceptions",
        "-fno-rtti",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
    };
    const cpp_files: []const []const u8 = &.{
        "mod_diff.cc",
        "mod_http.cc",
        "server.cc",
    };
    if (cpp_files.len > 0) {
        mod.addCSourceFiles(.{
            .root = b.path("src"),
            .files = cpp_files,
            .flags = cpp_flags,
        });
    }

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
        mod.linkSystemLibrary("ws2_32", .{});
        mod.linkSystemLibrary("bcrypt", .{});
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

    format.register(b);
    tests.register(b, .{
        .exe = exe,
        .target = target,
        .optimize = optimize,
        .cpp_flags = cpp_flags,
        .sanitize = sanitize,
        .stack_protector = harden_linux,
    });
}
