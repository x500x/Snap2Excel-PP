## Snap2Excel-PP v1.2.0

本次更新聚焦 **多算法、PDF 文档与 GPU 加速**：默认切换到 MinerU v4.4.1，新增 MinerU2.5-Pro VLM（Standard / Advanced）、完整的 PDF 多页预览与跨页合并工作流、OCR 推理设备选择，以及可选的 CUDA 加速包。Golden 语料 **8/8、0 mismatched cell(s)**。

### 发布包

| 资产 | 大小 | 说明 |
| --- | ---: | --- |
| `Snap2Excel-PP-win64.zip` | 108.7 MB | 小体积主包：GUI（双模，支持 `--image` 脚本化调用）+ 全部推理运行时，CPU + Vulkan 后端 |
| `Snap2Excel-PP-cuda-vlm.zip` | 755.8 MB | CUDA VLM 加速包：解压到程序目录，为 MinerU Standard / Advanced 提供 CUDA 后端 |
| `Snap2Excel-PP-cuda-ocr.zip` | 约 1.7 GB | CUDA OCR 加速包：GPU 版 Paddle Inference + CUDA 11.8 / cuDNN 8.9 |
| `Snap2Excel-PP-win64-cuda-full.zip` | 约 2.4 GB | 完整 CUDA 包：主包 + VLM GPU + OCR GPU，解压即用（超过 2 GB 时提供 `.7z`） |

> 从 1.2.0 起发布包**不再附带独立的 `Snap2Excel-PP-cli.exe`**。日常使用与单张脚本化调用请使用 `Snap2Excel-PP.exe`；需要批量 / 清单 CLI 时请从源码构建。

### 新增

- **MinerU v4.4.1 成为默认算法**：PP-OCR + `SLANet_plus` TableMatch + 有线表 TableRecover 的 C++ 移植，密集有线表更快。
- **MinerU2.5-Pro VLM**：Standard（电子 PDF 文本层 + 复杂图片回退 VLM）与 Advanced（VLM 全量）两种模式；支持 CPU 与 GPU（Vulkan / CUDA），模型首次使用时自动下载（Q8_0 约 1.2 GB）。
- **PDF 文档工作流**：多页预览、页码跳转、页码范围、仅当前页、文本层、跨页合并、去页眉脚；电子版 PDF 直接提取原生文本层，扫描件回退高 DPI 渲染 + OCR。
- **OCR 推理设备**：GUI 与 CLI 新增 `Auto / GPU / CPU`（`--ocr-device` / `--ocr-gpu-id`）。小体积主包内置 CPU 版 Paddle Inference；OCR GPU 通过 `Snap2Excel-PP-cuda-ocr.zip`（GPU 版 Paddle + CUDA 11.8 / cuDNN 8.9）启用。
- **CUDA 加速包**：`cuda-vlm` 为 VLM 提供 `ggml-cuda` / cuBLAS / cuDART 后端；`cuda-ocr` 提供 GPU 版 Paddle 与 CUDA/cuDNN 运行时；`win64-cuda-full` 为三者合一的完整包。
- **界面与设置**：识别配置新增算法与 OCR 设备选择；设置页覆盖识别与导出、图像增强、PDF 文档、快捷键、常规五类。

### 修复与改进

- 高分辨率扫描的文本检测、跨列线文本框切分与有线表网格重建继续对齐 PaddleX / PaddleOCR。
- 跨页合并去重表头、过滤页码 / 打印时间页脚，结构不兼容的表格保留为独立工作表。
- CUDA 版 Paddle 运行时探测改为动态加载 `nvcuda.dll`，CPU 版发布包无需 CUDA SDK。
- 运行时 DLL 预检对非 MKL / GPU 版 Paddle 放宽，缺失时给出明确提示。

### 已知限制

- 本地识别仍需 CPU 支持 **AVX**；虚拟机 / 云桌面需开启 AVX 与 XSAVE 透传。
- 扫描件 PDF 若红色业务章**不透明压住**文字，底层笔画已丢失，OCR 无法逐字恢复。
- CUDA OCR 包仅支持 NVIDIA GPU（CUDA 11.8 / cuDNN 8.9），不含 TensorRT。
- 主包升级若涉及 llama.cpp 或 Paddle 版本变化，CUDA 用户需重新解压对应版本的 CUDA 加速包。

### 升级说明

- 1.1.x 用户可通过软件内自动更新升级到 1.2.0；更新包为主包（108.7 MB）。
- 需要 CUDA 加速的用户，在升级后重新下载并解压对应的 `Snap2Excel-PP-cuda-vlm.zip` / `Snap2Excel-PP-cuda-ocr.zip`，或直接使用 `Snap2Excel-PP-win64-cuda-full.zip`。
- 首次使用 MinerU Standard / Advanced 时会下载约 1.2 GB 的 VLM 权重。
