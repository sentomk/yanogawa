#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"

CHECK=0
STRICT=0
for arg in "$@"; do
  case "${arg}" in
    --check) CHECK=1 ;;
    --strict) STRICT=1 ;;
    -h|--help)
      echo "Usage: scripts/fmt.sh [--check] [--strict]"
      echo "  --check   Verify formatting without modifying files (exit non-zero on diff)"
      echo "  --strict  Fail if any formatter tool (clang-format, zig, stylua, biome) is missing"
      exit 0
      ;;
    *)
      echo "Unknown option: ${arg}" >&2
      exit 2
      ;;
  esac
done

missing=()
failed=0

have() {
  command -v "$1" >/dev/null 2>&1
}

# 1. C sources and headers (first-party src/ only; never touch third_party/)
if have clang-format; then
  c_files=()
  while IFS= read -r f; do
    c_files+=("$f")
  done < <(find src -type f \( -name '*.c' -o -name '*.h' \) | sort)
  if [ "${#c_files[@]}" -gt 0 ]; then
    if [ "${CHECK}" -eq 1 ]; then
      if ! clang-format --style=file --dry-run --Werror "${c_files[@]}"; then
        failed=1
      fi
    else
      clang-format --style=file -i "${c_files[@]}"
    fi
  fi
else
  missing+=("clang-format")
fi

# 2. Zig build script
if have zig; then
  if [ "${CHECK}" -eq 1 ]; then
    if ! zig fmt --check build.zig; then
      failed=1
    fi
  else
    zig fmt build.zig
  fi
else
  missing+=("zig")
fi

# 3. Lua sources
if have stylua; then
  if [ "${CHECK}" -eq 1 ]; then
    if ! stylua --check lua; then
      failed=1
    fi
  else
    stylua lua
  fi
else
  missing+=("stylua")
fi

# 4. Web assets and tracked JSON configs
json_web_files=(web/app.js web/style.css yanogawa.example.json biome.json)
if have biome; then
  if [ "${CHECK}" -eq 1 ]; then
    if ! biome format "${json_web_files[@]}"; then
      failed=1
    fi
  else
    biome format --write "${json_web_files[@]}"
  fi
else
  missing+=("biome")
fi

# 5. Shell syntax verification
if ! bash -n deploy/cutover.sh scripts/fmt.sh; then
  failed=1
fi

if [ "${#missing[@]}" -gt 0 ]; then
  echo "Missing formatter(s): ${missing[*]}" >&2
  if [ "${STRICT}" -eq 1 ]; then
    exit 1
  fi
fi

if [ "${failed}" -ne 0 ]; then
  echo "Formatting check failed. Run: ./scripts/fmt.sh" >&2
  exit 1
fi

if [ "${CHECK}" -eq 1 ]; then
  echo "Formatting check passed."
else
  echo "Formatting complete."
fi
