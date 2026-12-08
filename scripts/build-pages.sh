#!/usr/bin/env sh
# Sync shared visual assets into docs/ for both GitHub Pages and Cloudflare Pages builds.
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

echo "Pages assets synced into docs/."
