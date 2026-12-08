#!/usr/bin/env sh
# Sync shared visual assets and build-time version metadata into docs/
# for both GitHub Pages and Cloudflare Pages builds.
set -eu

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
DOCS_ASSETS_DIR="${ROOT_DIR}/docs/assets"

mkdir -p "${DOCS_ASSETS_DIR}"

for img in screenshot-light.png screenshot-dark.png merged-cells-demo.png; do
  if [ -f "${ROOT_DIR}/assets/${img}" ]; then
    cp "${ROOT_DIR}/assets/${img}" "${DOCS_ASSETS_DIR}/${img}"
  fi
done

if [ -f "${ROOT_DIR}/resources/app.ico" ]; then
  cp "${ROOT_DIR}/resources/app.ico" "${ROOT_DIR}/docs/favicon.ico"
fi

# Generate build-time version metadata from resources/app_version.h so static
# hosting never needs to call the GitHub REST API.
APP_VER=""
if [ -f "${ROOT_DIR}/resources/app_version.h" ]; then
  APP_VER="$(sed -n 's/^#define[[:space:]]\{1,\}APP_VERSION_STRING[[:space:]]\{1,\}"\([^"]*\)".*/\1/p' "${ROOT_DIR}/resources/app_version.h" | head -n 1)"
fi
if [ -n "${APP_VER}" ]; then
  printf '{\n  "version": "%s"\n}\n' "${APP_VER}" > "${ROOT_DIR}/docs/release-meta.json"
fi

echo "Pages assets synced into docs/."
