# Snap2Excel-PP 隐私边界与数据流说明（PRIV-01）

> 本文档面向企业 IT 安全审计、财务/法务合规人员与普通用户，完整披露 Snap2Excel-PP 在**默认离线模式**、**本地按需下载模式**、**可选云端 OCR 模式**与**纯离线锁定模式（Strict Offline）**下的全部网络请求、本地落盘产物与清理机制。

---

## 1. 数据处理原则与三种运行模式

| 运行模式 | 用户文档 / 图片 / PDF 去向 | 允许的外部网络行为 | 适用场景 |
| --- | --- | --- | --- |
| **本地默认模式** | **100% 保留在本机内存与本地磁盘，绝不上传至任何服务器** | 仅在用户主动操作或首次缺少模型时，从配置源拉取模型文件（`ModelScope` / `HF-Mirror` / `GitHub`）或检查版本更新 | 日常办公、个人与中小企业 |
| **纯离线锁定模式（`strictOfflineMode` / `--strict-offline`）** | **100% 本机处理，零外联** | **完全禁止一切出网行为**：拒绝自动下载模型、禁止检查软件更新、禁用百度/腾讯云端 OCR 与远程 VLM 端点 | 金融内网、政企涉密网、无互联网终端 |
| **显式启用云端 OCR 模式** | **仅当用户主动填写 API 凭证并勾选对应引擎时**，才将当前识别图像发送至用户自选的云服务商（百度 PaddleOCR AI Studio 或腾讯云表格识别） | 调用用户显式选择的云端 HTTPS 接口；严格离线模式下被硬拦截 | 用户自愿选用第三方云端服务处理极端低清文档 |

---

## 2. 完整网络端点清单（Network Egress Inventory）

| 功能模块 | 源码位置 | 触发条件 | 目标域名 / 端点 | 传输内容 | 纯离线模式行为 |
| --- | --- | --- | --- | --- | --- |
| 模型按需下载 | `src/model_fetch.cpp`、`src/mirror_fetch.cpp`、`resources/models.json` | 缺少模型且未禁用自动下载，或用户点击“下载模型” | `www.modelscope.cn`、`hf-mirror.com`、`huggingface.co`、`paddle-model-ecology.bj.bcebos.com` | HTTP GET 模型权重与 `inference.yml`（SHA-256 校验）；**不含任何用户文档内容** | **阻断** |
| 软件更新检查与下载 | `src/model_fetch.cpp`、`src/github_direct.cpp` | 用户点击“检查更新”或启用自动检查更新 | GitHub Releases / Cloudflare Pages 中转（`update.json`、发布压缩包、S2ED 差分包） | HTTP GET 版本清单与安装包；**不含用户文档内容，无遥测上报** | **阻断** |
| 百度云端 OCR（可选） | `src/cloud_ocr.cpp` | 仅当用户显式开启并配置 `cloudToken` | 用户配置的百度 AI Studio OCR HTTPS 接口 | 当前识别图像（Base64）与 Token | **阻断** |
| 腾讯云表格识别（可选） | `src/tencent_ocr.cpp` | 仅当用户显式开启并配置 `SecretId/SecretKey` | `ocr.tencentcloudapi.com`（TC3-HMAC-SHA256 签名） | 当前识别图像与签名鉴权头 | **阻断** |
| 远程 VLM 端点（可选） | `src/mineru_vlm.cpp` | 仅当用户显式配置 `vlm.serverUrl` 或 `SNAP2EXCEL_VLM_URL` | 用户自行部署的 OpenAI 兼容端点 | 当前表格图像与提示词 | **阻断** |
| 遥测 / 埋点 / 广告 / 静默上传 | **无** | 永不触发 | **无** | **零遥测、零静默上报** | 无 |

---

## 3. 本地落盘产物清单与敏感信息防护

| 落盘位置 / 文件 | 写入时机 | 包含内容 | 安全与隐私保护机制 |
| --- | --- | --- | --- |
| `settings.json`（程序目录或用户目录） | 用户修改设置且开启持久化时 | 算法、预处理、快捷键、窗口布局、可选云端凭证 | 1. 云端 Token / SecretKey 使用 Windows **DPAPI（`CryptProtectData`）当前用户态加密**存储，绝不明文落盘；<br>2. 导出离线部署包（`offline_bundle`）时强制脱敏剥离所有云端密钥、历史文件路径并写入 `strictOfflineMode: true`。 |
| `drafts/session_*.s2ew` 与 `.bak`（自动恢复草稿） | 用户手动编辑表格后按需自动保存（`SAVE-02`） | 当前工作表编辑内容、校对状态（含 CRC32 校验） | 1. **敏感文档默认禁落盘**：对带密码加密 PDF、剪贴板来源截图、或未开启磁盘持久化时，默认禁止写入自动草稿；<br>2. 正常导出或用户选择丢弃后自动清理草稿与备份；<br>3. 支持在设置中彻底关闭草稿自动保存或一键清空全部本地草稿。 |
| `logs/snap2excel-*.log`（诊断日志） | 运行期按级别记录 | 阶段耗时、路由决策、错误码、硬件后端信息 | 严禁打印云端密钥、PDF 打开密码或大段原始表格业务正文；导出诊断包前提示用户审查。 |
| `dumps/*.dmp`（崩溃转储） | 仅发生未捕获致命异常时由 `src/crash_dump.h` 生成 | 最小堆栈与模块信息（`MiniDumpNormal`） | 不自动上传；用户可手动查看或删除。 |
| `ov_cache/`（OpenVINO 算子编译缓存） | 启用 OpenVINO GPU 首次编译模型时 | 模型图编译二进制缓存（仅含模型结构，不含用户图片数据） | 可安全随时删除，删除后下次启动自动重建。 |
| 异常清单匿名 CSV（`REV-04`） | 仅当用户主动点击导出时 | 仅导出工作表序号、单元格坐标、置信度数值与机器原因码（如 `SUM_MISMATCH`、`LOW_CONF`） | **严格零正文泄露**：不包含任何原始单元格文字、金额、身份证号或文件名。 |

---

## 4. 一键清理与内网离线部署要求

1. **一键清理本地残留**：用户可随时通过菜单/设置中的清理入口删除本地草稿（`drafts/`）、历史缓存与运行日志，或在退出后手动清空对应目录。
2. **离线包脱敏契约（`src/offline_bundle.cpp`）**：离线包内嵌的 `settings.json` 模板经由白名单生成，强制置空 `cloudToken`、`tencentSecretId`、`tencentSecretKey`、`vlmServerUrl`、`recentFiles`，强制置 `strictOfflineMode: true`、`autoCheckUpdate: false`、`useCloudOcr: false`、`useTencentOcr: false`。
3. **企业内网验证方式**：在完全断开网络的环境中运行：
   ```powershell
   Snap2Excel-PP-cli.exe input.pdf --strict-offline --out output.xlsx
   ```
   程序将仅依赖本地 `models/` 目录完成识别与原子导出；若缺少必需模型，明确报错并列出缺失清单，不发起任何网络连接。
