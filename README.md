<p align="center">
  <img src="assets/logo.png" alt="Yanogawa" width="128" />
</p>

<h1 align="center">Yanogawa</h1>

<p align="center">Bye by Yanogawa.</p>

## Build

Requires Zig (`0.17+`). All C dependencies (Lua 5.5, SQLite, yyjson, Mongoose, Mbed TLS) are vendored in `third_party/`.

```sh
# Local build
zig build

# Release build
zig build -Doptimize=ReleaseSafe

# Cross-compile stripped static Linux binary (single-file deployment)
zig build -Dtarget=x86_64-linux-musl -Doptimize=ReleaseSafe -Dstrip=true
```

Format & test:

```sh
zig build fmt-check
zig build test
zig build test -Dsanitize=true
```

## Deploy

1. Prepare configuration from `yanogawa.example.json`:

```sh
install -m 600 yanogawa.example.json yanogawa.json
```

Fill in `github` (`app_id`, `webhook_secret`, `private_key`, `default_installation_id`), `openrouter.api_key`, and `ui_token`. Set `github.private_key` to the full GitHub App PEM, including its original header and footer. Encode each line break as `\n` in the JSON string. To use a separate PEM file, omit `github.private_key` and set `github.private_key_path` to its path.

2. Upload `zig-out/bin/yanogawa` and `yanogawa.json` to the target directory (e.g. `~/yanogawa`). Set the deployed config's permissions to `0600` for the service user. All production Lua scripts are embedded in the binary; placing a `lua/` directory on disk overrides them with live hot reload. Optional static console assets are served directly by Nginx from `/var/www/yanogawa`.

3. Run directly or install the systemd user unit and Nginx reverse proxy from `deploy/`:

```sh
# Direct run
./yanogawa serve --config ./yanogawa.json

# systemd user service
mkdir -p ~/.config/systemd/user
cp deploy/yanogawa.service ~/.config/systemd/user/
loginctl enable-linger "$USER"
systemctl --user daemon-reload
systemctl --user enable --now yanogawa
```

Point Nginx to `127.0.0.1:3000` using `deploy/yanogawa.sentomk.me.nginx.conf` as a template, and configure the GitHub App webhook URL to `/api/v1/github_webhooks`.
