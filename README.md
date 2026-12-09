# Yanogawa

Self-hosted GitHub PR reviewer, cross-repo engineering memory agent, and lightweight web console.

Built as a thin C11 runtime with embedded Lua 5.5, SQLite WAL, Mongoose + Mbed TLS, and an OS-native read-only sandbox. Compiles to a single static binary with Zig (`x86_64-linux-musl`, macOS arm64, Windows GNU) and idles at ~2 MB RSS without Docker or Python.

## Architecture

- **C11 runtime (`src/`)**: embedded Lua 5.5 (safe subset without `io`/`os`/`debug`), `yyjson` JSON bridge, SQLite 3 WAL storage, Mongoose + Mbed TLS HTTPS client and webhook/console HTTP server, HMAC-SHA256 and RS256 JWT crypto, git subprocess helpers, and OS sandbox (`unshare` + `pivot_root` on Linux, Seatbelt on macOS).
- **Lua business logic (`lua/`)**: zero-restart hot-reloaded per worker thread. Covers config loading, GitHub App REST/GraphQL client, OpenRouter tool-use client, unified diff line validator, self-contained checkout manager, agentic `/review`, Haiku `/ci_feedback`, owner-only cross-repo memory distiller, CI/approval/base-branch merge gates, and console API.
- **Web console (`web/`)**: standalone monochrome UI (Runs, Memories, Review dry-run, Chat) backed by `HttpOnly` HMAC cookie auth.

## Building

Requires Zig 0.17+:

```bash
# Native debug build
zig build

# Static Linux production binary
zig build -Dtarget=x86_64-linux-musl -Doptimize=ReleaseSafe
```

## Configuration

Copy `yanogawa.example.json` to `yanogawa.json` (`chmod 600`) and fill in your GitHub App credentials, OpenRouter API key, and UI token:

```bash
cp yanogawa.example.json yanogawa.json
chmod 600 yanogawa.json
```

Configuration precedence is CLI flags > environment variables > `yanogawa.json` > built-in defaults.

## Usage

```bash
# Run webhook + console daemon
./zig-out/bin/yanogawa serve --config ./yanogawa.json

# Dry-run an agentic review against a live PR
./zig-out/bin/yanogawa review --pr owner/repo#123 --dry-run

# Inspect or disable stored cross-repo memories
./zig-out/bin/yanogawa memory list
./zig-out/bin/yanogawa memory disable <id>
```

## Deployment

Production assets for `systemd --user` and Nginx live in `deploy/`:

- `deploy/yanogawa.service`
- `deploy/yanogawa.sentomk.me.nginx.conf`
- `deploy/cutover.sh`
