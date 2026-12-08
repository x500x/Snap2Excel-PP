/**
 * Cloudflare Pages Function — Strictly scoped GitHub Releases download relay
 *
 * Only proxies release assets belonging to:
 *   https://github.com/x500x/Snap2Excel-PP/releases/...
 *
 * Supported routes:
 *   GET|HEAD /releases/latest/download/<asset>
 *   GET|HEAD /releases/download/<tag>/<asset>
 *
 * All other paths, repositories, HTTP methods, and non-GitHub redirect targets
 * are rejected. Supports HTTP Range requests for resumable / segmented downloads.
 */

const REPO_OWNER = "x500x";
const REPO_NAME = "Snap2Excel-PP";
const REPO_RELEASES_PREFIX = `/${REPO_OWNER}/${REPO_NAME}/releases/`;

const TAG_RE = /^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/;
const ASSET_RE = /^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$/;

const ALLOWED_ASSET_HOSTS = new Set([
  "objects.githubusercontent.com",
  "release-assets.githubusercontent.com",
  "github-releases.githubusercontent.com",
]);

const MAX_REDIRECTS = 5;
const USER_AGENT = "Snap2Excel-PP-CF-Pages-Relay/1.0";

function jsonError(status, message) {
  return new Response(
    JSON.stringify({
      error: message,
      repository: `${REPO_OWNER}/${REPO_NAME}`,
    }),
    {
      status,
      headers: {
        "Content-Type": "application/json; charset=utf-8",
        "Cache-Control": "no-store",
        "X-Content-Type-Options": "nosniff",
        "X-Proxy-Repo": `${REPO_OWNER}/${REPO_NAME}`,
      },
    }
  );
}

function isAllowedRedirectTarget(targetUrl) {
  if (targetUrl.protocol !== "https:") {
    return false;
  }
  const host = targetUrl.hostname.toLowerCase();
  if (host === "github.com") {
    // Only allow redirects staying inside this repository's releases namespace.
    return targetUrl.pathname.startsWith(REPO_RELEASES_PREFIX);
  }
  return ALLOWED_ASSET_HOSTS.has(host);
}

function parseReleasePath(segments) {
  if (!Array.isArray(segments) || segments.length === 0) {
    return null;
  }

  // Reject any encoded traversal or empty segments
  for (const raw of segments) {
    if (!raw || raw === "." || raw === "..") {
      return null;
    }
    let decoded;
    try {
      decoded = decodeURIComponent(raw);
    } catch {
      return null;
    }
    if (
      decoded !== raw ||
      decoded.includes("/") ||
      decoded.includes("\\") ||
      decoded.includes("..")
    ) {
      return null;
    }
  }

  // Pattern 1: /releases/latest/download/<asset>
  if (segments.length === 3 && segments[0] === "latest" && segments[1] === "download") {
    const asset = segments[2];
    if (!ASSET_RE.test(asset)) {
      return null;
    }
    return {
      asset,
      tag: "latest",
      upstreamUrl: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/latest/download/${encodeURIComponent(asset)}`,
    };
  }

  // Pattern 2: /releases/download/<tag>/<asset>
  if (segments.length === 3 && segments[0] === "download") {
    const tag = segments[1];
    const asset = segments[2];
    if (!TAG_RE.test(tag) || !ASSET_RE.test(asset)) {
      return null;
    }
    return {
      asset,
      tag,
      upstreamUrl: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/${encodeURIComponent(tag)}/${encodeURIComponent(asset)}`,
    };
  }

  return null;
}

async function fetchWithValidatedRedirects(initialUrl, method, forwardHeaders) {
  let currentUrl = new URL(initialUrl);

  for (let hop = 0; hop <= MAX_REDIRECTS; hop++) {
    if (!isAllowedRedirectTarget(currentUrl)) {
      return { error: jsonError(403, "Blocked redirect to unauthorized host or repository.") };
    }

    const reqHeaders = new Headers();
    reqHeaders.set("User-Agent", USER_AGENT);
    reqHeaders.set("Accept", "*/*");

    // Forward conditional and range headers for resumable / segmented downloads
    for (const name of ["range", "if-range", "if-none-match", "if-modified-since"]) {
      const value = forwardHeaders.get(name);
      if (value) {
        reqHeaders.set(name, value);
      }
    }

    const upstreamResp = await fetch(currentUrl.toString(), {
      method,
      headers: reqHeaders,
      redirect: "manual",
    });

    if (
      upstreamResp.status === 301 ||
      upstreamResp.status === 302 ||
      upstreamResp.status === 303 ||
      upstreamResp.status === 307 ||
      upstreamResp.status === 308
    ) {
      const location = upstreamResp.headers.get("Location");
      if (!location) {
        return { error: jsonError(502, "Upstream redirect missing Location header.") };
      }
      currentUrl = new URL(location, currentUrl);
      continue;
    }

    return { response: upstreamResp };
  }

  return { error: jsonError(502, "Too many upstream redirects.") };
}

export async function onRequest(context) {
  const { request, params } = context;
  const method = request.method.toUpperCase();

  if (method === "OPTIONS") {
    return new Response(null, {
      status: 204,
      headers: {
        "Access-Control-Allow-Origin": "*",
        "Access-Control-Allow-Methods": "GET, HEAD, OPTIONS",
        "Access-Control-Allow-Headers": "Range, If-Range, If-None-Match, If-Modified-Since",
        "Access-Control-Max-Age": "86400",
      },
    });
  }

  if (method !== "GET" && method !== "HEAD") {
    return jsonError(405, "Method not allowed. Only GET and HEAD are supported.");
  }

  const rawPath = params.path;
  const segments = Array.isArray(rawPath)
    ? rawPath
    : typeof rawPath === "string" && rawPath.length > 0
      ? rawPath.split("/")
      : [];

  const parsed = parseReleasePath(segments);
  if (!parsed) {
    return jsonError(
      403,
      "Forbidden path. Only Snap2Excel-PP release assets (/releases/latest/download/<asset> or /releases/download/<tag>/<asset>) are allowed."
    );
  }

  let result;
  try {
    result = await fetchWithValidatedRedirects(parsed.upstreamUrl, method, request.headers);
  } catch (err) {
    return jsonError(502, `Failed to reach GitHub Releases: ${err?.message || "network error"}`);
  }

  if (result.error) {
    return result.error;
  }

  const upstream = result.response;
  if (upstream.status === 404) {
    return jsonError(404, `Release asset not found in ${REPO_OWNER}/${REPO_NAME}.`);
  }

  const outHeaders = new Headers();
  const passthroughHeaders = [
    "content-type",
    "content-length",
    "content-range",
    "accept-ranges",
    "etag",
    "last-modified",
  ];
  for (const h of passthroughHeaders) {
    const val = upstream.headers.get(h);
    if (val) {
      outHeaders.set(h, val);
    }
  }

  const isJson = parsed.asset.toLowerCase().endsWith(".json");
  if (isJson) {
    outHeaders.set("Content-Type", "application/json; charset=utf-8");
    outHeaders.set("Cache-Control", parsed.tag === "latest" ? "public, max-age=120" : "public, max-age=3600");
  } else {
    if (!outHeaders.has("Content-Type")) {
      outHeaders.set("Content-Type", "application/octet-stream");
    }
    outHeaders.set("Content-Disposition", `attachment; filename="${parsed.asset}"`);
    outHeaders.set(
      "Cache-Control",
      parsed.tag === "latest" ? "public, max-age=300" : "public, max-age=86400, immutable"
    );
  }

  outHeaders.set("Access-Control-Allow-Origin", "*");
  outHeaders.set("Access-Control-Expose-Headers", "Content-Length, Content-Range, Accept-Ranges, ETag, Last-Modified, X-CF-Pages-Proxy");
  outHeaders.set("X-Content-Type-Options", "nosniff");
  outHeaders.set("X-Proxy-Repo", `${REPO_OWNER}/${REPO_NAME}`);
  outHeaders.set("X-CF-Pages-Proxy", "1");

  return new Response(method === "HEAD" ? null : upstream.body, {
    status: upstream.status,
    statusText: upstream.statusText,
    headers: outHeaders,
  });
}
