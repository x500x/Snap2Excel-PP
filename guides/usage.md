# 使用指南与命令行参数

本文档涵盖模型管理与自动更新、图形界面（GUI）与 PDF 详细操作、快捷键自定义、命令行（CLI）完整参数以及卸载步骤。

## 1. 模型准备与自动更新

### 按需自动下载（默认）

**图形界面无需手动准备模型**：首次点击「开始识别」时，程序按 `resources/models.json` **按需下载**——只取当前下拉所选的表格结构 / 检测 / 识别模型，以及必需的表格分类模型；单元格检测模型要等图片分类出「有线 / 无线」后，**只下载实际用到的那一个**。每个包都校验文件大小与 SHA-256 后解包到可执行文件同级目录的 `models\<id>\`，界面顶部显示进度。下载失败会提示网络问题。

**MinerU VLM 模型按需下载**：选择 MinerU Standard / Advanced 时，只有真正走到 VLM 推理才会下载 `MinerU2.5-Pro-1.2B` 的 GGUF 解码器与视觉投影（Q8_0 合计约 1.2 GB；优先 ModelScope，其次 HF-Mirror / Hugging Face），同样校验大小与 SHA-256 后解包到 `models\MinerU2.5-Pro-1.2B\`。电子版 PDF 走文本层的路径不会触发这次下载。llama.cpp 运行时（`llama.dll` / `mtmd.dll` / `ggml*.dll` / `libomp.dll` 与 `llama\` 后端目录）由源码构建复制到程序目录，发布包需一并包含。

如需离线、批量预下载，或给 CLI 使用，可运行：

```bat
rem Paddle 本地模型（自研 / MinerU v4.4.1 基础版共用）
python tools\fetch_models.py

rem llama.cpp 运行时 + MinerU2.5-Pro GGUF 权重（Standard / Advanced 需要）
python tools\fetch_llama.py --backend vulkan --download-model
```

> CLI 默认也会按需自动下载缺失模型；离线或严格受控环境可传 `--no-auto-download` 关闭。

### 识别配置与软件本体自动更新

- **配置清单更新**：下拉框选项与 OCR 来源由 `resources/config.json` 定义，模型清单（下载地址 / 大小 / SHA-256）由 `resources/models.json` 定义；两者构建时内嵌进 exe 作为默认值。每次启动时 GUI 会在后台静默检查本仓库 GitHub **最新 Release** 中的 `config.json` / `models.json`（仅版本号更高才下载），保存到 exe 同目录，**下次启动生效**；网络失败不影响使用。
- **软件本体自动更新（支持多版本识别与差分增量更新）**：当前应用版本 **1.2.0**（见 exe 文件属性 / 窗口标题）。启动时会根据程序目录中的运行时自动识别当前安装版本（`标准版 (CPU + Vulkan)`、`CUDA VLM 加速版`、`CUDA OCR 加速版` 或 `完整 CUDA 版`），并检查最新 Release 的 `update.json`（文件名可在 `config.json` 的 `github.software.manifest` 中修改）。`update.json` 保留顶层 `version` / `zip` / `sha256` 字段以兼容旧版，同时声明各模块化包（`packages`）与各安装变体（`variants`）及其差分补丁清单（`diffs`）。
  - **优先差分增量更新**：若发布清单中包含与当前安装版本和变体匹配的差分包（`Snap2Excel-PP-diff-<旧版本>-to-<新版本>-<变体>.zip`），程序只下载变更文件与 S2ED 二进制差分补丁，校验基准文件与还原结果的 SHA-256 后暂存到 `update\staging\`，未变更的 CUDA / Paddle / llama 运行时 DLL 保持不动。
  - **自动回退对应完整包**：若跨版本升级或本地基准文件被修改导致差分校验不匹配，程序会自动切换为当前变体对应的完整包组合（如 `完整 CUDA 版` 依次合并主包 + CUDA OCR + CUDA VLM），不会用 CPU 版 DLL 覆盖已安装的 CUDA 运行时。
  - **无感替换**：暂存完成后，点击「立即重启并更新」或在**正常退出时**由自动生成的脚本将 `update\staging\` 覆盖到程序目录，并按需清理已移除的旧文件（`update\delete.txt`）。

- **更新提醒**：发现新版本并暂存后会立即提示；之后只要窗口在托盘里，每次最小化到托盘（每次会话首次）会弹出「新版本 X 已就绪」的气泡，托盘右键菜单也会把该条显示为「新版本 X 已就绪（退出后更新）」。窗口正常显示时不再弹气泡通知，只在窗口内顶部的信息条提示。
- **GitHub 镜像加速**：更新清单、配置清单与更新 zip 都从 GitHub 下载。直连不通或过慢时，程序会自动使用一组公共 GitHub 加速镜像（节点列表收录自 `sheep-programmer/mobilegh` 与 `Ray-lea/Argus`），并用**目标文件本身的分片**同时测速：每个镜像先下载一小段真实文件，选出最快的一个，再由它用多连接分段下载剩余部分；某个镜像中途失败会自动换下一个。清单属于可信输入：直连 GitHub 与镜像同时尝试，直连副本可直接采用；镜像副本只有在**两个独立镜像内容完全一致**时才采用，避免单个第三方镜像篡改更新地址或哈希；更新 zip 仍以清单中的 SHA-256 校验。
- **断点续传**：模型包与更新 zip 的下载都支持中断续传——网络中断、取消或关闭程序后，已下载的部分会保留在磁盘上，下次（包括重启后）从断点继续。续传使用 HTTP `Range` 请求；若服务器不支持（返回 200 而非 206），会自动丢弃残缺文件从头下载。更新 zip 的分段下载把已完成分片保存在 `<文件名>.partNNN`，并用 `<文件名>.parts` 记录总大小与分片大小；全部完成后才合并为最终文件。续传后仍会做完整的大小与 SHA-256 校验，校验不通过则删除并从头重下一次。

## 2. 使用图形界面（GUI）

解压发布包后直接双击 `Snap2Excel-PP.exe`；若从源码构建或在自定义目录指定模型，可命令行启动：

```bat
Snap2Excel-PP.exe --models models
```

> 未指定 `--models` 时，程序会依次查找可执行文件同级目录的 `models\` 以及上一级目录的 `models\`（即仓库根目录）。

### 基本操作

1. 点击 **打开文件**、**粘贴截图**（`Ctrl+V`），或直接将图片 / PDF 拖入中间预览区。
2. 在左侧「识别配置」中选择 **识别算法**（默认 MinerU v4.4.1；Standard / Advanced 会额外显示 **VLM 推理设备**）与 **OCR 推理设备**（自动 / 仅 GPU / 仅 CPU），并按需调整文本来源与模型组合（可随时点击 **恢复推荐方案** 重置为默认配置）。官方小体积主包内置 CPU 版 Paddle Inference；OCR GPU 需解压 `Snap2Excel-PP-cuda-ocr.zip`，VLM GPU 需解压 `Snap2Excel-PP-cuda-vlm.zip`（或直接用完整 CUDA 包）。
3. 点击 **开始识别**，结果表格将实时显示在右侧区域。
4. 点击 **导出 XLSX**、**写入 WPS** 或 **复制表格 (TSV)** 获取结果。

### PDF 文档操作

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

![PDF 文档设置](../assets/pdf-settings.png)

### 后台识别、托盘与单实例

- **后台快速识别**：在任意程序中按 `Ctrl+Win+V`（全局快捷键），程序会读取剪贴板里最新的图片。开启设置中的 **后台识别后自动复制 (TSV)** 时，识别完成后自动把表格复制到剪贴板并弹出托盘通知，直接在 Excel / WPS 中 `Ctrl+V` 即可；关闭该选项（默认）则改为弹出导出选项窗口。窗口最小化到托盘时同样有效。
- **两个自动复制开关互不影响**：左侧栏的 **识别后自动复制 TSV** 只作用于窗口内发起的识别（点开始识别、导入后自动识别）；设置页的 **后台识别后自动复制 (TSV)** 只作用于全局快捷键与托盘发起的识别。两者各自独立保存。
- **通知时机**：托盘气泡通知只在窗口隐藏于托盘时出现；窗口正在显示时，同样的信息只出现在窗口内的信息条里，不会另外弹出气泡。
- **关闭窗口**：点击窗口右上角关闭按钮（或按 `Alt+F4`）会弹出确认框，可选择 **最小化到托盘**（后台继续运行）或 **完全退出**。托盘图标单击可恢复窗口，右键菜单提供「显示主窗口 / 识别剪贴板图片 / 检查更新 / 完全退出」。
- **单实例**：程序同一时间只运行一个实例。重复双击 `Snap2Excel-PP.exe`（包括已最小化到托盘或最小化到任务栏时）不会新开进程，而是把已运行的窗口唤到前台。脚本化调用（带 `--image`）不受此限制，可与界面同时运行。

### 标题栏按钮（右上角）

| 按钮 | 作用 |
| --- | --- |
| 📌 置顶 | 切换窗口置顶（Always on Top），按钮点亮表示已置顶 |
| ☀ / 🌙 主题 | 在亮色与暗色主题间切换；默认跟随系统主题，手动切换后不再跟随 |
| ⚙ 设置 | 打开设置（识别与导出 / 图像增强 / PDF 文档 / 快捷键 / 常规五页）：可配置自动复制、图像增强默认项、PDF 选项、全局与应用内快捷键、主题与更新（也可从托盘右键菜单进入快捷键页） |
| ⟳ 检查更新 | 立即检查 GitHub 最新 Release |
| ⓘ 关于 | 打开项目的 GitHub 仓库页面 |

### 常用快捷键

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

### GUI 脚本化调用

适用于自动化测试与批处理：

```bat
Snap2Excel-PP.exe --models models --image table.png --run 1 --export result.xlsx
```

指定 `--export` 后，程序将在识别完成并写出 `.xlsx` 文件后自动退出。

## 3. 使用命令行（CLI）

> **发布包从 1.2.0 起不再附带独立的 `Snap2Excel-PP-cli.exe`**：日常使用与单张脚本化调用请用 `Snap2Excel-PP.exe`（见上一节的 `--image --run --export`）。下面的批量 / 清单 CLI 参数仍保留在源码中，需要时用 `build.bat` 构建 `Snap2Excel-PP-cli.exe`。

```bat
Snap2Excel-PP-cli.exe table.png --models models --out result.xlsx
```

### 批量识别

一次传入多张图片（或用 `--list` 指定路径清单），模型只加载一次，省去后续每张图片的模型加载开销（本机小截图约 5 s）：

```bat
rem 输出到 out\ 目录，文件名为 <图片名>.xlsx
Snap2Excel-PP-cli.exe a.png b.png c.png --models models --out-dir out

rem 路径清单：每行一张图片，支持 UTF-8 或 ANSI 编码
Snap2Excel-PP-cli.exe --models models --list images.txt --out-dir out

rem 不指定 --out-dir 时，每张图片的 xlsx 写在图片同目录下
Snap2Excel-PP-cli.exe a.png b.png --models models
```

- `--out` 只能用于单张图片；批量请用 `--out-dir`（目录不存在时会自动创建）。
- 不同目录下的同名图片不会互相覆盖，后者会写成 `<图片名>-2.xlsx`。
- 单张失败不会中断整批：错误打印到 stderr，其余图片继续识别，结束时汇总成功/失败数量，有失败时退出码为 `1`。
- 批量模式会让所有模型常驻内存（单元格检测模型同一时刻只保留一个），峰值内存比单张模式高；单张识别仍沿用逐阶段加载/释放的低内存策略。

### 完整参数说明

- `--styled`：导出时把数字/百分比/金额写成真正的数值单元格，并加上细边框、表头底色与自动对齐（默认关闭，保证逐单元格文本与参考结果一致）。
- `--grid-sensitivity auto|standard|adaptive|high`：网格线检测灵敏度，默认 `auto` 逐级升级。
- `--no-auto-download`：禁用缺失模型的自动下载（离线环境）。
- **识别算法**（默认 `mineru`）：
  - `--algorithm self`：自研流水线，Golden Test 基线；
  - `--algorithm mineru`（或 `--mineru`）：MinerU v4.4.1 C++ 移植，默认；
  - `--algorithm standard`（或 `--mineru-standard`）：电子版 PDF 走文本层，其余用 MinerU2.5-Pro VLM；
  - `--algorithm advanced`（或 `--mineru-advanced`）：全部图片 / PDF 页走 VLM。
- **OCR 推理设备**（源码构建的 CLI）：
  - `--ocr-device auto|gpu|cpu`：PP-OCR / SLANet / PP-LCNet / RT-DETR 的推理设备，默认 `auto`（有 CUDA 版 Paddle 与 NVIDIA GPU 时优先 GPU，否则 CPU）；
  - `--ocr-gpu-id <n>`：CUDA 设备序号，默认 `0`。
  - 说明：官方发布包内置 CPU 版 Paddle Inference；OCR GPU 模式需要自行替换为 CUDA 版 `paddle_inference` 并放置对应 CUDA / cuDNN 运行时 DLL。
- **VLM 选项**（仅 Standard / Advanced 生效）：
  - `--vlm-device auto|gpu|cpu`：推理设备，默认 `auto`（优先 GPU，失败回退 CPU）；
  - `--vlm-model <gguf>` / `--vlm-mmproj <gguf>`：显式指定解码器与视觉投影权重；
  - `--vlm-gpu-layers <n>`：卸载到 GPU 的层数（默认全部）；
  - `--vlm-threads <n>`：CPU 线程数（默认使用全部物理 P 核）；
  - `--vlm-url <url>`：改用 OpenAI 兼容的远程 VLM 服务（llama-server / vLLM / LMDeploy），不加载本地权重；
  - `--llama-dir <dir>`：`llama-server.exe` / `llama-mtmd-cli.exe` 所在目录。
- **图像增强**（默认全部关闭，这些处理会改变识别文本；可按项单独启用，或用 `--enhance` 一键全开）：
  - `--enhance-crop`：**纯色留白裁剪**——裁掉四周占比 ≥ 8% 的纯色留白/壁纸，保留更高表格分辨率；
  - `--enhance-invert`：**深色模式反色**——检测深色背景+浅色文字截图并反色为浅色底；
  - `--enhance-deskew`：**轻微倾斜校正**——基于霍夫直线检测 0.6°~15° 小角度倾斜并自动旋转拉正；
  - `--enhance-refine`：**低置信度二次识别**——对置信度 < 0.85 的文本框扩边、锐化并三次插值放大重识别（每图最多 24 处）；
  - `--enhance-color-rules`：**彩色表格线检测**——额外检测浅蓝、浅绿等低对比度彩色边框，改善跨线拆分与网格重建；
  - `--enhance-watermark`：**水印去除**——识别前擦除覆盖在表格上的大面积半透明水印（如页脚「第 1 页」），避免水印被当成单元格文字；
  - `--enhance`：等价于同时开启以上全部 6 项增强。
- **PDF 识别选项**（使用内置 PDFium 加载与高 DPI 渲染；电子版 PDF 在自研 / MinerU Standard 下直接读取文本层精确重建表格，MinerU v4.4.1 基础版 / Advanced 与扫描件走渲染 + OCR；默认开启跨页表格合并，适合银行流水明细）：
  - `--pdf-pages <spec>`：指定 1-based 页码范围（如 `1-5,8`、`2-`，默认全部页面）；
  - `--pdf-password <pwd>`：加密 PDF 打开密码（也可通过环境变量 `SNAP2EXCEL_PDF_PASSWORD` 传入）；
  - `--pdf-dpi <72..400>`：页面渲染分辨率（默认 `200` DPI，兼顾密集流水字形清晰度与内存）；
  - `--pdf-no-merge`：关闭跨页合并，每页输出为独立工作表；
  - `--pdf-keep-noise`：跨页合并时保留页码 / 打印时间等页脚行；
  - `--pdf-force-ocr`：强制对 PDF 走「渲染成图 + OCR」（默认电子版 PDF 优先读文本层，最精确）。
  - 示例：`Snap2Excel-PP-cli.exe statement.pdf --models models --pdf-password 123456 --pdf-pages 1-3 --algorithm self --out statement.xlsx`
  - 提示：线下自助终端打印/扫描的带水印或轻微倾斜流水，建议配合 `--enhance-watermark --enhance-deskew --enhance-crop --styled` 使用。
- **云端通道参数**：`--cloud PP-OCRv6|PP-OCRv5`、`--tencent v3|v2|v1`（两者不可同时使用），详见 [云端识别配置](cloud-ocr.md)。

## 4. 卸载

发布包内附带 `uninstall.bat`，将其与程序放在同一目录下双击运行即可卸载。它会：

- 结束正在运行的 `Snap2Excel-PP.exe` / `Snap2Excel-PP-cli.exe`；
- 删除注册表项 `HKCU\Software\PPTableOCR`（云端 Token、快捷键等用户设置）；
- 删除用户缓存 `%LOCALAPPDATA%\PPTableOCR`（如存在）；
- 删除程序所在目录（含已下载的模型与更新暂存文件）。

如需保留模型以便日后重装，可先备份程序目录下的 `models\`。
