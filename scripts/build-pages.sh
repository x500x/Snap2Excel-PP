#!/usr/bin/env sh
# Sync shared visual assets and build-time release metadata into docs/
# for both GitHub Pages and Cloudflare Pages builds.
#
# Release metadata is resolved here, at build time, straight from GitHub
# (never through the Pages Function relay), so visiting the site costs zero
# Workers requests. Only an actual asset download touches /releases/*.
set -eu

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
DOCS_ASSETS_DIR="${ROOT_DIR}/docs/assets"
REPO="x500x/Snap2Excel-PP"
RELEASE_BASE="https://github.com/${REPO}/releases/latest/download"

mkdir -p "${DOCS_ASSETS_DIR}"

for img in screenshot-light.png screenshot-dark.png merged-cells-demo.png; do
  if [ -f "${ROOT_DIR}/assets/${img}" ]; then
    cp "${ROOT_DIR}/assets/${img}" "${DOCS_ASSETS_DIR}/${img}"
  fi
done

if [ -f "${ROOT_DIR}/resources/app.ico" ]; then
  cp "${ROOT_DIR}/resources/app.ico" "${ROOT_DIR}/docs/favicon.ico"
fi

# Version fallback from resources/app_version.h (used when GitHub is unreachable).
APP_VER=""
if [ -f "${ROOT_DIR}/resources/app_version.h" ]; then
  APP_VER="$(sed -n 's/^#define[[:space:]]\{1,\}APP_VERSION_STRING[[:space:]]\{1,\}"\([^"]*\)".*/\1/p' "${ROOT_DIR}/resources/app_version.h" | head -n 1)"
fi

# Cloudflare Pages builds pass CF_PROXY=1 so the page knows the /releases/*
# relay exists without probing it (a probe would burn a Workers request).
PROXY_FLAG="false"
if [ "${CF_PROXY:-}" = "1" ]; then
  PROXY_FLAG="true"
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

json_str() {
  sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p" "$2" | head -n 1
}

asset_size() {
  curl -sIL --max-time 30 "${RELEASE_BASE}/$1" 2>/dev/null \
    | tr -d '\r' \
    | awk 'tolower($1) ~ /^http\// { n = "" } tolower($1) == "content-length:" { n = $2 } END { print n }'
}

VERSION="${APP_VER}"
ZIP_NAME="Snap2Excel-PP-win64.zip"
SHA256=""
PUBLISHED_AT=""
FETCHED="false"

if curl -fsSL --max-time 30 -D "${TMP_DIR}/headers" -o "${TMP_DIR}/update.json" \
  "${RELEASE_BASE}/update.json" 2>/dev/null; then
  FETCHED="true"
  v="$(json_str version "${TMP_DIR}/update.json")"
  z="$(json_str zip "${TMP_DIR}/update.json")"
  s="$(json_str sha256 "${TMP_DIR}/update.json")"
  [ -n "${v}" ] && VERSION="${v}"
  [ -n "${z}" ] && ZIP_NAME="${z}"
  [ -n "${s}" ] && SHA256="${s}"
  PUBLISHED_AT="$(tr -d '\r' < "${TMP_DIR}/headers" \
    | awk 'tolower($1) == "last-modified:" { sub(/^[^:]*:[[:space:]]*/, ""); v = $0 } END { print v }')"
fi

ASSETS_JSON=""
if [ "${FETCHED}" = "true" ]; then
  for name in "${ZIP_NAME}" update.json config.json models.json \
      Snap2Excel-PP-cuda-vlm.zip Snap2Excel-PP-cuda-ocr.zip \
      Snap2Excel-PP-win64-cuda-full.zip Snap2Excel-PP-win64-cuda-full.7z; do
    size="$(asset_size "${name}")"
    # HEAD on a missing asset can return a tiny error-page Content-Length (e.g. 9);
    # skip those so a stale .zip name cannot shadow the real .7z asset.
    if [ -z "${size}" ] || [ "${size}" = "0" ]; then continue; fi
    if [ "${size}" -lt 1024 ] && [ "${name}" != "update.json" ]; then continue; fi
    [ -n "${ASSETS_JSON}" ] && ASSETS_JSON="${ASSETS_JSON},"
    ASSETS_JSON="${ASSETS_JSON}
    { \"name\": \"${name}\", \"size\": ${size} }"
  done
fi

{
  printf '{\n'
  printf '  "version": "%s",\n' "${VERSION}"
  printf '  "zip": "%s",\n' "${ZIP_NAME}"
  printf '  "sha256": "%s",\n' "${SHA256}"
  printf '  "published_at": "%s",\n' "${PUBLISHED_AT}"
  printf '  "proxy": %s,\n' "${PROXY_FLAG}"
  if [ -n "${ASSETS_JSON}" ]; then
    printf '  "assets": [%s\n  ]\n' "${ASSETS_JSON}"
  else
    printf '  "assets": []\n'
  fi
  printf '}\n'
} > "${ROOT_DIR}/docs/release-meta.json"

echo "Pages assets synced into docs/."
