# Snap2Excel-PP

![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6) ![C++](https://img.shields.io/badge/C%2B%2B-Win32%20%2F%20Direct2D-00599C) ![Paddle Inference](https://img.shields.io/badge/Paddle%20Inference-3.2.2%20FP32-2932E1) ![OpenCV](https://img.shields.io/badge/OpenCV-5.0.0-5C3EE8) ![Release](https://img.shields.io/badge/Version-1.2.0-2ea44f) ![License](https://img.shields.io/badge/License-MinerU%20Open%20Source-blue)

**Snap2Excel-PP** 是一款默认完全离线的 Windows 表格识别工具：把截图、照片、剪贴板或多页 PDF 里的表格，直接还原为可编辑的 Excel（`.xlsx`）。内置四档识别算法——默认的 **MinerU v4.4.1 C++ 移植**（PP-OCR + SLANet_plus TableMatch + 有线表结构重建）、与 PaddleX / PaddleOCR 逐单元格对齐的**自研流水线**，以及基于 **MinerU2.5-Pro-1.2B 视觉语言模型（VLM）** 的 Standard / Advanced 混合与全量模式。底层使用 Paddle Inference C++ 推理，**逐单元格**还原文字、合并单元格、列宽与行高；提供原生 Win32 + Direct2D 图形界面，同一个 `Snap2Excel-PP.exe` 也支持 `--image --run --export` 脚本化调用，运行时零 Python 依赖。

| 亮色模式 | 暗色模式 |
| --- | --- |
| ![Snap2Excel-PP 图形界面（亮色）](assets/screenshot-light.png) | ![Snap2Excel-PP 图形界面（暗色）](assets/screenshot-dark.png) |

> 截图输入为 43 行 × 15 列的广西区域销售明细表；右侧逐单元格还原了合并表头、区域分组与全部数据行（Golden Test 中的 `测试图.png`）。

## 下载与快速上手

- **官网下载（推荐，含 Cloudflare 中转加速与 SHA-256 校验）**：[https://snap2excel-pp.pages.dev/](https://snap2excel-pp.pages.dev/)
- **GitHub Releases 直连**：[最新版本发布页](https://github.com/x500x/Snap2Excel-PP/releases/latest)

| 发布包 | 大小 | 内容 |
| --- | ---: | --- |
| `Snap2Excel-PP-win64.zip` | 108.7 MB | **小体积主包**：GUI（双模，支持 `--image` 脚本化调用）、全部推理运行时、CPU + Vulkan 后端 |
| `Snap2Excel-PP-cuda-vlm.zip` | 755.8 MB | **CUDA VLM 加速包**：解压到程序目录，为 MinerU Standard / Advanced 提供 CUDA 后端 |
| `Snap2Excel-PP-cuda-ocr.zip` | 约 1.7 GB | **CUDA OCR 加速包**：GPU 版 Paddle Inference + CUDA 11.8 / cuDNN 8.9，解压到程序目录 |
| `Snap2Excel-PP-win64-cuda-full.7z` | 约 1.3 GB | **完整 CUDA 包（7z）**：主包 + VLM GPU + OCR GPU，解压即用 |

**3 步开始使用（无需编译、无需安装 Python 或 VC++ 运行库）：**

1. 将 `Snap2Excel-PP-win64.zip` **完整解压**到本地英文路径，双击 `Snap2Excel-PP.exe` 运行。
2. 拖入图片 / PDF、按 `Ctrl+V` 粘贴截图，或在任意程序中按全局快捷键 `Ctrl+Win+V` 直接识别剪贴板图片。
3. 点击 **开始识别**（`F5`），完成后选择 **导出 XLSX**、**写入 WPS** 或 **复制表格 (TSV)**。

> **CUDA 加速包**：`cuda-vlm` 提供 VLM 的 CUDA 后端；`cuda-ocr` 提供 GPU 版 Paddle Inference（PP-OCR / 表格模型）与 CUDA 11.8 / cuDNN 8.9 运行时；`win64-cuda-full` 是三者合一的完整包。加速包都只匹配同一版本的主包，主包升级后需重新解压对应版本。没有 NVIDIA GPU 时，主包会自动使用 CPU / Vulkan。
>
> **首次使用说明**：程序自带全部运行时 DLL，首次点击「开始识别」时会按需自动下载当前所选模型（支持断点续传与 SHA-256 校验），下载完成后即可完全离线使用。
>
> **系统要求**：Windows 10 1803+ / Windows 11 x64，本地识别需 CPU 支持 **AVX** 指令集；VLM 模式（Standard / Advanced）支持 CPU 与 GPU（CUDA / Vulkan）。企业环境白名单、MotW 解除锁定与全部 DLL 细节见 [排障与系统要求](guides/troubleshooting.md)。需要卸载时双击程序目录内的 `uninstall.bat` 即可。

## PDF 文档工作流

![PDF 文档识别：多页预览、页码范围、文本层与跨页合并](assets/pdf-workflow.png)

上图为一份 **3 页、带打开密码的网银电子回单 PDF**：中间支持翻页预览（底部 `1 / 3` 胶囊与页码跳转）、页码范围、仅当前页、文本层、跨页合并与去页眉脚开关；右侧一次性合并三页得到 52 行 × 7 列流水表（表头与页码页脚自动去重）。电子版 PDF 在自研 / MinerU Standard 下直接提取原生文本层，3 页合计约 **0.1 秒**；扫描件或 MinerU v4.4.1 基础版 / Advanced 自动回退到高 DPI 渲染 + OCR / VLM。

## 核心特性

### 实测速度（原生 C++，零 Python 开销）

| 场景 | 实测耗时（CPU，默认 MinerU v4.4.1） |
| --- | --- |
| 单张小截图（端到端，含首次模型加载） | 约 8 s |
| 单张 43 行 × 15 列密集表（端到端，含首次加载） | 约 25 s |
| 批量 4 张小截图（模型常驻，首张 / 之后每张） | 约 4.6 s / 3.7–5.8 s（合计 18.8 s） |
| 自研算法：小截图 / 43 行 × 15 列密集表 | 约 12.5 s / 30.8 s |
| 电子版 PDF 文本层（3 页，含跨页合并） | 约 0.1 s |
| MinerU Standard / Advanced（VLM） | 取决于 CPU / GPU 与页面复杂度 |

### 四档识别算法

| 算法 | 默认 | 适用场景 | 说明 |
| --- | --- | --- | --- |
| **MinerU v4.4.1**（`mineru`） | ✅ | 常规截图、密集有线表 | MinerU PP-OCR 表格流水线 C++ 移植：`SLANet_plus` TableMatch + 有线表 TableRecover + 跨格文本切分，不依赖 VLM |
| **自研流水线**（`self`） |  | Golden Test 基线、需与 PaddleX 逐格对齐 | PP-OCRv6 + `SLANet_plus` + RT-DETR 单元格检测 + CV 网格重建；当前 Golden Test **8/8、0 mismatched cell(s)** |
| **MinerU Standard**（`standard`） |  | 电子版 PDF + 复杂图片 / 扫描件 | 电子版 PDF 优先原生文本层；图片与扫描件回退到 MinerU2.5-Pro-1.2B VLM（CPU / GPU） |
| **MinerU Advanced**（`advanced`） |  | 复杂版式、VLM 全量推理 | 所有图片与 PDF 页面均交给 MinerU2.5-Pro VLM 端到端识别 |

### 完整能力与已知边界

| 环节 | 能力 |
| --- | --- |
| **输入** | 拖拽、打开文件、`Ctrl+V`、全局快捷键 `Ctrl+Win+V`；支持 PNG / JPG / BMP / WebP / TIFF / HEIC（自动应用 EXIF 方向）与多页 / 加密 PDF（跨页合并、去重表头与页脚）。 |
| **导出** | 导出 XLSX（支持 `--styled` 数值与样式）、一键写入 WPS、复制 TSV / 带合并信息的 HTML 表格；结果表支持单格选中复制与多表切换。 |
| **界面** | 原生 Win32 + Direct2D + DirectComposition（Win11 Mica / Acrylic，Win10 自动回退）；亮/暗色跟随系统、每显示器 DPI 缩放、分阶段进度卡片、系统托盘与单实例；可选 OCR 推理设备（自动 / CUDA / CPU）与 VLM 设备（自动 / GPU / CPU）。 |
| **自动化** | 发布包只带双模 `Snap2Excel-PP.exe`（支持 `--image --run --export` 脚本化调用）；源码构建仍可生成独立 `Snap2Excel-PP-cli.exe`，用于单张、多张、清单批量与完整参数。 |
| **部署与云端** | 默认离线；可选百度 AI Studio PP-OCRv6/v5 与腾讯云表格识别 V1/V2/V3；模型与软件本体均支持自动更新、GitHub 镜像测速与断点续传。 |
| **已知限制** | 密集截图上 `PP-OCRv6_small_rec` 仍可能出现个别单字误识；浅色水印压住竖线时可能产生碎片；扫描件 PDF 若红色业务章**不透明压住**文字导致笔画丢失，OCR 无法逐字恢复。 |

## 合并单元格识别效果

![合并单元格识别效果：截图 → 可编辑 XLSX](assets/merged-cells-demo.png)

上图上半部分为输入截图，下半部分为导出 XLSX 在 Excel 中的实际渲染预览（蓝色为合并区域），11 行 × 7 列共 11 处合并（跨列标题、双层表头、区域分组、合计行）全部准确还原，列宽与行高按结构模型几何自动写入。结构模型与单元格检测不一致时的兜底修正机制见 [构建与技术实现](guides/building-and-internals.md)。

## 详细文档

| 文档 | 内容 |
| --- | --- |
| [使用指南与命令行参数](guides/usage.md) | 模型自动下载与软件更新、GUI / PDF 详细操作、快捷键自定义、CLI 全部参数与卸载说明 |
| [云端识别配置](guides/cloud-ocr.md) | 百度 AI Studio（PP-OCRv6 / PP-OCRv5）与腾讯云表格识别（V1 / V2 / V3）配置、限频与注意事项 |
| [系统要求与常见报错排查](guides/troubleshooting.md) | 完整运行时 DLL 与硬件要求、企业版白名单 / MotW 处理、图片解码与全部错误对照表 |
| [从源码构建与技术实现](guides/building-and-internals.md) | 依赖与 MSVC / CMake 编译、项目目录结构、Golden Test 验收规范及 20 条 C++/Python 对齐技术备注 |
| [官网与下载中转部署](docs/DEPLOY.md) | `docs/` 静态官网与 Cloudflare Pages `/releases/*` 中转服务的构建与部署说明 |

## 许可证

本项目采用 [MinerU Open Source License](LICENSE)（Apache License 2.0 + MinerU 附加条款）开源许可。第三方组件的版权与许可声明见 [NOTICE](NOTICE)。
