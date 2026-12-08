# GitHub Pages 与 Cloudflare Pages 部署说明

本仓库的官网静态页面位于 `docs/`，Cloudflare Pages 内嵌 Functions 位于仓库根目录 `functions/`，两套平台共用同一套前端源码，差异只体现在构建时生成的 `docs/release-meta.json` 里。

**零 GitHub API 依赖**：无论是 Cloudflare Pages 还是 GitHub Pages，服务端与前端代码均**完全不调用 `api.github.com`**，不存在匿名配额限流或令牌配置问题。

**页面加载不消耗 Workers 请求**：两套平台都在构建时由 `scripts/build-pages.sh` 直接从 GitHub 拉取最新 Release 的 `update.json` 与各资产 `Content-Length`，写入 `docs/release-meta.json`（版本号、zip 名、`sha256`、发布时间、资产体积、是否启用中转）。前端只读这个同源静态文件，打开页面不会触发任何 `/releases/*` 请求；**只有真正点击下载时才消耗 1 次 Workers 请求**。Cloudflare Pages 构建时以 `CF_PROXY=1` 运行该脚本，前端据此显示「CF 中转」线路，无需探测请求。

- **Cloudflare Pages**：下载链接走同源 `/releases/*` 中转（支持 Range 断点续传）。
- **GitHub Pages / 静态托管**：下载链接直接指向 `github.com/x500x/Snap2Excel-PP/releases/latest/download/...`。

## 1. GitHub Pages 部署（推荐 Actions）

1. 打开仓库 **Settings → Pages**。
2. 在 **Build and deployment → Source** 中选择 **GitHub Actions**。
3. 推送到 `main` 分支后，`.github/workflows/pages.yml` 会自动执行 `sh scripts/build-pages.sh`（同步 `assets/` 截图、`resources/app.ico` 与版本元数据）并发布 `docs/`。

> 即使直接选择 **Deploy from a branch (`main` / `/docs`)**，页面也会在本地图片缺失时自动回退至 `raw.githubusercontent.com`。

## 2. Cloudflare Pages 部署（含 Releases 专属下载中转）

`.github/workflows/cloudflare-pages.yml` **只在发布 Release（`release: published`）时自动运行**，或在 Actions 页面手动 `workflow_dispatch` 触发；普通推送到 `main` 不会再同步 Cloudflare Pages。运行时会执行 `sh scripts/build-pages.sh` 并调用 `wrangler pages deploy docs` 发布到项目 `snap2excel-pp`。

仓库 Secrets 中需要配置：

| Secret | 说明 |
| --- | --- |
| `CLOUDFLARE_API_TOKEN` | 在 **My Profile → API Tokens → Create Token** 创建，模板选 **Edit Cloudflare Workers**（已含 Pages 编辑权限）；或自定义为 `Account → Cloudflare Pages → Edit` |

Account ID 直接写在 workflow 里（`5d7a2bed9260511d5301ed81d018aa6f`），不是机密。

无需配置任何 GitHub 令牌。CF 侧唯一的服务端代码就是 `/releases/*` 下载中转，绝不调用 `api.github.com`。版本号、校验值与文件大小由构建时的 `scripts/build-pages.sh` 直接从 GitHub 抓取并写入静态 `release-meta.json`，页面加载不再经过中转。

> 若不使用 Actions，也可以在 Cloudflare Dashboard 用 **Connect to Git** 方式部署（Build command `CF_PROXY=1 sh scripts/build-pages.sh`，Build output directory `docs`，Root directory 留空），两者效果相同，不要同时启用。漏写 `CF_PROXY=1` 只会让页面默认走 GitHub 直连，下载仍可用。

### 内嵌 Functions 路由与安全边界

| 路由 | 作用 | 安全限制 |
| --- | --- | --- |
| `GET/HEAD /releases/latest/download/<asset>` | 代理下载最新 Release 资产 | 仅限 `x500x/Snap2Excel-PP`，支持 `Range` 断点续传与流式转发 |
| `GET/HEAD /releases/download/<tag>/<asset>` | 代理下载指定版本 Release 资产 | 严格校验 `tag` / `asset` 字符白名单，拒绝路径穿越与任意 URL 代理 |

所有重定向均手动跟随并校验目标域名，仅允许 `github.com/x500x/Snap2Excel-PP/releases/...` 以及 GitHub 官方资产域名（`objects.githubusercontent.com`、`release-assets.githubusercontent.com`、`github-releases.githubusercontent.com`），其他请求一律返回 `403` 或 `405`。

## 3. 本地调试 Cloudflare Pages Functions

```bash
sh scripts/build-pages.sh
npx wrangler pages dev docs
```
