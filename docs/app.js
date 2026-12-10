(() => {
  "use strict";

  const REPO_OWNER = "x500x";
  const REPO_NAME = "Snap2Excel-PP";
  const GITHUB_DIRECT_LATEST = `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/latest/download/`;
  const GITHUB_RELEASE_LATEST_PAGE = `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/latest`;
  const CF_PROXY_LATEST = "/releases/latest/download/";

  const ASSET_DESCRIPTIONS = {
    "Snap2Excel-PP-win64.zip": "Windows x64 小体积主包（GUI 双模 + 推理运行时，CPU + Vulkan）",
    "Snap2Excel-PP-cuda-vlm.zip": "CUDA VLM 加速包（MinerU Standard / Advanced 的 GPU 后端）",
    "Snap2Excel-PP-cuda-ocr.zip": "CUDA OCR 加速包（GPU 版 Paddle + CUDA 11.8 / cuDNN 8.9）",
    "Snap2Excel-PP-win64-cuda-full.zip": "完整 CUDA 包（主包 + VLM GPU + OCR GPU）",
    "Snap2Excel-PP-win64-cuda-full.7z": "完整 CUDA 包（7z 压缩，主包 + VLM GPU + OCR GPU）",
    "update.json": "软件本体自动更新清单（版本号、包名与 SHA-256）",
    "config.json": "模型下拉选项与 OCR 通道配置清单",
    "models.json": "本地模型下载地址、体积与 SHA-256 校验清单",
  };

  const CUDA_VARIANTS = [
    ["cuda-vlm-btn", "Snap2Excel-PP-cuda-vlm.zip", "CUDA VLM 包"],
    ["cuda-ocr-btn", "Snap2Excel-PP-cuda-ocr.zip", "CUDA OCR 包"],
    ["cuda-full-btn", "Snap2Excel-PP-win64-cuda-full.zip", "完整 CUDA 包"],
  ];

  const DEFAULT_ASSETS = [
    { name: "Snap2Excel-PP-win64.zip", size: 108652352 },
    { name: "Snap2Excel-PP-cuda-vlm.zip", size: 755792349 },
    { name: "Snap2Excel-PP-cuda-ocr.zip", size: 0 },
    { name: "Snap2Excel-PP-win64-cuda-full.zip", size: 0 },
    { name: "update.json", size: 146 },
    { name: "config.json", size: 2209 },
    { name: "models.json", size: 7752 },
  ];

  const state = {
    proxyAvailable: false,
    routeMode: "direct", // "proxy" | "direct"
    tag: "v1.2.0",
    zipName: "Snap2Excel-PP-win64.zip",
    sha256: "",
    publishedAt: "",
    assets: DEFAULT_ASSETS.map((a) => ({ ...a })),
    previewMode: document.documentElement.getAttribute("data-theme") === "dark" ? "dark" : "light",
  };

  function formatBytes(bytes) {
    if (!Number.isFinite(bytes) || bytes <= 0) return "";
    if (bytes < 1000) return `${bytes} B`;
    if (bytes < 1000 * 1000) return `${(bytes / 1000).toFixed(1)} KB`;
    return `${(bytes / 1000000).toFixed(1)} MB`;
  }

  function formatDate(raw) {
    if (!raw) return "";
    const d = new Date(raw);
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

  function normalizeTag(version) {
    if (!version || typeof version !== "string") return "";
    const trimmed = version.trim();
    if (!trimmed) return "";
    return trimmed.startsWith("v") ? trimmed : `v${trimmed}`;
  }

  function getLatestAssetUrl(assetName) {
    const encoded = encodeURIComponent(assetName);
    if (state.proxyAvailable && state.routeMode === "proxy") {
      return `${CF_PROXY_LATEST}${encoded}`;
    }
    return `${GITHUB_DIRECT_LATEST}${encoded}`;
  }

  function getReleasePageUrl() {
    if (state.tag && state.tag !== "latest") {
      return `https://github.com/${REPO_OWNER}/${REPO_NAME}/releases/tag/${encodeURIComponent(state.tag)}`;
    }
    return GITHUB_RELEASE_LATEST_PAGE;
  }

  // Image fallback for GitHub Pages branch deploy without build-pages.sh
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
  const previewImg = document.getElementById("hero-preview-img");
  const previewButtons = document.querySelectorAll("[data-preview]");

  function setPreviewMode(mode) {
    state.previewMode = mode === "dark" ? "dark" : "light";
    previewButtons.forEach((btn) => {
      const active = btn.dataset.preview === state.previewMode;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", String(active));
    });
    if (previewImg) {
      const targetSrc = state.previewMode === "dark" ? previewImg.dataset.darkSrc : previewImg.dataset.lightSrc;
      const fallbackSrc =
        state.previewMode === "dark" ? previewImg.dataset.darkFallback : previewImg.dataset.lightFallback;
      previewImg.dataset.fallbackApplied = "";
      attachImageFallback(previewImg, fallbackSrc);
      previewImg.src = targetSrc;
    }
  }

  const initialTheme = document.documentElement.getAttribute("data-theme") || "light";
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
  const lightboxCaption = document.getElementById("lightbox-caption");
  const lightboxClose = document.getElementById("lightbox-close");
  const heroZoomBtn = document.getElementById("hero-zoom-btn");

  function openLightbox(img) {
    if (!lightbox || !lightboxImg || !img) return;
    lightboxImg.src = img.currentSrc || img.src;
    lightboxImg.alt = img.alt || "";
    if (lightboxCaption) lightboxCaption.textContent = img.alt || "";
    lightbox.classList.add("open");
    lightbox.setAttribute("aria-hidden", "false");
  }

  function closeLightbox() {
    if (!lightbox) return;
    lightbox.classList.remove("open");
    lightbox.setAttribute("aria-hidden", "true");
  }

  [previewImg, mergedDemoImg].forEach((img) => {
    if (img) {
      img.addEventListener("click", () => openLightbox(img));
    }
  });

  if (heroZoomBtn && previewImg) {
    heroZoomBtn.addEventListener("click", () => openLightbox(previewImg));
  }

  if (lightboxClose) {
    lightboxClose.addEventListener("click", closeLightbox);
  }

  if (lightbox) {
    lightbox.addEventListener("click", (e) => {
      if (e.target === lightbox) closeLightbox();
    });
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape") closeLightbox();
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

  // Clipboard helper
  async function copyTextWithFeedback(btn, text, successLabel) {
    if (!btn) return;
    const prev = btn.textContent;
    try {
      await navigator.clipboard.writeText(text);
      btn.textContent = successLabel;
      setTimeout(() => {
        btn.textContent = prev;
      }, 1500);
    } catch {
      btn.textContent = "复制失败";
      setTimeout(() => {
        btn.textContent = prev;
      }, 1500);
    }
  }

  document.querySelectorAll("[data-copy-target]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const targetEl = document.getElementById(btn.dataset.copyTarget);
      if (!targetEl) return;
      copyTextWithFeedback(btn, (targetEl.textContent || "").trim(), "已复制");
    });
  });

  // Render downloads & manifest
  function renderDownloads() {
    const tag = state.tag || "v1.2.0";
    const zipAsset =
      state.assets.find((a) => a.name === state.zipName) ||
      state.assets.find((a) => a.name.toLowerCase().endsWith(".zip")) ||
      DEFAULT_ASSETS[0];
    const zipUrl = getLatestAssetUrl(zipAsset.name);
    const zipSize = formatBytes(zipAsset.size);
    const usingProxy = state.proxyAvailable && state.routeMode === "proxy";

    document.querySelectorAll("[data-latest-tag]").forEach((el) => {
      el.textContent = tag;
    });

    const heroDownloadBtn = document.getElementById("hero-download-btn");
    const heroDownloadLabel = document.getElementById("hero-download-label");
    const heroAssetSize = document.getElementById("hero-asset-size");
    if (heroDownloadBtn) heroDownloadBtn.href = zipUrl;
    if (heroDownloadLabel) heroDownloadLabel.textContent = `下载 Windows x64 便携版 (${tag})`;
    if (heroAssetSize) {
      heroAssetSize.textContent = zipSize ? `${zipAsset.name} (${zipSize})` : zipAsset.name;
    }

    const heroRouteTag = document.getElementById("hero-route-tag");
    const heroRouteText = document.getElementById("hero-route-text");
    if (heroRouteTag) heroRouteTag.classList.toggle("is-proxy", usingProxy);
    if (heroRouteText) {
      heroRouteText.textContent = usingProxy ? "CF 中转就绪" : "GitHub 直连";
    }

    const latestBadge = document.getElementById("latest-version-badge");
    const latestDate = document.getElementById("latest-publish-date");
    const mainDownloadBtn = document.getElementById("main-download-btn");
    const mainDownloadLabel = document.getElementById("main-download-label");
    const latestPageBtn = document.getElementById("latest-release-page-btn");
    const routeStatusText = document.getElementById("route-status-text");
    const routeSwitcher = document.getElementById("route-switcher");
    const manifestRouteHint = document.getElementById("manifest-route-hint");
    const manifestList = document.getElementById("manifest-list");
    const checksumBox = document.getElementById("checksum-box");
    const checksumValue = document.getElementById("checksum-value");

    if (latestBadge) latestBadge.textContent = tag;
    if (latestDate) {
      const formatted = formatDate(state.publishedAt);
      latestDate.textContent = formatted ? `更新于 ${formatted}` : "";
    }
    if (mainDownloadBtn) mainDownloadBtn.href = zipUrl;
    if (mainDownloadLabel) {
      mainDownloadLabel.textContent = zipSize
        ? `下载 ${zipAsset.name} (${zipSize})`
        : `下载 ${zipAsset.name}`;
    }
    for (const [id, assetName, label] of CUDA_VARIANTS) {
      const btn = document.getElementById(id);
      if (!btn) continue;
      const asset =
        state.assets.find((a) => a.name === assetName) ||
        (assetName.endsWith(".zip")
          ? state.assets.find((a) => a.name === assetName.replace(/\.zip$/, ".7z"))
          : null);
      if (asset) {
        btn.href = getLatestAssetUrl(asset.name);
        const size = formatBytes(asset.size);
        btn.textContent = size ? `${label} (${size})` : label;
        btn.style.display = "";
      } else {
        btn.style.display = "none";
      }
    }
    if (latestPageBtn) latestPageBtn.href = getReleasePageUrl();

    if (routeStatusText) {
      routeStatusText.classList.toggle("is-proxy", usingProxy);
      if (usingProxy) {
        routeStatusText.textContent = "Cloudflare Pages 专属中转 · 支持 Range";
      } else if (state.proxyAvailable) {
        routeStatusText.textContent = "GitHub 官方直连（已手动切换）";
      } else {
        routeStatusText.textContent = "GitHub Releases 官方直连";
      }
    }

    if (routeSwitcher) {
      routeSwitcher.classList.toggle("is-hidden", !state.proxyAvailable);
      routeSwitcher.querySelectorAll("button[data-route]").forEach((btn) => {
        const active = btn.dataset.route === state.routeMode;
        btn.classList.toggle("active", active);
        btn.setAttribute("aria-selected", String(active));
      });
    }

    if (manifestRouteHint) {
      manifestRouteHint.textContent = usingProxy ? "经本站 /releases/* 中转" : "直连 github.com";
    }

    if (manifestList) {
      manifestList.innerHTML = state.assets
        .map((asset) => {
          const href = getLatestAssetUrl(asset.name);
          const sz = formatBytes(asset.size);
          const desc = ASSET_DESCRIPTIONS[asset.name] || "Release 发布资产";
          return `
            <a class="manifest-row" href="${escapeHtml(href)}">
              <div class="manifest-file">
                <span class="manifest-name">${escapeHtml(asset.name)}</span>
                <span class="manifest-desc">${escapeHtml(desc)}</span>
              </div>
              <span class="manifest-size">${escapeHtml(sz || "—")}</span>
              <span class="manifest-dl">下载</span>
            </a>
          `;
        })
        .join("");
    }

    if (checksumBox && checksumValue) {
      const hasSha = typeof state.sha256 === "string" && state.sha256.trim().length > 0;
      checksumBox.classList.toggle("is-hidden", !hasSha);
      if (hasSha) checksumValue.textContent = state.sha256.trim();
    }
  }

  const routeSwitcherEl = document.getElementById("route-switcher");
  if (routeSwitcherEl) {
    routeSwitcherEl.querySelectorAll("button[data-route]").forEach((btn) => {
      btn.addEventListener("click", () => {
        state.routeMode = btn.dataset.route === "proxy" ? "proxy" : "direct";
        renderDownloads();
      });
    });
  }

  const copyLatestUrlBtn = document.getElementById("copy-latest-url-btn");
  if (copyLatestUrlBtn) {
    copyLatestUrlBtn.addEventListener("click", () => {
      const url = new URL(getLatestAssetUrl(state.zipName), window.location.href).toString();
      copyTextWithFeedback(copyLatestUrlBtn, url, "已复制链接");
    });
  }

  const copyShaBtn = document.getElementById("copy-sha256-btn");
  if (copyShaBtn) {
    copyShaBtn.addEventListener("click", () => {
      if (!state.sha256) return;
      copyTextWithFeedback(copyShaBtn, state.sha256, "已复制");
    });
  }

  /**
   * Release metadata comes from ./release-meta.json, written at build time by
   * scripts/build-pages.sh straight from GitHub. The page therefore issues no
   * /releases/* requests while loading (each one would bill a Workers request);
   * only an actual download goes through the relay, and only when the build
   * marked the relay as available.
   */
  async function initReleases() {
    try {
      const metaResp = await fetch("release-meta.json", { headers: { Accept: "application/json" } });
      if (metaResp.ok) {
        const meta = await metaResp.json();
        const tag = normalizeTag(meta.version);
        if (tag) state.tag = tag;
        if (typeof meta.zip === "string" && meta.zip.trim()) state.zipName = meta.zip.trim();
        if (typeof meta.sha256 === "string") state.sha256 = meta.sha256.trim();
        if (typeof meta.published_at === "string") state.publishedAt = meta.published_at;
        if (Array.isArray(meta.assets) && meta.assets.length > 0) {
          state.assets = meta.assets
            .filter((a) => a && typeof a.name === "string" && a.name)
            .map((a) => ({ name: a.name, size: Number(a.size) || 0 }));
        }
        state.proxyAvailable = meta.proxy === true;
        state.routeMode = state.proxyAvailable ? "proxy" : "direct";
      }
    } catch {
      // Keep embedded defaults; direct GitHub links still work
    }

    renderDownloads();
  }

  renderDownloads();
  initReleases();
})();
