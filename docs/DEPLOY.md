# GitHub Pages 与 Cloudflare Pages 部署说明

本仓库的官网静态页面位于 `docs/`，Cloudflare Pages 内嵌 Functions 位于仓库根目录 `functions/`，两套平台共用同一套前端源码，页面加载时会自动探测是否启用了 Cloudflare Pages 中转。

## 1. GitHub Pages 部署（推荐 Actions）

1. 打开仓库 **Settings → Pages**。
2. 在 **Build and deployment → Source** 中选择 **GitHub Actions**。
3. 推送到 `main` 分支后，`.github/workflows/pages.yml` 会自动执行 `sh scripts/build-pages.sh`（同步 `assets/` 截图与 `resources/app.ico`）并发布 `docs/`。

> 即使直接选择 **Deploy from a branch (`main` / `/docs`)**，页面也会在本地图片缺失时自动回退至 `raw.githubusercontent.com`。

## 2. Cloudflare Pages 部署（含 Releases 专属下载中转）

1. 在 Cloudflare Dashboard 进入 **Workers & Pages → Create → Pages → Connect to Git**，选择 `x500x/Snap2Excel-PP`。
2. 构建配置填写：
   - **Build command**: `sh scripts/build-pages.sh`
   - **Build output directory**: `docs`
   - **Root directory**: 留空（仓库根目录，Cloudflare Pages 会自动识别根目录的 `functions/`）
3. 无需配置任何令牌。CF 侧唯一的服务端代码就是 `/releases/*` 下载中转，不调用 `api.github.com`（该接口按出口 IP 限流，而 Pages Functions 与其他 Worker 共用 Cloudflare 出口，匿名调用只有 60 次/小时且不稳定）。版本号直接从中转回来的 `update.json` 读取。

### 内嵌 Functions 路由与安全边界

| 路由 | 作用 | 安全限制 |
| --- | --- | --- |
| `GET/HEAD /releases/latest/download/<asset>` | 代理下载最新 Release 资产 | 仅限 `x500x/Snap2Excel-PP`，支持 `Range` 断点续传与流式转发 |
| `GET/HEAD /releases/download/<tag>/<asset>` | 代理下载指定版本 Release 资产 | 严格校验 `tag` / `asset` 字符白名单，拒绝路径穿越与任意 URL 代理 |

所有重定向均手动跟随并校验目标域名，仅允许 `github.com/x500x/Snap2Excel-PP/releases/...` 以及 GitHub 官方资产域名（`objects.githubusercontent.com`、`release-assets.githubusercontent.com`、`github-releases.githubusercontent.com`），其他请求一律返回 `403` 或 `405`。

> 历史版本列表只存在于 GitHub Pages 一侧（浏览器直连 GitHub API，每个访客使用自己的 IP 配额）。Cloudflare Pages 一侧只展示最新版本。

## 3. 本地调试 Cloudflare Pages Functions

```bash
sh scripts/build-pages.sh
npx wrangler pages dev docs
```
