#!/usr/bin/env bash
set -euo pipefail

if [ "$(id -u)" -eq 0 ]; then
  echo "Run as sentomk without sudo: ~/yanogawa/cutover.sh" >&2
  exit 1
fi

CFG="/home/sentomk/yanogawa/yanogawa.json"
NGINX_SRC="/home/sentomk/yanogawa/yanogawa.sentomk.me.nginx.conf"
NGINX_DST="/etc/nginx/sites-available/yanogawa.sentomk.me"
NGINX_BAK="${NGINX_DST}.pre-v2.bak"

# 1. Pre-flight check and sudo auth upfront
test -x /home/sentomk/yanogawa/yanogawa
test -f "${CFG}"
test -f "${NGINX_SRC}"
sudo -v

# 2. Enable systemd user lingering so yanogawa stays alive across SSH logouts/reboots
sudo loginctl enable-linger sentomk

# 3. Stop legacy Docker PR-Agent container first to release 127.0.0.1:3000
# Original compose project name was "yanogawa" before the directory moved to yanogawa.bak.
if [ -d /home/sentomk/yanogawa.bak ]; then
  (cd /home/sentomk/yanogawa.bak && sudo docker compose -p yanogawa down) || true
fi
if sudo docker ps -a --format '{{.Names}}' | grep -qx 'yanogawa'; then
  sudo docker rm -f yanogawa
fi

# 4. Point yanogawa.json to 127.0.0.1:3000 (preserving 0600) and restart service
python3 - "${CFG}" <<'PY'
import json, os, sys
path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    cfg = json.load(f)
cfg["listen_addr"] = "http://127.0.0.1:3000"
tmp = path + ".tmp"
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as f:
    json.dump(cfg, f, indent=2)
    f.write("\n")
os.replace(tmp, path)
PY

systemctl --user daemon-reload
systemctl --user enable yanogawa.service
systemctl --user restart yanogawa.service

# 5. Wait for new Yanogawa service to respond on 127.0.0.1:3000
ready=0
for _ in $(seq 1 20); do
  if curl -fsS http://127.0.0.1:3000/healthz >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 0.5
done
if [ "${ready}" -ne 1 ]; then
  echo "Yanogawa failed to start on 127.0.0.1:3000. Check: journalctl --user -u yanogawa -n 50" >&2
  exit 1
fi
curl -fsS http://127.0.0.1:3000/healthz
echo ""

# 6. Switch Nginx for yanogawa.sentomk.me (both webhook and console) to 127.0.0.1:3000
if [ ! -f "${NGINX_BAK}" ]; then
  sudo cp "${NGINX_DST}" "${NGINX_BAK}"
fi
sudo cp "${NGINX_SRC}" "${NGINX_DST}"
sudo nginx -t
sudo systemctl reload nginx

echo "Cutover complete on 127.0.0.1:3000."
# Allow Nginx worker reload to finish before checking external HTTPS healthz.
ext_ready=0
for _ in $(seq 1 20); do
  if curl -fsS --connect-timeout 3 --max-time 5 https://yanogawa.sentomk.me/healthz; then
    echo ""
    ext_ready=1
    break
  fi
  sleep 0.5
done
if [ "${ext_ready}" -ne 1 ]; then
  echo "External healthz check failed after Nginx reload." >&2
  exit 1
fi
