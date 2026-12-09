# Snap2Excel-PP

![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6) ![C++](https://img.shields.io/badge/C%2B%2B-Win32%20%2F%20Direct2D-00599C) ![Paddle Inference](https://img.shields.io/badge/Paddle%20Inference-3.2.2%20FP32-2932E1) ![OpenCV](https://img.shields.io/badge/OpenCV-5.0.0-5C3EE8) ![License](https://img.shields.io/badge/License-AGPL%20v3-blue)

**Snap2Excel-PP** 是一款默认完全离线的 Windows 表格识别工具：把截图、照片、剪贴板或多页 PDF 里的表格，直接变成可编辑的 Excel。内置四档识别算法——默认的 **MinerU v4.4.1 C++ 移植**（PP-OCR + SLANet_plus TableMatch + 有线表结构重建）、与 PaddleX / PaddleOCR 逐单元格对齐的**自研流水线**，以及基于 **MinerU2.5-Pro-1.2B 视觉语言模型（VLM）** 的 Standard / Advanced 混合与全量模式。底层使用 Paddle Inference C++ 推理，**逐单元格**还原文字、合并单元格、列宽与行高；提供原生 Win32 + Direct2D 图形界面与命令行工具，运行时零 Python 依赖。

| 亮色模式 | 暗色模式 |
| --- | --- |
| ![Snap2Excel-PP 图形界面（亮色）](assets/screenshot-light.png) | ![Snap2Excel-PP 图形界面（暗色）](assets/screenshot-dark.png) |

> 截图中的输入是一张 43 行 × 15 列的广西区域销售明细表；右侧结果表逐单元格还原了合并表头、区域分组与全部数据行（即 Golden Test 中的 `测试图.png`）。

## PDF 文档工作流

![PDF 文档识别：多页预览、页码范围、文本层与跨页合并](assets/pdf-workflow.png)

上图打开的是一份 **3 页、带打开密码的网银电子回单 PDF**：中间是可翻页的 PDF 预览（底部 `1 / 3` 胶囊与页码跳转），预览栏提供页码范围、仅当前页、文本层、跨页合并、去页眉脚等开关；右侧是一次性合并三页后得到的 52 行 × 7 列流水表（表头与页码页脚已去重）。电子版 PDF 在自研 / MinerU Standard 算法下直接读取原生文本层（截图为自研算法），3 页合计约 0.1 秒；扫描件或 MinerU 基础版 / Advanced 会自动回退到高 DPI 渲染 + OCR / VLM。

![PDF 文档设置](assets/pdf-settings.png)

「设置 → PDF 文档」可统一配置文本层优先、自动跨页合并、页眉页脚过滤与扫描件渲染分辨率（150 / 200 / 300 DPI）。

## 快 · 准 · 全 · 美观

### 快：原生 C++，识别链路没有 Python 开销

- **单张小截图约 8 秒**：默认 MinerU v4.4.1 算法、CPU 推理、端到端（含首次模型加载）；43 行 × 15 列密集表约 25 秒。切到自研算法时同一台机器约 12.5 秒 / 30.8 秒。
- **批量只加载一次模型**：一次传入多张图片时，模型常驻内存，首次加载后每张省去约 5 秒加载开销；本机实测 4 张小截图共约 18.8 秒（首张约 4.6 秒，之后每张 3.7–5.8 秒）。
- **电子版 PDF 几乎瞬时**：直接读取 PDF 原生文本层，不跑任何模型；3 页银行流水合并约 0.1 秒。扫描件才回退到渲染 + OCR。
- **全局快捷键直达**：任意程序中按 `Ctrl+Win+V`，读取剪贴板最新图片，识别完成后自动把表格复制到剪贴板，直接在 Excel / WPS 里 `Ctrl+V`。
- **默认离线**：推理运行时与解码器随包分发，模型首次使用时按需下载（也可离线预下载）；识别过程不依赖 Python、不依赖网络，也不需要安装 Visual C++ 运行库。

| 场景 | 实测耗时（CPU，默认 MinerU v4.4.1） |
| --- | --- |
| 单张小截图（端到端，含首次模型加载） | 约 8 s |
| 单张 43 行 × 15 列密集表（端到端，含首次加载） | 约 25 s |
| 批量 4 张小截图（模型常驻，首张 / 之后每张） | 约 4.6 s / 3.7–5.8 s（合计 18.8 s） |
| 自研算法：小截图 / 43 行 × 15 列密集表 | 约 12.5 s / 30.8 s |
| 电子版 PDF 文本层（3 页，含跨页合并） | 约 0.1 s |
| MinerU Standard / Advanced（VLM） | 取决于 CPU / GPU 与页面复杂度 |

### 准：与 PaddleX / PaddleOCR 逐单元格对齐

- **同版本推理与图像处理**：Paddle Inference 3.2.2（FP32，无 ONNX 转换、无量化）+ OpenCV 5.0.0，保证轮廓、`minAreaRect`、`unclip` 等数值与 Python 端一致。
- **逐行对齐前后处理**：以 `paddlex 3.8.0` 的 `TableRecognitionPipelineV2` 为基准实现，包含文本检测、CTC 识别、表格结构、单元格检测与文本匹配。
- **Golden Test 不是抽样**：`verify/` 语料逐单元格比对，当前 **8/8 图片、0 mismatched cell(s)**，覆盖普通截图、合并单元格、26 行 × 13 列考评表、43 行 × 15 列密集表，以及加密网银电子回单（3 页合并为 52 行 × 7 列）和单页电子流水（13 行 × 6 列）。任一格文字、合并区域或行列结构变化都会被判为回归。
- **Golden Test 固定自研算法**：参考结果由自研流水线生成，`tools\verify_golden.py` 会显式传入 `--algorithm self`，因此该对比覆盖自研算法的逐格一致性；MinerU 与 VLM 算法单独验收。
- **合并与网格异常有兜底**：结构模型漏判 `rowspan`、检测框误合并相邻行、检测框多出一行时，会按检测框与结构 token 的几何关系重建网格，而不是把错误直接写进 Excel。

```text
skip (not strict): verify/bank_statement_complex_terminal_scan_2p.pdf — 扫描件无文本层且红章压字…
== bank_statement_complex_online_6m_encrypted.pdf
52 rows x 7 cols, 0 mismatched cell(s)
== bank_statement_simple_online_1p.pdf
13 rows x 6 cols, 0 mismatched cell(s)
== Clipboard_20261206_145958.png
6 rows x 4 cols, 0 mismatched cell(s)
== Clipboard_20261206_150103.png
11 rows x 4 cols, 0 mismatched cell(s)
== Clipboard_20261206_155229.png
12 rows x 8 cols, 0 mismatched cell(s)
== Clipboard_20261206_204203.png
12 rows x 6 cols, 0 mismatched cell(s)
== 四个一体化_考评表.png
26 rows x 13 cols, 0 mismatched cell(s)
== 测试图.png
43 rows x 15 cols, 0 mismatched cell(s)
8/8 image(s) match, 0 failed
```

### 全：从截图到可编辑表格的完整链路

| 环节 | 能力 |
| --- | --- |
| **输入** | 拖拽、打开文件、`Ctrl+V` 粘贴截图、全局快捷键读取剪贴板；支持 PNG / JPG / BMP / WebP / TIFF / HEIC（需系统已安装解码器，自动应用 EXIF 方向）以及 **多页 PDF（含加密银行流水、网银导出电子版与线下自助终端打印扫描件）**。PDF 预览支持翻页、页码跳转与页码范围；识别时自动逐页处理、合并跨页表格、去除重复表头与页码页脚。 |
| **识别** | 四档算法：**MinerU v4.4.1（默认）**、**自研流水线**、**MinerU Standard（VLM 混合）**、**MinerU Advanced（VLM 全量）**。自研与 MinerU 基础版走本地 PP-OCR 文本检测/识别、`SLANet_plus` 表格结构、RT-DETR 单元格检测，并按原图网格线重建超宽 / 密集有线表；VLM 模式用 MinerU2.5-Pro-1.2B 直接输出 OTSL / HTML 表格，支持 CPU 与 GPU（CUDA / Vulkan）。 |
| **已知限制** | 密集截图上 `PP-OCRv6_small_rec` 仍可能单字误识（例如「那坡县」→「邢坡县」）；结构识别与网格重建不受影响。高分辨率长页上，紧贴列线的相邻列文字会被文本检测连成一个框，现按实际画出的竖线切开后分别识别；但浅色水印（如「第1页」）压线时仍可能被切成碎片进入邻格。扫描件 PDF 上若红色业务章**不透明地压住**交易文字，底层笔画已丢失，OCR 无法逐字恢复（`verify/` 中保留为人工样例，不参与严格逐格比对）。 |
| **导出** | 导出 XLSX、一键写入 WPS、复制表格（TSV）、复制带合并信息的 HTML 表格；结果表可直接选中单元格复制。多表 / 多页结果可切换预览并全部导出。 |
| **自动化** | CLI 支持单张、多张与路径清单批量识别；`--out-dir` 批量落盘；单张失败不中断整批；有失败时退出码为 `1`。算法、VLM 设备、PDF 参数与图像增强均可通过命令行指定。 |
| **部署** | 默认离线；可选云端 PP-OCRv6 / PP-OCRv5 与腾讯云表格识别；Paddle 模型与 MinerU VLM GGUF 按需自动下载、断点续传、SHA-256 校验；软件自动更新；系统托盘、单实例、卸载脚本。 |

### 美观：原生 Fluent 界面，不套浏览器

- **Win32 + Direct2D + DirectComposition**：Windows 11 上启用 Mica / Acrylic 材质背景，Windows 10 自动回退为不透明背景；自绘标题栏、圆角卡片与控件。
- **亮色 / 暗色跟随系统**：也可手动切换；支持每显示器 DPI 缩放、窗口置顶。
- **分阶段进度卡片**：模型加载、图片解码、表格分类、文本检测、文本识别、结构识别等阶段分别展示，不再是一个无反馈的等待条。
- **图片 / PDF 预览**：适应窗口、1:1 原始尺寸、放大 / 缩小；PDF 支持翻页、页码跳转与底部页码胶囊。结果表格支持滚动、单元格选中、双击复制、`Shift+滚轮` 横向滚动。
- **PDF 专用工具栏**：预览栏直接调整页码范围、仅当前页、文本层、跨页合并与去页眉脚；加密 PDF 使用与应用同主题的内嵌密码框。
- **五类设置页**：识别与导出、图像增强、PDF 文档、快捷键、常规，统一 Fluent 卡片与分段控件。
- **桌面级细节**：系统托盘、单实例唤醒、快捷键自定义、关闭时选择最小化到托盘或完全退出。

## 合并单元格识别效果

![合并单元格识别效果：截图 → 可编辑 XLSX](assets/merged-cells-demo.png)

上图上半部分是输入截图，下半部分是导出的 XLSX 在 Excel 视图下的实际单元格与合并区域渲染预览（蓝色为合并区域）。这张表覆盖了常见的合并形态：

- **标题跨列**：`区域销售统计表·合并单元格示例` 跨 5 列。
- **双层表头**：`一月` / `二月` 各跨 2 列；`区域` / `门店` / `销售额合计` 各跨 2 行。
- **区域分组**：`华东区域` / `华南区域` 各跨 3 行。
- **合计行**：`合计` 跨 2 列，其余金额落在各自列。
- **结果**：11 行 × 7 列，11 处合并区域全部还原；列宽 / 行高按结构模型给出的单元格几何写入。

### 为什么合并单元格能还原

`rowspan` / `colspan` 取自结构模型的 `pred_html`；列宽 / 行高不直接使用 `pred_html`（匹配不到 OCR 文本的单元格会被整格丢弃，导致下标错位），而是遍历结构模型 token 流，按每个 `<td` 与 `bbox` 的一一对应关系统计边界坐标。结构模型与单元格检测不一致时，走以下修正：

| 异常 | 修正方式 |
| --- | --- |
| 结构模型漏判 `rowspan`，某行少一列、后续单元格左移 | 行列数仍取自 token；把单元格检测框的边吸附到恰好这么多条网格线，由每个框覆盖的行列范围恢复 `rowspan` / `colspan`。 |
| RT-DETR 把上下相邻两格检测成一个跨行框 | token 结构规整且每格为 1×1 时，若某个检测框与两个以上网格格大半重叠，判定为误合并，改用结构模型 bbox 重建网格。 |
| RT-DETR 在表格范围外多检出一行 | token 各行等宽时，按行中心 y 过滤到结构 bbox 纵向范围内，使检测行与 token 行一一对应，避免整行文字被挤进上一行。 |

## 系统要求

Windows 10 1803+ / Windows 11 x64。程序**自带全部运行时依赖**（`paddle_inference.dll`、`phi.dll`、`mkldnn.dll`、`common.dll`、`mklml.dll`、`libiomp5md.dll`、`vcomp140.dll`、`pdfium.dll`，以及 VLM 用的 `llama.dll` / `mtmd.dll` / `ggml*.dll` / `libomp.dll` 与 `llama\` 后端目录），解压即用，**无需安装 Visual C++ 运行库**。其中 `vcomp140.dll` 是 `mkldnn.dll` 依赖的 OpenMP 运行时，随包分发可避免系统运行库缺失或版本不符时启动失败（`0xc0000142`，`STATUS_DLL_INIT_FAILED`）。

**硬件要求（本地识别）**：CPU 必须支持 **AVX 指令集**（2011 年后的 Intel / AMD 处理器基本都支持）。在虚拟机 / 云桌面 / 远程桌面上运行时，需要在宿主机或虚拟化平台**开启 AVX（及 XSAVE）透传**，否则本地推理引擎无法加载。仅使用腾讯云识别图片时不需要 AVX，也不需要本机推理 DLL；识别 PDF 仍需 `pdfium.dll` 在本地渲染页面。

**VLM 硬件要求（MinerU Standard / Advanced）**：CPU 模式同样要求 AVX；GPU 加速可选，支持 Vulkan 与 CUDA，显存不足或驱动不支持时自动回退 CPU。VLM 权重（Q8_0 约 1.2 GB）首次使用时下载，CPU 推理建议至少 8 GB 可用内存。

**企业版注意事项**：

- 请先把整个 zip **完整解压**到本地英文路径（不要从压缩包预览窗口直接双击运行，也不要只复制 exe）。
- 若 zip 来自浏览器下载，解压前右键 zip → 属性 → 勾选**解除锁定**；或解压后对目录执行 `Get-ChildItem -Recurse | Unblock-File`（清除 MotW 下载锁定）。
- 若开启了 **Exploit Protection（CIG / ACG）**、AppLocker / WDAC，或安装了企业杀毒 / EDR，请把程序目录加入信任白名单，否则未签名的推理 DLL 可能被拦截。
- 本地推理组件被拦截或缺失时，程序**仍可正常打开**（`paddle_inference.dll` 为延迟加载），点击「开始识别」会在信息条显示具体原因（缺哪个 DLL、是否缺 AVX、是否被策略拦截），此时可改用腾讯云识别。

## 快速开始

### 1. 准备模型

**图形界面无需手动准备模型**：首次点击「开始识别」时，按 `resources/models.json` **按需下载**——只取当前下拉所选的表格结构 / 检测 / 识别模型，以及必需的表格分类模型；单元格检测模型要等图片分类出「有线 / 无线」后，**只下载实际用到的那一个**。每个包都校验文件大小与 SHA-256 后解包到可执行文件同级目录的 `models\<id>\`，界面顶部显示进度。下载失败会提示网络问题。

**MinerU VLM 模型按需下载**：选择 MinerU Standard / Advanced 时，只有真正走到 VLM 推理才会下载 `MinerU2.5-Pro-1.2B` 的 GGUF 解码器与视觉投影（Q8_0 合计约 1.2 GB；优先 ModelScope，其次 HF-Mirror / Hugging Face），同样校验大小与 SHA-256 后解包到 `models\MinerU2.5-Pro-1.2B\`。电子版 PDF 走文本层的路径不会触发这次下载。llama.cpp 运行时（`llama.dll` / `mtmd.dll` / `ggml*.dll` / `libomp.dll` 与 `llama\` 后端目录）由源码构建复制到程序目录，发布包需一并包含。

如需离线、批量预下载，或给 CLI 使用，可运行：

```bat
rem Paddle 本地模型（自研 / MinerU 基础版共用）
python tools\fetch_models.py

rem llama.cpp 运行时 + MinerU2.5-Pro GGUF 权重（Standard / Advanced 需要）
python tools\fetch_llama.py --backend vulkan --download-model
```

> CLI 默认也会按需自动下载缺失模型；离线或严格受控环境可传 `--no-auto-download` 关闭。

**识别配置与自动更新**：下拉框选项与 OCR 来源由 `resources/config.json` 定义，模型清单（下载地址 / 大小 / SHA-256）由 `resources/models.json` 定义；两者构建时内嵌进 exe 作为默认值。每次启动时 GUI 会在后台静默检查本仓库 GitHub **最新 Release** 中的 `config.json` / `models.json`（仅版本号更高才下载），保存到 exe 同目录，**下次启动生效**；网络失败不影响使用。

**软件本体自动更新**：当前应用版本 **1.1.6**（见 exe 文件属性 / 窗口标题）。启动时还会检查最新 Release 的 `update.json`（文件名可在 `config.json` 的 `github.software.manifest` 中修改），格式为：

```json
{ "version": "1.1.6", "zip": "Snap2Excel-PP-win64.zip", "sha256": "<zip 的 sha256>" }
```

若 `version` 高于当前版本，则下载该 zip、校验 SHA-256、解包到 `update\staging\`；**正常退出时**由自动生成的小脚本把 exe / dll 覆盖到程序目录，下次启动即为新版本（不中断当前使用，也无需手动替换运行中的 exe）。

**更新提醒**：发现新版本并暂存后会立即提示；之后只要窗口在托盘里，每次最小化到托盘（每次会话首次）会弹出「新版本 X 已就绪」的气泡，托盘右键菜单也会把该条显示为「新版本 X 已就绪（退出后更新）」。窗口正常显示时不再弹气泡通知，只在窗口内顶部的信息条提示。

**GitHub 镜像加速**：更新清单、配置清单与更新 zip 都从 GitHub 下载。直连不通或过慢时，程序会自动使用一组公共 GitHub 加速镜像（节点列表收录自 `sheep-programmer/mobilegh` 与 `Ray-lea/Argus`），并用**目标文件本身的分片**同时测速：每个镜像先下载一小段真实文件，选出最快的一个，再由它用多连接分段下载剩余部分；某个镜像中途失败会自动换下一个。清单属于可信输入：直连 GitHub 与镜像同时尝试，直连副本可直接采用；镜像副本只有在**两个独立镜像内容完全一致**时才采用，避免单个第三方镜像篡改更新地址或哈希；更新 zip 仍以清单中的 SHA-256 校验。

**断点续传**：模型包与更新 zip 的下载都支持中断续传——网络中断、取消或关闭程序后，已下载的部分会保留在磁盘上，下次（包括重启后）从断点继续。续传使用 HTTP `Range` 请求；若服务器不支持（返回 200 而非 206），会自动丢弃残缺文件从头下载。更新 zip 的分段下载把已完成分片保存在 `<文件名>.partNNN`，并用 `<文件名>.parts` 记录总大小与分片大小；全部完成后才合并为最终文件。续传后仍会做完整的大小与 SHA-256 校验，校验不通过则删除并从头重下一次。

### 2. 使用图形界面（GUI）

```bat
build\Snap2Excel-PP.exe --models models
```

> 未指定 `--models` 时，程序会依次查找可执行文件同级目录的 `models\` 以及上一级目录的 `models\`（即仓库根目录）。

**基本操作：**

1. 点击 **打开文件**、**粘贴截图**（`Ctrl+V`），或直接将图片 / PDF 拖入中间预览区。
2. 在左侧「识别配置」中选择 **识别算法**（默认 MinerU v4.4.1；Standard / Advanced 会额外显示 **VLM 推理设备**），并按需调整文本来源与模型组合（可随时点击 **恢复推荐方案** 重置为默认配置）。
3. 点击 **开始识别**，结果表格将实时显示在右侧区域。
4. 点击 **导出 XLSX**、**写入 WPS** 或 **复制表格 (TSV)** 获取结果。

**PDF 文档操作：**

1. 打开或拖入 PDF 后，中间预览区显示 **PDF 预览**，标题栏标注是否加密、总页数与当前缩放。
2. 翻页：点击底部 `‹ 1 / 3 ›` 胶囊的左右箭头，或按 `PageUp` / `PageDown`、`Shift+滚轮`；点击页码按钮可输入页码直接跳转。
3. 预览栏（预览卡片顶部）可直接设置：
   - **页码**：1-based 页码范围，如 `1-3,5`、`2-`；留空识别全部页面；
   - **仅当前页**：一键把范围设为当前预览页，再次点击恢复全部；
   - **文本层**：电子版 PDF 优先提取原生文本层（自研 / MinerU Standard 生效）；关闭则强制渲染后 OCR；
   - **跨页合并**：自动拼接连续页面上的同结构表格并去除重复表头；
   - **去页眉脚**：合并时过滤页码、打印时间等页眉页脚噪点行。
4. 加密 PDF 会弹出与应用同主题的密码框；密码只用于本次打开，不写入磁盘。
5. 更多默认项在 **设置 → PDF 文档** 中配置：文本层优先、自动跨页合并、页眉页脚过滤、扫描件渲染分辨率（150 / 200 / 300 DPI）。

> **后台快速识别**：在任意程序中按 `Ctrl+Win+V`（全局快捷键），程序会读取剪贴板里最新的图片。开启设置中的 **后台识别后自动复制 (TSV)** 时，识别完成后自动把表格复制到剪贴板并弹出托盘通知，直接在 Excel / WPS 中 `Ctrl+V` 即可；关闭该选项（默认）则改为弹出导出选项窗口。窗口最小化到托盘时同样有效。
>
> **两个自动复制开关互不影响**：左侧栏的 **识别后自动复制 TSV** 只作用于窗口内发起的识别（点开始识别、导入后自动识别）；设置页的 **后台识别后自动复制 (TSV)** 只作用于全局快捷键与托盘发起的识别。两者各自独立保存。
>
> **通知时机**：托盘气泡通知只在窗口隐藏于托盘时出现；窗口正在显示时，同样的信息只出现在窗口内的信息条里，不会另外弹出气泡。
>
> **关闭窗口**：点击窗口右上角关闭按钮（或按 `Alt+F4`）会弹出确认框，可选择 **最小化到托盘**（后台继续运行）或 **完全退出**。托盘图标单击可恢复窗口，右键菜单提供「显示主窗口 / 识别剪贴板图片 / 检查更新 / 完全退出」。
>
> **单实例**：程序同一时间只运行一个实例。重复双击 `Snap2Excel-PP.exe`（包括已最小化到托盘或最小化到任务栏时）不会新开进程，而是把已运行的窗口唤到前台。脚本化调用（带 `--image`）不受此限制，可与界面同时运行。

**标题栏按钮（右上角）：**

| 按钮 | 作用 |
| --- | --- |
| 📌 置顶 | 切换窗口置顶（Always on Top），按钮点亮表示已置顶 |
| ☀ / 🌙 主题 | 在亮色与暗色主题间切换；默认跟随系统主题，手动切换后不再跟随 |
| ⚙ 设置 | 打开设置（识别与导出 / 图像增强 / PDF 文档 / 快捷键 / 常规五页）：可配置自动复制、图像增强默认项、PDF 选项、全局与应用内快捷键、主题与更新（也可从托盘右键菜单进入快捷键页） |
| ⟳ 检查更新 | 立即检查 GitHub 最新 Release |
| ⓘ 关于 | 打开项目的 GitHub 仓库页面 |

**常用快捷键：**

| 默认快捷键 | 作用 |
| --- | --- |
| `Ctrl+O` | 打开文件（图片 / PDF） |
| `Ctrl+V` | 粘贴剪贴板截图（未聚焦输入框时） |
| `F5` | 开始识别 |
| `Esc` | 取消识别 / 关闭下拉框 / 取消选中单元格 |
| `Ctrl+S` | 导出 XLSX |
| `Ctrl+C` | 复制选中单元格；未选中时复制整张表格 (TSV) |
| `Ctrl+T` | 聚焦云端 Token 输入框 |
| `Ctrl+Win+V` | **全局**：识别剪贴板最新图片；开启「后台识别后自动复制」时完成后自动复制表格到剪贴板，否则弹出导出选项（任意程序可用，含托盘后台运行） |

> 以上所有快捷键均可在标题栏 **⚙ 设置**（或托盘右键菜单「快捷键设置…」）中修改：点击输入框后按下新组合键即可生效，留空（按 `Backspace`/`Delete` 或点击输入框右侧 `×`）即关闭该快捷键，无需额外开关；若与应用内其他快捷键或系统程序冲突会给出提示。配置持久保存到注册表（`HKCU\Software\PPTableOCR`），并支持一键恢复默认。

**脚本化调用（适用于自动化测试与批处理）：**

```bat
build\Snap2Excel-PP.exe --models models --image table.png --run 1 --export result.xlsx
```

指定 `--export` 后，程序将在识别完成并写出 `.xlsx` 文件后自动退出。

### 3. 使用命令行（CLI）

```bat
build\Snap2Excel-PP-cli.exe table.png --models models --out result.xlsx
```

**批量识别**：一次传入多张图片（或用 `--list` 指定路径清单），模型只加载一次，省去后续每张图片的模型加载开销（本机小截图约 5 s）：

```bat
rem 输出到 out\ 目录，文件名为 <图片名>.xlsx
build\Snap2Excel-PP-cli.exe a.png b.png c.png --models models --out-dir out

rem 路径清单：每行一张图片，支持 UTF-8 或 ANSI 编码
build\Snap2Excel-PP-cli.exe --models models --list images.txt --out-dir out

rem 不指定 --out-dir 时，每张图片的 xlsx 写在图片同目录下
build\Snap2Excel-PP-cli.exe a.png b.png --models models
```

- `--out` 只能用于单张图片；批量请用 `--out-dir`（目录不存在时会自动创建）。
- 不同目录下的同名图片不会互相覆盖，后者会写成 `<图片名>-2.xlsx`。
- 单张失败不会中断整批：错误打印到 stderr，其余图片继续识别，结束时汇总成功/失败数量，有失败时退出码为 `1`。
- 批量模式会让所有模型常驻内存（单元格检测模型同一时刻只保留一个），峰值内存比单张模式高；单张识别仍沿用逐阶段加载/释放的低内存策略。
- `--styled`：导出时把数字/百分比/金额写成真正的数值单元格，并加上细边框、表头底色与自动对齐（默认关闭，保证逐单元格文本与参考结果一致）。
- 识别算法（默认 `mineru`）：
  - `--algorithm self`：自研流水线，Golden Test 基线；
  - `--algorithm mineru`（或 `--mineru`）：MinerU v4.4.1 C++ 移植，默认；
  - `--algorithm standard`（或 `--mineru-standard`）：电子版 PDF 走文本层，其余用 MinerU2.5-Pro VLM；
  - `--algorithm advanced`（或 `--mineru-advanced`）：全部图片 / PDF 页走 VLM。
- VLM 选项（仅 Standard / Advanced 生效）：
  - `--vlm-device auto|gpu|cpu`：推理设备，默认 `auto`（优先 GPU，失败回退 CPU）；
  - `--vlm-model <gguf>` / `--vlm-mmproj <gguf>`：显式指定解码器与视觉投影权重；
  - `--vlm-gpu-layers <n>`：卸载到 GPU 的层数（默认全部）；
  - `--vlm-threads <n>`：CPU 线程数（默认使用全部物理 P 核）；
  - `--vlm-url <url>`：改用 OpenAI 兼容的远程 VLM 服务（llama-server / vLLM / LMDeploy），不加载本地权重；
  - `--llama-dir <dir>`：`llama-server.exe` / `llama-mtmd-cli.exe` 所在目录。
- `--grid-sensitivity auto|standard|adaptive|high`：网格线检测灵敏度，默认 `auto` 逐级升级。
- `--no-auto-download`：禁用缺失模型的自动下载（离线环境）。
- 图像增强（默认全部关闭，这些处理会改变识别文本；可按项单独启用，或用 `--enhance` 一键全开）：
  - `--enhance-crop`：**纯色留白裁剪**——裁掉四周占比 ≥ 8% 的纯色留白/壁纸，保留更高表格分辨率；
  - `--enhance-invert`：**深色模式反色**——检测深色背景+浅色文字截图并反色为浅色底；
  - `--enhance-deskew`：**轻微倾斜校正**——基于霍夫直线检测 0.6°~15° 小角度倾斜并自动旋转拉正；
  - `--enhance-refine`：**低置信度二次识别**——对置信度 < 0.85 的文本框扩边、锐化并三次插值放大重识别（每图最多 24 处）；
  - `--enhance-color-rules`：**彩色表格线检测**——额外检测浅蓝、浅绿等低对比度彩色边框，改善跨线拆分与网格重建；
  - `--enhance-watermark`：**水印去除**——识别前擦除覆盖在表格上的大面积半透明水印（如页脚「第 1 页」），避免水印被当成单元格文字；
  - `--enhance`：等价于同时开启以上全部 6 项增强。
- PDF 识别选项（使用内置 PDFium 加载与高 DPI 渲染；电子版 PDF 在自研 / MinerU Standard 下直接读取文本层精确重建表格，MinerU 基础版 / Advanced 与扫描件走渲染 + OCR；默认开启跨页表格合并，适合银行流水明细）：
  - `--pdf-pages <spec>`：指定 1-based 页码范围（如 `1-5,8`、`2-`，默认全部页面）；
  - `--pdf-password <pwd>`：加密 PDF 打开密码（也可通过环境变量 `SNAP2EXCEL_PDF_PASSWORD` 传入）；
  - `--pdf-dpi <72..400>`：页面渲染分辨率（默认 `200` DPI，兼顾密集流水字形清晰度与内存）；
  - `--pdf-no-merge`：关闭跨页合并，每页输出为独立工作表；
  - `--pdf-keep-noise`：跨页合并时保留页码 / 打印时间等页脚行；
  - `--pdf-force-ocr`：强制对 PDF 走「渲染成图 + OCR」（默认电子版 PDF 优先读文本层，最精确）。
  - 示例：`build\Snap2Excel-PP-cli.exe statement.pdf --models models --pdf-password 123456 --pdf-pages 1-3 --algorithm self --out statement.xlsx`
  - 提示：线下自助终端打印/扫描的带水印或轻微倾斜流水，建议配合 `--enhance-watermark --enhance-deskew --enhance-crop --styled` 使用。

### 4. 卸载

发布包内附带 `uninstall.bat`，将其与程序放在同一目录下双击运行即可卸载。它会：

- 结束正在运行的 `Snap2Excel-PP.exe` / `Snap2Excel-PP-cli.exe`；
- 删除注册表项 `HKCU\Software\PPTableOCR`（云端 Token 等用户设置）；
- 删除用户缓存 `%LOCALAPPDATA%\PPTableOCR`（如存在）；
- 删除程序所在目录（含已下载的模型与更新暂存文件）。

如需保留模型以便日后重装，可先备份程序目录下的 `models\`。

## 识别算法

| 算法 | 默认 | 适用场景 | 说明 |
| --- | --- | --- | --- |
| **MinerU v4.4.1**（`mineru`） | ✅ | 常规截图、密集有线表 | MinerU PP-OCR 表格流水线的 C++ 移植：`SLANet_plus` TableMatch + 有线表 TableRecover + 跨格文本切分；与自研算法共用本地 PP-OCR 模型，不依赖 VLM |
| **自研流水线**（`self`） |  | Golden Test 基线、需要逐格与 PaddleX 对齐 | PP-OCRv6 + `SLANet_plus` + RT-DETR 单元格检测 + CV 网格重建；参考结果由该算法生成 |
| **MinerU Standard**（`standard`） |  | 电子版 PDF + 复杂图片 / 扫描件 | 电子版 PDF 优先原生文本层；图片、扫描件与复杂表回退到 MinerU2.5-Pro-1.2B VLM（CPU / GPU） |
| **MinerU Advanced**（`advanced`） |  | 版式复杂、愿意用 VLM 全量推理 | 所有图片与 PDF 页面都交给 MinerU2.5-Pro VLM 端到端识别 |

VLM 模式通过 llama.cpp 运行，`VLM 推理设备` / `--vlm-device` 可选自动（GPU 优先、CPU 回退）、仅 GPU（CUDA / Vulkan）或仅 CPU；也可用 `--vlm-url` 指向远程 OpenAI 兼容服务，此时本机不需要 VLM 权重与 llama 运行时。

## 默认推荐模型组合（自研 / MinerU 基础版）

以下组合经过逐单元格一致性验证，为自研算法默认配置（MinerU v4.4.1 复用同一套 PP-OCR / `SLANet_plus` 模型）：

| 模块 | 模型 / 配置 |
| --- | --- |
| 表格结构识别 | `SLANet_plus` |
| 文本检测 | `PP-OCRv6_medium_det`（960 / max / thresh 0.3 / box_thresh 0.4 / unclip 1.5；长边 > 1600 px 时 1440） |
| 文本识别 | `PP-OCRv6_small_rec` |
| 表格分类 | `PP-LCNet_x1_0_table_cls` |
| 单元格检测 | `RT-DETR-L_wired/wireless_table_cell_det`（threshold 0.3，NMS IoU 0.3） |
| 文档方向 / 矫正 / 版面 | 关闭 |
| MKLDNN | 关闭 |

## 云端识别（可选）

默认完全离线。如需使用云端文本识别，可在 GUI 的 **文本来源** 中选择 `云端 PP-OCRv6` 或 `云端 PP-OCRv5`，或在 CLI 中传入 `--cloud` 参数。该模式仅将**文本检测 + 文本识别**替换为 PaddleOCR AI Studio 异步任务 API，表格结构、表格分类与单元格检测仍在本地执行。

1. 前往 [AI Studio 访问令牌](https://aistudio.baidu.com/account/accessToken) 获取 Token。
2. **GUI 配置**：切换至云端模式后，识别配置区会显示「云端 Token」输入框。粘贴后点击 **保存 Token** 或按 `Enter`（支持右侧眼睛图标切换掩码，按 `Ctrl+T` 可快速聚焦）。Token 通过 Windows DPAPI 加密保存于 `HKCU\Software\PPTableOCR`，仅当前用户可解密；若未保存则自动回退读取环境变量 `PADDLEOCR_TOKEN`。
3. **CLI / 脚本化调用**：

```bat
set PADDLEOCR_TOKEN=你的token
build\Snap2Excel-PP-cli.exe table.png --models models --cloud PP-OCRv6 --out result.xlsx
build\Snap2Excel-PP.exe --models models --image table.png --cloud PP-OCRv6 --run 1 --export result.xlsx
```

**注意事项：**

- **识别效果**：`PP-OCRv6` 对相邻表头文本的切分通常优于 `PP-OCRv5`（实测同一张表，`PP-OCRv6` 云端 + 本地结构可与 Golden 参考文件逐格一致，而 `PP-OCRv5` 可能将相邻表头合并）。
- **排队与超时**：`PP-OCRv6` 高峰时段可能长时间排队（返回 `10010` 或任务持续 `pending`）。客户端会短暂重试并展示排队状态，可随时取消；超过 10 分钟未完成时将提示切换至 `PP-OCRv5` 或本地模式。
- **配额与限制**：每个模型每日 20,000 页配额，本地上传单文件不超过 50 MB，队列满或超配额返回 `429`。
- **数据隐私**：云端模式会将图片上传至百度 AI Studio，请勿用于敏感数据。
- **测试范围**：云端结果不保证与本地 Golden Test 逐格一致，`tools\verify_golden.py` 仅针对本地模型。

## 腾讯云表格识别（可选）

除了本地模型与 PaddleOCR AI Studio 文本通道，还支持把整张表交给腾讯云**表格识别**接口：V3 `RecognizeTableAccurateOCR`、V2 `RecognizeTableOCR`、V1 `TableOCR`（旧版，仅老客户可继续使用）。该模式直接返回单元格行列号、合并范围与文字，因此不再加载本地的表格结构 / 分类 / 单元格检测模型。

**V2/V3 支持一张图片内多张表**：每张表写入独立工作表（`Sheet1`、`Sheet2`…），GUI 结果区右上角可用 `<` / `>` 切换预览；导出 XLSX 写出全部工作表，复制 TSV 与写入 WPS 针对当前选中的表。

1. **获取密钥**：在腾讯云控制台「访问管理 → API 密钥管理」创建 `SecretId` / `SecretKey`，并确认已开通文字识别服务。
2. **GUI 配置**：在 **文本来源** 中选择「腾讯云表格识别 V3/V2/V1」，填写 `SecretId` / `SecretKey` 后点击 **保存腾讯云密钥**（或按 `Enter`）。密钥通过 Windows DPAPI 加密保存在 `HKCU\Software\PPTableOCR`，仅当前用户可解密；未保存时回退读取环境变量。
3. **CLI / 脚本化调用**：

```bat
set TENCENTCLOUD_SECRET_ID=你的SecretId
set TENCENTCLOUD_SECRET_KEY=你的SecretKey
rem 可选：set TENCENTCLOUD_REGION=ap-guangzhou
build\Snap2Excel-PP-cli.exe table.png --tencent v3 --out result.xlsx
```

腾讯云模式不需要 `--models`，也不能与 `--cloud` 同时使用；GUI 中选择腾讯云后，识别算法下拉不可用（由云端直接返回表格结构）。

**注意事项：**

- **图片大小**：`ImageBase64` 上限 V3 10 MB、V2 7 MB、V1 3 MB；客户端会先尝试 PNG，超限再降 JPEG 质量并等比缩小，仍超限则报错。
- **频率限制**：V3 默认 2 次/秒，V2/V1 10 次/秒；批量识别遇到限频会自动退避重试。
- **V1 限制**：V1 是旧版接口，官方不再升级，新账号可能无法调用（返回 `FailedOperation.UnOpenError`）；表头单元格可能不带行列坐标，客户端会跳过这些无法定位的单元格。
- **多表与工作表**：V1 为单表；V2/V3 返回多张表时每张表一个工作表。表名按 `Sheet1..SheetN` 命名。
- **测试范围**：腾讯云结果不参与 `tools\verify_golden.py`（该脚本只覆盖本地模型）；其单元格位置依赖腾讯云返回的行列索引。
- **数据隐私与计费**：图片会上传至腾讯云，接口按调用计费，请勿用于敏感数据。

## 常见失败与原因

识别流程抛出的错误会原样显示在界面顶部信息条（`识别失败：<原因>`），CLI 则输出到 stderr 并以退出码 `1` 结束。下面按失败点说明具体原因与处理办法。

### 无法读取图片

读取与解码在 `src/recognizer.cpp` 的「读取图片」阶段完成，失败时抛出 `无法读取图片：<原因>`。原因分四类：

| 提示 | 原因 | 处理 |
| --- | --- | --- |
| 文件不存在或路径无效 | 文件被移动/删除，或路径含非法字符 | 重新选择图片 |
| 没有访问权限 | 文件被 ACL 限制，或位于无权限的目录 | 复制到可写目录后重试 |
| 文件正被其他程序占用 | 其他程序以独占方式打开了文件（如正在下载、编辑中） | 关闭占用程序后重试 |
| 文件过大（超过 1 GiB） | 单文件上限为 1 GiB | 压缩或拆分图片 |
| 文件为空（0 字节） | 下载/导出中断，只留下了空文件 | 重新获取图片 |
| 格式不受支持或文件已损坏 | 扩展名与实际内容不符，或文件被截断 | 用图片查看器确认能否打开，必要时另存为 PNG |

**关于格式支持**：随包附带的 OpenCV 5.0.0 只编译了 **JPEG / PNG** 解码器，因此 WebP、TIFF 等格式会先尝试 OpenCV，失败后自动回退到 Windows Imaging Component（WIC）解码。WIC 覆盖 PNG / JPG / BMP / GIF / **WebP** / **TIFF** / HEIC 等系统已安装的编解码器，所以这些格式可以正常识别。WIC 回退同时会应用 EXIF 方向标签，与 OpenCV 的 `imdecode` 行为一致，竖拍照片不会出现旋转错误。若某种格式在 OpenCV 与 WIC 下都无法解码（例如损坏的 WebP），会得到「格式不受支持或文件已损坏」。

### 其他失败点

| 提示 | 原因 | 处理 |
| --- | --- | --- |
| 未找到模型文件：`<目录>` | `models\` 下缺少对应模型，或模型目录不完整（缺 `inference.json` / `.pdiparams` / `.yml`） | GUI 点击「开始识别」会自动下载；CLI 先运行 `python tools\fetch_models.py` |
| 未知模型：`<id>` | 下拉框选择了一个不在 `resources/models.json` 清单中的模型 | 点击「恢复推荐方案」，或更新 `models.json` |
| 模型下载失败（HTTP `xxx`） | 网络不可达、代理拦截，或 Release 附件缺失 | 检查网络与代理；稍后重试（下载支持断点续传） |
| 模型 SHA-256 校验失败 / 模型大小校验失败 | 下载内容不完整或被中间人篡改 | 删除 `models\<id>_infer.tar` 后重试 |
| 模型解包后缺少文件 | 解包中断，或压缩包损坏 | 删除对应模型目录后重试下载 |
| 请先在「云端 Token」中填写访问令牌 | 选择云端 OCR 但未配置 Token | 见「云端识别」一节，或改用本地模型 |
| 云端识别失败：`<errorMsg>` | AI Studio 返回任务失败（配额、图片过大、模型不匹配） | 按 `errorMsg` 处理；单文件上限 50 MB |
| 云端任务超时，仍在排队 | `PP-OCRv6` 高峰排队超过 10 分钟 | 稍后重试，或切换 `PP-OCRv5` / 本地模型 |
| 无法连接云端服务 / 云端请求发送失败 | 无网络、代理或防火墙拦截 | 检查网络；确认可访问 `paddleocr.aistudio-app.com` |
| 腾讯云识别失败：`<Message>`（`<Code>`） | 密钥错误、服务未开通、欠费、限频或图片过大 | 按 Code 处理；确认已开通文字识别并检查 `TENCENTCLOUD_REGION` |
| 未配置腾讯云 SecretId / SecretKey | 选择腾讯云来源但未填写或未设置环境变量 | 在 GUI 填写并保存，或设置 `TENCENTCLOUD_SECRET_ID` / `TENCENTCLOUD_SECRET_KEY` |
| 腾讯云未返回单元格坐标 | V2/V3 响应没有可用的 Cells（或 V1 只有无坐标表头） | 改用 V2/V3，或检查图片是否包含可识别表格 |
| PDF 已加密，请提供打开密码（命令行使用 `--pdf-password`） | 加密 PDF 未提供密码，或脚本化调用（`--image` + `--export`）无法弹窗 | GUI 会弹出密码框；CLI / 脚本传 `--pdf-password` 或设置 `SNAP2EXCEL_PDF_PASSWORD` |
| PDF 密码错误，请检查后重试 | 输入的打开密码不正确 | 重新输入；确认键盘布局与大小写 |
| 无法读取 PDF：`<原因>` | 文件损坏、不是有效 PDF，或 PDFium 加载失败 | 用 PDF 阅读器确认文件可打开；必要时重新导出 |
| PDF 页码范围无效：`<原因>` | 页码范围超出总页数或语法错误 | 使用 `1-3,5`、`2-` 这类 1-based 写法，并确认不超过总页数 |
| MinerU VLM 模型不可用 / VLM 下载失败 | 未下载 MinerU2.5-Pro GGUF，或网络 / 磁盘空间不足 | 保持联网让程序自动下载，或运行 `python tools\fetch_llama.py --backend vulkan --download-model` |
| 缺少 llama.cpp 运行时（llama.dll / mtmd.dll / ggml*.dll） | 发布包不完整，或只复制了 exe | 完整解压发布包（含 `llama\` 目录）；或改用自研 / MinerU 基础版 / 腾讯云 |
| 扫描件红章压字导致个别单元格不一致 | 红色业务章不透明覆盖交易文字，底层笔画已丢失 | 无法通过 OCR 恢复；保留原扫描件或向出具方索取电子版 |
| 导出失败 / cannot write xlsx | 目标路径不可写、文件被 Excel/WPS 占用 | 关闭已打开的同名文件，或换保存位置 |
| 当前 CPU 或虚拟机未启用 AVX 指令集… | 处理器无 AVX，或虚拟机 / 云桌面未开启 AVX 透传 | 换支持 AVX 的设备，或在虚拟化平台开启 AVX；也可改用腾讯云识别 |
| 程序目录缺少本地推理组件 `<dll>` | 未完整解压，或只复制了 exe | 完整解压发布包（两个 exe + 全部 DLL + `llama\` 目录）后重试 |
| 本地推理组件 `<dll>` 初始化失败（0xc0000142） | 企业安全策略（AppLocker / WDAC / 杀软 / EDR）拦截未签名 DLL，或 MotW 未解除 | 解除下载锁定，把程序目录加入白名单；或改用腾讯云识别 |
| 本地推理组件 `<dll>` 加载时崩溃（异常码 0x…） | 驱动 / 硬件异常或安全软件 Hook 导致 DLL 初始化崩溃 | 更新驱动；把程序目录加入安全软件白名单 |
| 本地推理组件 `<dll>` 的依赖文件缺失（错误 126） | 发布包不完整 | 重新下载并完整解压 |
| 本地推理组件 `<dll>` 与当前程序架构不符（错误 193） | 混入了 32 位 DLL | 使用 win64 发布包，勿替换 DLL |

> 提示：CLI 会把异常打印到 stderr 并返回 `1`。旧版本中这类异常未被捕获，进程会以 `0xC0000409` 直接终止且没有任何输出，排查时容易误以为是程序崩溃。

## 从源码构建

### 依赖准备

构建依赖位于 `third_party/` 目录：

| 依赖 | 说明 / 来源 |
| --- | --- |
| Paddle Inference 3.2.2 (Windows CPU, VS2019 x64) | [paddle_inference.zip](https://paddle-inference-lib.bj.bcebos.com/3.2.2/cxx_c/Windows/CPU/x86-64_avx-mkl-vs2019/paddle_inference.zip) |
| OpenCV 5.0.0 静态库（`core`/`geometry`/`imgproc`/`imgcodecs`） | 运行 `build_opencv5.bat <OpenCV 5.0.0 源码目录>` 构建至 `third_party/opencv5_install` |
| PDFium (Windows x64 prebuilt, BSD) | 运行 `python tools\fetch_pdfium.py` 下载解包至 `third_party/pdfium`；用于 PDF 加载 / 高 DPI 渲染（`src/pdf_render.cpp`）与电子版文本层表格提取（`src/pdf_text.cpp`） |
| llama.cpp Windows x64 SDK（可选，VLM 后端） | 运行 `python tools\fetch_llama.py --backend vulkan` 下载 CPU / Vulkan / CUDA 运行时、头文件与导入库至 `third_party/llama`；存在 `llama.h` / `mtmd.h` / `llama.lib` / `mtmd.lib` 时自动启用原生 VLM 后端 |
| MinerU2.5-Pro-2605-1.2B GGUF（可选，VLM 权重） | `python tools\fetch_llama.py --skip-runtime --download-model`，或首次使用 VLM 时由程序自动下载至 `models\MinerU2.5-Pro-1.2B\` |
| Clipper 6.4.2 | 来自 `pyclipper 1.3.0.post6` sdist 的 `clipper.cpp` / `clipper.hpp` |
| nlohmann/json 3.11.3 | 单头文件 |
| miniz 3.0.2 | 读取 Release 更新包（deflate zip），MIT |
| microtar 0.1.0 | 读取模型包（未压缩 ustar tar），MIT |

### 编译命令

任选以下方式之一（均会自动将 `paddle_inference.dll`、`phi.dll`、`common.dll`、`mkldnn.dll`、`mklml.dll`、`libiomp5md.dll` 以及从 VC++ Redistributable 取得的 `vcomp140.dll` 复制至可执行文件同级目录；检测到 `third_party/llama` 时还会复制 `ggml.dll` / `ggml-base.dll` / `libomp.dll` / `llama.dll` / `mtmd.dll`，并把完整后端插件放到 `build\llama\`）：

```bat
rem 方式 1：直接使用 MSVC 命令行脚本
build.bat        rem 构建 CLI -> build\Snap2Excel-PP-cli.exe
build_gui.bat    rem 构建 GUI -> build\Snap2Excel-PP.exe

rem 方式 2：使用 CMake（Ninja + cl）一次性构建两个目标
build_cmake.bat
```

> 构建脚本以脚本所在目录为根、使用相对路径，无需修改任何路径。若未自动找到 MSVC 工具链，请在 **Developer Command Prompt** 中运行，或设置环境变量 `VCVARS64` 指向 `vcvars64.bat` 的完整路径。
>
> 找不到 `vcomp140.dll`（未在 MSVC 环境下构建）时，三个构建脚本都会**直接失败**，不再静默产出缺少运行时的残缺包。

两个 exe 都以 `/DELAYLOAD:paddle_inference.dll` 链接（`delayimp.lib`），启动时不再静态加载 Paddle 运行时；首次本地识别前由 `src/runtime_check.h` 做 AVX 与 DLL 预检，把 `0xc0000142` / `0xc000001d` 转成界面 / stderr 上的可读提示。

**分阶段耗时**：设置环境变量 `SNAP2EXCEL_PROFILE=1` 后，CLI 会把每个阶段的 `load_*` / `run_*` 耗时（毫秒）打印到 stderr，例如：

```bat
set SNAP2EXCEL_PROFILE=1
build\Snap2Excel-PP-cli.exe table.png --models models --out result.xlsx
```

未设置该变量时行为与输出完全不变。`SNAP2EXCEL_ONEDNN=det|rec|cell|cls|struct|all|none` 可逐模型开启/关闭 oneDNN。默认仅对 **det 与 cell** 开启（Paddle 3.2.2 上二者提速数倍且输出逐位一致：密集表上 det 约 10.5 s → 3.1 s，cell 约 4.1 s → 1.9 s）；**rec 保持关闭**（克隆并行路径比 oneDNN 快），struct 在并发下也略慢。Paddle 3.3.1 的 PIR oneDNN 执行器曾对 det/struct/cell 抛 `ConvertPirAttribute2RuntimeAttribute not support`，该问题在 3.2.2 上不存在，因此运行时版本锁定为 3.2.2。

**CPU 并发模型**：识别分两条只读 `bgr` 的独立支路——文本支路（检测→识别）与表格支路（分类→结构→单元格）。物理核心 ≥ 4 时两条支路并发执行（表格支路分得一半核心）；文本识别把每个裁剪按原始 `recPreprocessOne` 预处理成单张后，由多个 `Predictor::Clone()` 并行识别，因此结果与串行逐条识别逐位一致。

**发布前校验**：打包前运行

```bat
python tools\verify_release_bundle.py --dir build
```

它会检查 9 个核心二进制是否齐全、是否均为 AMD64，以及两个 exe 的普通导入表**不含** `paddle_inference.dll`、延迟导入表**包含**它。任一项不通过则退出码非 0，不得打包发布。

> 发布包还必须包含 `pdfium.dll`（PDF 预览 / 渲染 / 文本层）与 llama.cpp 运行时（`ggml.dll`、`ggml-base.dll`、`libomp.dll`、`llama.dll`、`mtmd.dll` 及 `llama\` 后端插件目录，供 VLM 使用）。`verify_release_bundle.py` 目前只校验 Paddle 侧的 9 个核心二进制。

## 验收与 Golden Test

本项目是「逐单元格与 PaddleX / PaddleOCR 对齐」的识别工具，识别结果的任何一格变化都可能是回归。因此每次构建、修复或改动模型/前后处理后，都必须执行结果对比：

```bat
rem 1. 先完成构建，确保 build\Snap2Excel-PP-cli.exe 是最新产物
rem 2. 在仓库根目录运行：
python tools\verify_golden.py
```

脚本会对 `verify\` 下的每张图片 / PDF 运行 CLI（固定 `--algorithm self`），把实际结果写到 `out\verify_actual\`，再与 `verify\<图片名>.xlsx` 逐单元格比对。

**通过标准：**

- 每张参与严格比对的图片都输出 `0 mismatched cell(s)`；
- 脚本最后一行形如 `8/8 image(s) match, 0 failed`；
- 脚本退出码为 `0`。

`verify\` 当前包含 6 张 PNG 与 3 个 PDF；其中 `bank_statement_complex_terminal_scan_2p.pdf`（无文本层、红章压字的扫描件）在 `SKIP_STRICT` 中列为人工样例，只打印 `skip (not strict)`，不计入 8/8。需要额外参数的样例登记在 `IMAGE_ARGS`：加密 PDF 使用 `--pdf-password`，带水印考评表使用 `--enhance-watermark`。

单张图片也可用 `run_golden.bat` 快速比对：

```bat
run_golden.bat <图片> <参考.xlsx>
```

> `verify\<图片名>.xlsx` 是已验收版本生成的**参考结果**，测试时不得覆盖（实际输出只写 `out\verify_actual\`）。**不得为了让测试通过而修改参考结果**；若确认参考结果本身有误或需要更新基线，必须先说明哪些单元格发生变化、原因是什么，得到同意后再重新生成。`verify\` 下的图片与参考结果是本地测试语料（已在 `.gitignore` 中忽略）；新增图片时，必须同时生成对应的参考 `.xlsx`，并说明该文件是新基线。CLI 与 GUI 共用同一套识别流水线（`src/recognizer.cpp`），因此该对比同时覆盖 GUI 的识别结果。

## 项目结构

```text
Snap2Excel-PP/
├── src/
│   ├── engine.h           # Paddle Inference RAII 封装（PIR / inference.json + inference.pdiparams）
│   ├── yaml_lite.h        # 轻量 YAML 解析器（覆盖 inference.yml 所需子集）
│   ├── image_decode.h     # 图片读取与解码（OpenCV 优先，WebP/TIFF 回退 WIC，含 EXIF 方向）
│   ├── win_path.h         # 非 ASCII 路径的宽字符 Win32 I/O
│   ├── models.h           # DB 文本检测、CTC 文本识别、SLANet 表格结构模型及前后处理
│   ├── pipeline.h         # 表格分类、RT-DETR 单元格检测、OCR 流水线、单元格匹配与 HTML 生成
│   ├── preprocess.h       # 可选图像预处理：纯色留白裁剪、深色模式反色、倾斜校正、水印/红章去除
│   ├── wired_grid.h       # 有线表网格线检测、行列聚簇与合并单元格并查集重建
│   ├── pdf_render.h/.cpp  # PDFium 加载、密码打开与高 DPI 页面渲染（预览 + 识别）
│   ├── pdf_text.h/.cpp    # 电子版 PDF 原生文本层 → 表格（全角符号 / 换行 / 单元格定位）
│   ├── pdf_merge.h        # 跨页续表合并：去重表头、过滤页码页脚、CellSpan 重锚定
│   ├── mineru_table.h/.cpp# MinerU PP-OCR 表格流水线 C++ 移植（TableMatch / TableRecover / 跨格切分）
│   ├── mineru_vlm.h/.cpp  # MinerU2.5-Pro VLM（llama.cpp / 远程 OpenAI 兼容服务）+ OTSL→HTML
│   ├── recognizer.h/.cpp  # 可复用的端到端识别流水线（CLI 与 GUI 共用，含 PDF / 算法分派）
│   ├── cloud_ocr.h/.cpp   # 可选云端 OCR（PaddleOCR AI Studio 异步任务 API）
│   ├── http_client.h      # WinHTTP 请求封装（云端 OCR 共用）
│   ├── tencent_ocr.h/.cpp # 腾讯云表格识别 v1/v2/v3（TC3 签名、单元格 → TableResult）
│   ├── model_fetch.cpp/.h # 模型清单、校验、解包与断点续传（含 MinerU VLM GGUF）
│   ├── mirror_fetch.cpp/.h # GitHub 镜像测速、分段下载与清单多源校验
│   ├── xlsx.h             # 无依赖 XLSX 写出器（inline string + stored ZIP）
│   ├── main.cpp           # CLI 入口（单张 / 批量 / PDF / 算法 / VLM）
│   └── gui.cpp            # Win32 + Direct2D 图形界面（含 PDF 预览与设置页）
├── resources/
│   ├── models.json        # 模型清单（URL 模板、size、sha256、默认配置、VLM 下载源）
│   ├── pipeline.json      # 流水线生效参数
│   ├── config.json        # 算法 / 模型下拉选项、OCR 来源、更新仓库配置
│   ├── app_version.h      # 版本号唯一来源
│   ├── app.manifest       # UTF-8 活动代码页 / 兼容性清单
│   ├── app.rc / app.ico   # 窗口与可执行文件图标（GUI 与 CLI 共用）
│   └── resource.h         # 资源 ID 定义
├── tools/
│   ├── fetch_models.py    # 下载、校验并解包 Paddle 模型至 ./models
│   ├── fetch_llama.py     # 下载 llama.cpp 运行时 / 头文件 / 导入库与 MinerU VLM GGUF
│   ├── fetch_pdfium.py    # 下载解包 PDFium 至 third_party/pdfium
│   ├── verify_golden.py   # 批量运行 verify/ 语料（含 PDF）并逐单元格比对
│   ├── compare_xlsx.py    # 逐单元格比对两个 XLSX
│   ├── py_dump.py         # 导出 Python 参考实现的中间结果用于排查对齐
│   └── make_icon.py       # 生成 resources/app.ico
├── assets/                # README 展示截图与效果图（含 PDF 工作流与设置页）
├── third_party/           # Paddle Inference / OpenCV / PDFium / llama.cpp / Clipper / nlohmann_json / miniz / microtar
├── verify/                # 本地 Golden 语料（图片 / PDF + 参考 xlsx，git 忽略）
├── out/                   # 构建日志、临时结果与 verify_actual（git 忽略）
├── build/                 # 可执行文件与运行时 DLL（git 忽略）
└── models/                # 已解包的模型目录（由 fetch_models.py / fetch_llama.py 生成）
```

<details>
<summary><strong>技术备注：与 Python 版 PaddleX 对齐时的关键实现细节</strong></summary>

以下细节并非精度取舍，任何一处偏差均可能导致 C++ 与 Python 输出不一致：

1. **输入通道顺序差异**：运行时 `det` / `rec` / `struct` 的 `ReadImage` 使用 `BGR`，而 `table_cls` 与 `cell_det` 使用 `RGB`。
2. **`cv::Mat - 0.5` 语义差异**：OpenCV C++ 中 `Mat - 0.5` 仅对首通道生效，需逐像素计算 `(x / 255.0 - 0.5) / 0.5`。
3. **`pyclipper` 坐标截断**：`pyclipper`（Cython `cInt`）会将浮点坐标直接截断为整数，`unclip` 必须使用截断而非四舍五入。
4. **单元格匹配 IoU 分母**：`cells_det_results_reprocessing` 中 IoU 的分母为 OCR 文本框面积，而非单元格面积。
5. **SLANet_plus 坐标缩放**：按 `_get_bbox_scales` 逻辑，非 `SLANet` 时采用 `pad / ratio` 缩放，且 `.astype(int)` 为截断取整。
6. **首尾空行清理**：`SLANet_plus` 可能多预测 `<tr><td colspan="7"></td></tr>`，导出前按 `pipeline.json` 中的 tag 规则剔除。
7. **合并单元格与几何**：`rowspan` / `colspan` 取自 `pred_html`；列宽 / 行高不取自 `pred_html`（匹配不到 OCR 文本的单元格会被整格丢弃，下标会错位），而是遍历结构模型 token 流，按每个 `<td` 与 `bbox` 的一一对应关系统计各边界坐标。
8. **结构模型漏判 rowspan 时的修正**：`SLANet_plus` 偶尔把合并单元格输出成普通 `<td>`（如 `区域` / `门店` 实际跨 2 行、`华南区域` 实际跨 3 行却预测成 2 行），该行会因此少一列，导致其后所有单元格左移。检测到 token 各行宽度不一致时，改用单元格检测框重建网格：行列数仍取自 token（可靠），把检测到的边吸附到恰好这么多条网格线，再由每个框覆盖的行列范围得到 `rowspan` / `colspan`；文字按“OCR 框面积 70% 落在格内”归位，与 HTML 路径的匹配规则一致。
9. **单元格检测框误合并时的修正**：与上一条相反，RT-DETR 偶尔把上下相邻的两格检测成一个跨两行的框（如 6×4 文件列表中最后一列，第 1、2 行的框被合并）。两行的文字都会匹配进这个框，于是挤进同一格。token 结构规整且每格都是普通 1×1 时，结构模型每个 `<td>` 的 bbox 正好一一对应网格；若某个检测框与两个以上网格格都有大半重叠，就判定为误合并，改用结构模型的 bbox 重建网格（复用同一套几何逻辑），否则保持原路径。
10. **检测框多出一行导致整行丢失时的修正**：RT-DETR 有时在表格范围外多检出一行（如最后一行下方的边框带，或标题上方的碎片），检测行数比 token 行数多一行。`mapAndGetMax` 会把多出的这一行整体并入最后一个 token 行，于是该行的文字整行丢失（销售明细表中 `5 / 蓝牙耳机 / 199.00 / 30 / 5970.00` 消失，其序号 `5` 被粘进上一行）。当 token 各行等宽、且按每行中心 y 落在结构 bbox 的纵向范围内筛选后，检测行数恰好等于 token 行数时，改为与 token 一一对应（丢弃范围外的行），不再走 `mapAndGetMax` 的重排。该分支与上一条的误合并判定互斥。
11. **RT-DETR 多类型输出**：第二路输出（box 数量）为 `int64`，读取张量时需按 dtype 分派，不可统一按 `float32` 解析。
12. **Paddle 3.2.2 新 IR 配置**：必须显式开启 `EnableNewIR`、`EnableNewExecutor` 与 `SetOptimizationLevel(3)`，否则加载 PIR 模型会触发 `memory_optimize_pass` 报错。
13. **非 ASCII（中文）路径**：所有文件读写都经 `src/win_path.h` 的宽字符 Win32 API，不依赖进程代码页；OpenCV `imread` 改为读入字节后 `imdecode`；Paddle 用 `SetProgFile` / `SetParamsFile` 并传入 `CP_ACP` 编码的路径（两参数 `SetModel` 在 ANSI 编码的路径上会 fastfail，`SetModelBuffer` 在此预编译包中对 PIR 模型会段错误）；CLI 的 `argv` 按 `CP_ACP` 转成 UTF-8。程序仍内嵌 `<activeCodePage>UTF-8</activeCodePage>` manifest（Windows 10 1803+ 生效），此时 `CP_ACP` 即 UTF-8，上述转换退化为无操作。
14. **WebP / TIFF 解码回退**：随包 OpenCV 5.0.0 只编译了 JPEG / PNG 解码器（`cvconfig.h` 中无 `HAVE_TIFF` / `HAVE_WEBP`），而 GUI 预览走 WIC，能显示 WebP / TIFF。若识别阶段只调用 `cv::imdecode`，用户会看到预览正常、识别却报「无法读取图片」。`src/image_decode.h` 在 `imdecode` 返回空时回退到 WIC（`IWICImagingFactory` + `GUID_WICPixelFormat24bppBGR`），并按 `System.Photo.Orientation` 应用 EXIF 方向，与 OpenCV 的默认行为一致。WIC 需要 COM，GUI 的工作线程未初始化 COM，因此解码时用 `CoInitializeEx(COINIT_MULTITHREADED)` 自行初始化（`RPC_E_CHANGED_MODE` 时不反初始化）。
15. **超宽 / 密集（有线）表的结构重建**：`SLANet_plus` 会把输入长边缩放到 488 px；对 1200×850、约 43 行的宽表，每行只剩约 8 px，相邻行会被合并（43 行只识别出 28 行，多行文字挤进同一格）；对 2904×3902 的长页，则会损失列的细节（12 列只预测出 8 列）。OCR 文本行数 ≥ 6 时即尝试用原图分辨率重建结构，不再以表格分类结果为前提（分类器把密排有线表判成无线时同样生效）：`src/wired_grid.h` 融合中性色与局部自适应阈值提取横 / 竖框线掩码（深色表头内的浅色线也能命中，色带等粗填充被过滤），投影聚簇得到行列线；相邻原子格之间的边界在线段掩码中缺失即视为合并单元格，用并查集还原任意位置的 `rowspan` / `colspan`。文字直接复用整图 OCR 框，先按“框面积 70% 落在格内”归位，压线的孤立框再按中心点兜底。该路径只做毫秒级 CV，不再重跑任何模型。只有行数恢复至少 +2（且与 OCR 行数匹配），或列数恢复至少 +2（且行数不减少超过 1），所有合并区域为严格矩形、匹配框数与字符总量均不低于原结果的 95% 时才替换。CV 提线失败（极淡虚线、无内竖线等）时，回退到分栏兜底：仅在分类为有线表、结构行数低于 OCR 行数的 85% 且列数 ≥ 9 时，沿竖线切出约 5 列的窄条，复用常驻的结构 / 单元格模型和整图 OCR 框（不重跑文本检测与识别、不重跑分类），再按列拼接；各段行数一致且比原结果至少多 2 行时才采用，普通表格不受影响。
16. **高分辨率扫描的检测分辨率**：文本检测长边默认 960。长边超过 1600 px 时改用 1440：960 会把 A4 扫描缩到约 1/4，单字符权重数字（如权重格里的 `6`）落入 DB 低分区被整格漏检；提高检测分辨率能找回这些字形。后续结构 / 单元格 / 识别仍在原图坐标上工作，只有检测需要额外细节；1440 的上限用于控制 det 激活内存（峰值约 1.2–1.7 GB，取决于原图长宽比）。
17. **跨列线文本框的切分**：高分辨率页在检测缩放后，同一行里紧贴竖框线的两列文字会被 DB 连成一个多边形，整段文字随后按 70% 面积规则落进较宽的一格。检测后、裁剪识别前，用与网格重建相同的线掩码找出框内实际画出的竖线（要求覆盖框高 ≥ 80%，合并单元格内没有画线，不会被切），把多边形沿这些线切成若干矩形分别识别；两侧都需有文字墨迹，避免把 unclip 跨线多出的窄条也切下来。该处理只对长边 > 1600 px 的图片启用，普通截图保持 DB 原始多边形。
18. **MinerU 基础版对齐**：`src/mineru_table.cpp` 按 MinerU v4.4.1 的 `PaddleTable` / `TableMatch` / `TableRecover` 移植：`SLANet_plus` 输出经 `adapt_slanet_plus` 还原逻辑点；有线表用单元格检测框与 OCR 框做 `match_ocr_cell`（含跨格 OCR 切分）、`fill_blank_rec`、`sorted_ocr_boxes` / `gather_ocr_list_by_row` 与 `plot_html_table`；单元格内多行文本按 CJK / 拉丁 / 数字词边界规则拼接（对应 `table_text.py`）。
19. **MinerU VLM**：`src/mineru_vlm.cpp` 移植 MinerU2.5 的 OTSL→HTML 与 Layout Detection 解析。PDF 页先跑布局检测定位所有表格与旋转角，再逐表识别；图片直接做表格识别。默认使用进程内 llama.cpp + mtmd 后端，也可管理 `llama-server.exe` 子进程或改走远程 OpenAI 兼容接口；VLM 使用全部物理 P 核，GPU 通过 Vulkan / CUDA 卸载，初始化失败自动回退 CPU。
20. **PDF 文本层与跨页合并**：电子版 PDF 通过 PDFium 逐页提取字符与坐标，按行列聚类成表格，保留全角符号与换行；扫描件无文本层时回退渲染 + OCR。跨页合并按表头相似度去重（支持两行合并表头与单字噪声），过滤页码 / 打印时间页脚，并把 `CellSpan` 的 `anchorRow` 重锚定到合并后的行号；结构不兼容的表保留为独立工作表，避免破坏列。

</details>

## 许可证

本项目采用 [GNU Affero General Public License v3.0](LICENSE)（AGPL-3.0）开源许可。
