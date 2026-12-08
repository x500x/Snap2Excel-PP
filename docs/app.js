(() => {
  "use strict";

  const REPO_OWNER = "x500x";
  const REPO_NAME = "Snap2Excel-PP";
  const GITHUB_RELEASES_API = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/releases?per_page=8`;
  const GITHUB_DIRECT_LATEST = `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/latest/download/`;
  const CF_PROXY_LATEST = "/releases/latest/download/";
  const RELAY_ASSETS = ["Snap2Excel-PP-win64.zip", "update.json", "config.json", "models.json"];
  const FALLBACK_RELEASE = {
    tag_name: "v1.1.6",
    name: "Snap2Excel-PP v1.1.6",
    published_at: "2026-12-08T07:34:33Z",
    html_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/tag/v1.1.6`,
    assets: [
      {
        name: "Snap2Excel-PP-win64.zip",
        size: 82444339,
        browser_download_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/v1.1.6/Snap2Excel-PP-win64.zip`,
        proxy_download_url: "/releases/download/v1.1.6/Snap2Excel-PP-win64.zip",
      },
      {
        name: "update.json",
        size: 146,
        browser_download_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/v1.1.6/update.json`,
        proxy_download_url: "/releases/download/v1.1.6/update.json",
      },
      {
        name: "config.json",
        size: 1828,
        browser_download_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/v1.1.6/config.json`,
        proxy_download_url: "/releases/download/v1.1.6/config.json",
      },
      {
        name: "models.json",
        size: 4702,
        browser_download_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/v1.1.6/models.json`,
        proxy_download_url: "/releases/download/v1.1.6/models.json",
      },
    ],
  };

  const state = {
    proxyAvailable: false,
    routeMode: "direct", // "proxy" | "direct"
    releases: [FALLBACK_RELEASE],
    previewMode: document.documentElement.getAttribute("data-theme") === "dark" ? "dark" : "light",
  };

  function formatBytes(bytes) {
    if (!Number.isFinite(bytes) || bytes <= 0) return "";
    if (bytes < 1024) return `${bytes} B`;
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
    return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  }

  function formatDate(iso) {
    if (!iso) return "";
    const d = new Date(iso);
    if (Number.isNaN(d.getTime())) return "";
    return d.toLocaleDateString("zh-CN", { year: "numeric", month: "2-digit", day: "2-digit" });
  }

  function escapeHtml(str) {
    return String(str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function getAssetUrl(tag, asset) {
    if (state.proxyAvailable && state.routeMode === "proxy") {
      if (asset.proxy_download_url) return asset.proxy_download_url;
      return `/releases/download/${encodeURIComponent(tag)}/${encodeURIComponent(asset.name)}`;
    }
    return (
      asset.browser_download_url ||
      `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/download/${encodeURIComponent(tag)}/${encodeURIComponent(asset.name)}`
    );
  }

  function getLatestAssetUrl(assetName) {
    if (state.proxyAvailable && state.routeMode === "proxy") {
      return `${CF_PROXY_LATEST}${encodeURIComponent(assetName)}`;
    }
    return `${GITHUB_DIRECT_LATEST}${encodeURIComponent(assetName)}`;
  }

  // Image fallback (for GitHub Pages branch deploy without running build-pages.sh)
  function attachImageFallback(img, fallbackUrl) {
    if (!img || !fallbackUrl) return;
    img.onerror = () => {
      if (img.dataset.fallbackApplied === fallbackUrl) return;
      img.dataset.fallbackApplied = fallbackUrl;
      img.src = fallbackUrl;
    };
  }

  // Theme & Screenshot Preview
  const themeToggle = document.getElementById("theme-toggle");
  const iconSun = document.getElementById("icon-sun");
  const iconMoon = document.getElementById("icon-moon");
  const previewImg = document.getElementById("hero-preview-img");
  const previewButtons = document.querySelectorAll("[data-preview]");

  function updateThemeIcons(theme) {
    if (!iconSun || !iconMoon) return;
    iconSun.style.display = theme === "dark" ? "block" : "none";
    iconMoon.style.display = theme === "dark" ? "none" : "block";
  }

  function setPreviewMode(mode) {
    state.previewMode = mode;
    previewButtons.forEach((btn) => {
      const active = btn.dataset.preview === mode;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", String(active));
    });
    if (previewImg) {
      const targetSrc = mode === "dark" ? previewImg.dataset.darkSrc : previewImg.dataset.lightSrc;
      const fallbackSrc = mode === "dark" ? previewImg.dataset.darkFallback : previewImg.dataset.lightFallback;
      previewImg.dataset.fallbackApplied = "";
      attachImageFallback(previewImg, fallbackSrc);
      previewImg.src = targetSrc;
    }
  }

  const initialTheme = document.documentElement.getAttribute("data-theme") || "light";
  updateThemeIcons(initialTheme);
  setPreviewMode(initialTheme);

  if (themeToggle) {
    themeToggle.addEventListener("click", () => {
      const current = document.documentElement.getAttribute("data-theme") || "light";
      const next = current === "dark" ? "light" : "dark";
      document.documentElement.setAttribute("data-theme", next);
      try {
        localStorage.setItem("snap2excel-theme", next);
      } catch {
        // Ignore storage errors
      }
      updateThemeIcons(next);
      setPreviewMode(next);
    });
  }

  previewButtons.forEach((btn) => {
    btn.addEventListener("click", () => setPreviewMode(btn.dataset.preview));
  });

  const mergedDemoImg = document.getElementById("merged-demo-img");
  if (mergedDemoImg) {
    attachImageFallback(mergedDemoImg, mergedDemoImg.dataset.fallback);
  }

  // Lightbox
  const lightbox = document.getElementById("lightbox");
  const lightboxImg = document.getElementById("lightbox-img");

  function openLightbox(img) {
    if (!lightbox || !lightboxImg || !img) return;
    lightboxImg.src = img.currentSrc || img.src;
    lightboxImg.alt = img.alt || "";
    lightbox.classList.add("open");
  }

  [previewImg, mergedDemoImg].forEach((img) => {
    if (img) {
      img.addEventListener("click", () => openLightbox(img));
    }
  });

  if (lightbox) {
    lightbox.addEventListener("click", () => lightbox.classList.remove("open"));
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape") lightbox.classList.remove("open");
    });
  }

  // Tabs
  const tabButtons = document.querySelectorAll("[data-tab]");
  tabButtons.forEach((btn) => {
    btn.addEventListener("click", () => {
      const target = btn.dataset.tab;
      tabButtons.forEach((b) => {
        const active = b.dataset.tab === target;
        b.classList.toggle("active", active);
        b.setAttribute("aria-selected", String(active));
      });
      document.querySelectorAll(".tab-panel").forEach((panel) => {
        panel.classList.toggle("active", panel.id === `tab-${target}`);
      });
    });
  });

  // Copy buttons
  document.querySelectorAll("[data-copy-target]").forEach((btn) => {
    btn.addEventListener("click", async () => {
      const targetEl = document.getElementById(btn.dataset.copyTarget);
      if (!targetEl) return;
      try {
        await navigator.clipboard.writeText(targetEl.textContent || "");
        const prev = btn.textContent;
        btn.textContent = "已复制";
        setTimeout(() => {
          btn.textContent = prev;
        }, 1600);
      } catch {
        btn.textContent = "复制失败";
      }
    });
  });

  // Releases & Route Rendering
  function renderDownloads() {
    const latest = state.releases[0] || FALLBACK_RELEASE;
    const tag = latest.tag_name || "v1.1.6";
    const zipAsset =
      (latest.assets || []).find((a) => a.name.toLowerCase().endsWith(".zip")) ||
      FALLBACK_RELEASE.assets[0];
    const zipUrl = getLatestAssetUrl(zipAsset.name);
    const sizeText = formatBytes(zipAsset.size);

    document.querySelectorAll("[data-latest-tag]").forEach((el) => {
      el.textContent = tag;
    });

    const heroDownloadBtn = document.getElementById("hero-download-btn");
    const heroDownloadLabel = document.getElementById("hero-download-label");
    const heroAssetSize = document.getElementById("hero-asset-size");
    if (heroDownloadBtn) heroDownloadBtn.href = zipUrl;
    if (heroDownloadLabel) heroDownloadLabel.textContent = `下载 Windows x64 便携版 (${tag})`;
    if (heroAssetSize) {
      heroAssetSize.textContent = sizeText ? `${zipAsset.name} (${sizeText})` : zipAsset.name;
    }

    const mainDownloadBtn = document.getElementById("main-download-btn");
    const latestBadge = document.getElementById("latest-version-badge");
    const latestDate = document.getElementById("latest-publish-date");
    const latestPageBtn = document.getElementById("latest-release-page-btn");
    const latestChips = document.getElementById("latest-assets-chips");

    if (mainDownloadBtn) {
      mainDownloadBtn.href = zipUrl;
      mainDownloadBtn.textContent = sizeText
        ? `下载 ${zipAsset.name} (${sizeText})`
        : `下载 ${zipAsset.name}`;
    }
    if (latestBadge) latestBadge.textContent = `最新版本 ${tag}`;
    if (latestDate) {
      const dateStr = formatDate(latest.published_at);
      latestDate.textContent = dateStr ? `发布于 ${dateStr}` : "";
    }
    if (latestPageBtn && latest.html_url) {
      latestPageBtn.href = latest.html_url;
    }

    if (latestChips) {
      const otherAssets = (latest.assets || []).filter((a) => a.name !== zipAsset.name);
      latestChips.innerHTML = otherAssets
        .map((a) => {
          const href = getLatestAssetUrl(a.name);
          const sz = formatBytes(a.size);
          return `<a class="asset-chip" href="${escapeHtml(href)}">${escapeHtml(a.name)}${sz ? ` · ${escapeHtml(sz)}` : ""}</a>`;
        })
        .join("");
    }

    // Route indicators
    const heroRoutePill = document.getElementById("hero-route-pill");
    const heroRouteText = document.getElementById("hero-route-text");
    const routeBanner = document.getElementById("route-banner");
    const routeBannerText = document.getElementById("route-banner-text");
    const routeSwitcher = document.getElementById("route-switcher");

    const usingProxy = state.proxyAvailable && state.routeMode === "proxy";
    if (heroRouteText) {
      heroRouteText.textContent = usingProxy
        ? "Cloudflare Pages 专属下载中转已启用"
        : "GitHub Releases 官方直连";
    }
    if (heroRoutePill) {
      heroRoutePill.classList.toggle("pill-route", usingProxy);
    }
    if (routeBanner) {
      routeBanner.classList.toggle("direct-mode", !usingProxy);
    }
    if (routeBannerText) {
      if (usingProxy) {
        routeBannerText.innerHTML =
          `<strong>⚡ Cloudflare Pages 内嵌中转已启用：</strong>下载流量经本站 <code>/releases/*</code> Functions 仅中转 <code>${REPO_OWNER}/${REPO_NAME}</code> 官方 Releases，支持 Range 断点续传。`;
      } else if (state.proxyAvailable) {
        routeBannerText.innerHTML =
          `<strong>当前线路：GitHub 官方直连</strong>（已手动切换，可随时切回 Cloudflare Pages 中转）。`;
      } else {
        routeBannerText.innerHTML =
          `<strong>当前线路：GitHub Releases 官方直连</strong>（静态托管环境，部署至 Cloudflare Pages 后将自动启用内嵌下载中转）。`;
      }
    }
    if (routeSwitcher) {
      routeSwitcher.style.display = state.proxyAvailable ? "inline-flex" : "none";
      routeSwitcher.querySelectorAll("button[data-route]").forEach((b) => {
        b.classList.toggle("active", b.dataset.route === state.routeMode);
      });
    }

    // Historical releases list
    const listEl = document.getElementById("releases-list");
    if (listEl) {
      const history = state.releases.slice(0, 6);
      listEl.innerHTML = history
        .map((rel, idx) => {
          const rTag = rel.tag_name || "";
          const rDate = formatDate(rel.published_at);
          const assetsHtml = (rel.assets || [])
            .map((a) => {
              const href = getAssetUrl(rTag, a);
              const sz = formatBytes(a.size);
              return `<a class="asset-chip" href="${escapeHtml(href)}">${escapeHtml(a.name)}${sz ? ` · ${escapeHtml(sz)}` : ""}</a>`;
            })
            .join("");

          return `
            <article class="release-card">
              <div class="release-head">
                <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap;">
                  <span class="release-tag">${escapeHtml(rTag)}</span>
                  ${idx === 0 ? '<span class="brand-tag">Latest</span>' : ""}
                  ${rDate ? `<span class="release-date">${escapeHtml(rDate)}</span>` : ""}
                </div>
                <a class="btn btn-secondary btn-sm" href="${escapeHtml(rel.html_url || `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/tag/${encodeURIComponent(rTag)}`)}" target="_blank" rel="noopener noreferrer">Release 页面</a>
              </div>
              <div class="release-assets">${assetsHtml}</div>
            </article>
          `;
        })
        .join("");
    }
  }

  const routeSwitcherEl = document.getElementById("route-switcher");
  if (routeSwitcherEl) {
    routeSwitcherEl.querySelectorAll("button[data-route]").forEach((btn) => {
      btn.addEventListener("click", () => {
        state.routeMode = btn.dataset.route;
        renderDownloads();
      });
    });
  }

  const copyLatestUrlBtn = document.getElementById("copy-latest-url-btn");
  if (copyLatestUrlBtn) {
    copyLatestUrlBtn.addEventListener("click", async () => {
      const latest = state.releases[0] || FALLBACK_RELEASE;
      const zipAsset =
        (latest.assets || []).find((a) => a.name.toLowerCase().endsWith(".zip")) ||
        FALLBACK_RELEASE.assets[0];
      const url = new URL(getLatestAssetUrl(zipAsset.name), window.location.href).toString();
      try {
        await navigator.clipboard.writeText(url);
        const prev = copyLatestUrlBtn.textContent;
        copyLatestUrlBtn.textContent = "已复制下载链接";
        setTimeout(() => {
          copyLatestUrlBtn.textContent = prev;
        }, 1600);
      } catch {
        copyLatestUrlBtn.textContent = "复制失败";
      }
    });
  }

  async function initReleases() {
    // 1. Cloudflare Pages: the only server-side piece is the /releases/* download
    //    relay. Version data comes from the relayed update.json itself, so no
    //    GitHub REST API call is made (and no token or rate limit is involved).
    try {
      const manifestResp = await fetch(`${CF_PROXY_LATEST}update.json`, {
        headers: { Accept: "application/json" },
      });
      if (manifestResp.ok && manifestResp.headers.get("X-CF-Pages-Proxy") === "1") {
        const manifest = await manifestResp.json();
        const sizes = await Promise.all(
          RELAY_ASSETS.map((name) =>
            fetch(`${CF_PROXY_LATEST}${encodeURIComponent(name)}`, { method: "HEAD" })
              .then((r) => Number(r.headers.get("content-length")) || 0)
              .catch(() => 0)
          )
        );
        const version = typeof manifest.version === "string" ? manifest.version : "";
        state.proxyAvailable = true;
        state.routeMode = "proxy";
        state.releases = [
          {
            tag_name: version ? `v${version}` : "latest",
            html_url: `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/latest`,
            assets: RELAY_ASSETS.map((name, i) => ({
              name,
              size: sizes[i],
              browser_download_url: `${GITHUB_DIRECT_LATEST}${encodeURIComponent(name)}`,
              proxy_download_url: `${CF_PROXY_LATEST}${encodeURIComponent(name)}`,
            })),
          },
        ];
        renderDownloads();
        return;
      }
    } catch {
      // Static hosting (GitHub Pages / local preview) — fall through to GitHub API
    }

    // 2. GitHub Pages: fetch release metadata directly from GitHub API.
    // Safe here: each visitor spends their own IP's anonymous quota, and only
    // this path can enumerate history.
    try {
      const resp = await fetch(GITHUB_RELEASES_API, {
        headers: { Accept: "application/vnd.github+json" },
      });
      if (resp.ok) {
        const list = await resp.json();
        if (Array.isArray(list) && list.length > 0) {
          state.releases = list.filter((r) => r && !r.draft);
        }
      }
    } catch {
      // Keep FALLBACK_RELEASE
    }

    renderDownloads();
  }

  renderDownloads();
  initReleases();
})();
