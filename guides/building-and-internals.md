# 从源码构建与技术实现

## 1. 从源码构建

### 依赖准备

构建依赖位于 `third_party/` 目录：

| 依赖 | 说明 / 来源 |
| --- | --- |
| Paddle Inference 3.2.2 (Windows CPU, VS2019 x64) | [paddle_inference.zip](https://paddle-inference-lib.bj.bcebos.com/3.2.2/cxx_c/Windows/CPU/x86-64_avx-mkl-vs2019/paddle_inference.zip) |
| CUDA GPU 版 Paddle Inference（可选） | 替换 `third_party/paddle` 为 CUDA 版预编译包，并把 CUDA / cuDNN 运行时 DLL 放到 `third_party/cuda/bin`；构建时复制到 `build\`，程序启动时按需加载 |
| OpenCV 5.0.0 静态库（`core`/`geometry`/`imgproc`/`imgcodecs`） | 运行 `build_opencv5.bat <OpenCV 5.0.0 源码目录>` 构建至 `third_party/opencv5_install` |
| PDFium (Windows x64 prebuilt, BSD) | 已随仓库内置在 `third_party/pdfium`（含 `bin/pdfium.dll`、`include/`、`lib/`）；如需升级或重新下载，运行 `python tools\fetch_pdfium.py` |
| llama.cpp Windows x64 SDK（可选，VLM 后端） | 运行 `python tools\fetch_llama.py --backend vulkan` 下载 CPU / Vulkan / CUDA 运行时、头文件与导入库至 `third_party/llama`；存在 `llama.h` / `mtmd.h` / `llama.lib` / `mtmd.lib` 时自动启用原生 VLM 后端 |
| MinerU2.5-Pro-2605-1.2B GGUF（可选，VLM 权重） | `python tools\fetch_llama.py --skip-runtime --download-model`，或首次使用 VLM 时由程序自动下载至 `models\MinerU2.5-Pro-1.2B\` |
| Clipper 6.4.2 | 已内置于 `third_party/`（来自 `pyclipper 1.3.0.post6` sdist 的 `clipper.cpp` / `clipper.hpp`） |
| nlohmann/json 3.11.3 | 已内置于 `third_party/nlohmann/json.hpp` |
| miniz 3.0.2 | 已内置于 `third_party/miniz/`（读取 Release 更新包，MIT） |
| microtar 0.1.0 | 已内置于 `third_party/microtar/`（读取模型包，MIT） |

### 编译命令

任选以下方式之一（均会自动将 `paddle_inference.dll`、`phi.dll`、`common.dll`、`mkldnn.dll`、`mklml.dll`、`libiomp5md.dll`、`pdfium.dll` 以及从 VC++ Redistributable 取得的 `vcomp140.dll` 复制至可执行文件同级目录；检测到 `third_party/llama` 时还会复制 `ggml.dll` / `ggml-base.dll` / `libomp.dll` / `llama.dll` / `mtmd.dll`，并把完整后端插件放到 `build\llama\`；检测到 `third_party/cuda/bin` 时复制 CUDA / cuDNN 运行时 DLL）：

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

两个 exe 均以 `/DELAYLOAD:paddle_inference.dll` 链接（`delayimp.lib`；启用原生 VLM 后端时同时 `/DELAYLOAD:llama.dll /DELAYLOAD:mtmd.dll`），启动时不再静态加载推理运行时；首次本地识别前由 `src/runtime_check.h` 做 AVX 与 DLL 预检，把 `0xc0000142` / `0xc000001d` 转成界面 / stderr 上的可读提示。

### 性能分析与并发模型

- **分阶段耗时**：设置环境变量 `SNAP2EXCEL_PROFILE=1` 后，CLI 会把每个阶段的 `load_*` / `run_*` 耗时（毫秒）打印到 stderr：

```bat
set SNAP2EXCEL_PROFILE=1
build\Snap2Excel-PP-cli.exe table.png --models models --out result.xlsx
```

- **oneDNN 开关**：`SNAP2EXCEL_ONEDNN=det|rec|cell|cls|struct|all|none` 可逐模型开启/关闭 oneDNN。默认仅对 **det 与 cell** 开启（Paddle 3.2.2 上二者提速数倍且输出逐位一致：密集表上 det 约 10.5 s → 3.1 s，cell 约 4.1 s → 1.9 s）；**rec 保持关闭**（克隆并行路径比 oneDNN 快），struct 在并发下也略慢。Paddle 3.3.1 的 PIR oneDNN 执行器曾对 det/struct/cell 抛 `ConvertPirAttribute2RuntimeAttribute not support`，该问题在 3.2.2 上不存在，因此运行时版本锁定为 3.2.2。
- **CPU 并发模型**：识别分两条只读 `bgr` 的独立支路——文本支路（检测→识别）与表格支路（分类→结构→单元格）。物理核心 ≥ 4 时两条支路并发执行（表格支路分得一半核心）；文本识别把每个裁剪按原始 `recPreprocessOne` 预处理成单张后，由多个 `Predictor::Clone()` 并行识别，因此结果与串行逐条识别逐位一致。

### 发布前校验

打包前运行：

```bat
python tools\verify_release_bundle.py --dir build
```

它会检查 9 个核心二进制是否齐全、是否均为 AMD64，以及两个 exe 的普通导入表**不含** `paddle_inference.dll`、延迟导入表**包含**它。任一项不通过则退出码非 0，不得打包发布。

> 发布包还必须包含 `pdfium.dll`（PDF 预览 / 渲染 / 文本层）与 llama.cpp 运行时（`ggml.dll`、`ggml-base.dll`、`libomp.dll`、`llama.dll`、`mtmd.dll` 及 `llama\` 后端插件目录，供 VLM 使用）。`verify_release_bundle.py` 目前只校验 Paddle 侧的 9 个核心二进制。

## 2. 默认推荐模型组合（自研 / MinerU v4.4.1 基础版）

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

## 3. 验收与 Golden Test

每次构建、修复或改动模型/前后处理后，需执行逐单元格对比验证：

```bat
rem 1. 先完成构建，确保 build\Snap2Excel-PP-cli.exe 是最新产物
rem 2. 在仓库根目录运行：
python tools\verify_golden.py
```

脚本会对 `verify\` 下的每张图片 / PDF 运行 CLI（固定 `--algorithm self`），把实际结果写到 `out\verify_actual\`，再与 `verify\<图片名>.xlsx` 逐单元格比对；MinerU v4.4.1 与 VLM 算法单独验收。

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

`verify\` 当前包含 6 张 PNG 与 3 个 PDF；其中 `bank_statement_complex_terminal_scan_2p.pdf`（无文本层、红章压字的扫描件）在 `SKIP_STRICT` 中列为人工样例，不计入 8/8。需要额外参数的样例登记在 `IMAGE_ARGS`（加密 PDF 使用 `--pdf-password`，带水印考评表使用 `--enhance-watermark`）。单张图片也可用 `run_golden.bat <图片> <参考.xlsx>` 快速比对。

> `verify\` 下的图片与参考 `.xlsx` 属于本地测试语料（已在 `.gitignore` 中忽略）。详细验收约束见 [AGENTS.md](../AGENTS.md)。

## 4. 项目结构

```text
Snap2Excel-PP/
├── src/
│   ├── engine.h             # Paddle Inference RAII 封装（PIR / inference.json + inference.pdiparams）
│   ├── yaml_lite.h          # 轻量 YAML 解析器（覆盖 inference.yml 所需子集）
│   ├── image_decode.h       # 图片读取与解码（OpenCV 优先，WebP/TIFF 回退 WIC，含 EXIF 方向）
│   ├── win_path.h           # 非 ASCII 路径的宽字符 Win32 I/O
│   ├── runtime_check.h      # 启动前 AVX 指令集与延迟加载 DLL 预检
│   ├── profile.h            # SNAP2EXCEL_PROFILE 分阶段耗时统计
│   ├── models.h             # DB 文本检测、CTC 文本识别、SLANet 表格结构模型及前后处理
│   ├── pipeline.h           # 表格分类、RT-DETR 单元格检测、OCR 流水线、单元格匹配与 HTML 生成
│   ├── preprocess.h         # 可选图像预处理：纯色留白裁剪、深色模式反色、倾斜校正、水印/红章去除
│   ├── wired_grid.h         # 有线表网格线检测、行列聚簇与合并单元格并查集重建
│   ├── pdf_render.h/.cpp    # PDFium 加载、密码打开与高 DPI 页面渲染（预览 + 识别）
│   ├── pdf_text.h/.cpp      # 电子版 PDF 原生文本层 → 表格（全角符号 / 换行 / 单元格定位）
│   ├── pdf_merge.h          # 跨页续表合并、去重表头、过滤页码页脚、CellSpan 重锚定
│   ├── mineru_table.h/.cpp  # MinerU v4.4.1 PP-OCR 表格流水线 C++ 移植（TableMatch / TableRecover / 跨格切分）
│   ├── mineru_vlm.h/.cpp    # MinerU2.5-Pro VLM（llama.cpp / 远程 OpenAI 兼容服务）+ OTSL→HTML
│   ├── recognizer.h/.cpp    # 可复用的端到端识别流水线（CLI 与 GUI 共用，含 PDF / 算法分派）
│   ├── cloud_ocr.h/.cpp     # 可选云端 OCR（PaddleOCR AI Studio 异步任务 API）
│   ├── http_client.h        # WinHTTP 请求封装（云端 OCR 共用）
│   ├── tencent_ocr.h/.cpp   # 腾讯云表格识别 v1/v2/v3（TC3 签名、单元格 → TableResult）
│   ├── model_fetch.h/.cpp   # 模型清单、校验、解包与断点续传（含 MinerU VLM GGUF）
│   ├── mirror_fetch.h/.cpp  # GitHub 镜像测速、分段下载与清单多源校验
│   ├── xlsx.h               # 无依赖 XLSX 写出器（inline string + stored ZIP）
│   ├── main.cpp             # CLI 入口（单张 / 批量 / PDF / 算法 / VLM）
│   └── gui.cpp              # Win32 + Direct2D 图形界面（含 PDF 预览与设置页）
├── resources/
│   ├── models.json          # 模型清单（URL 模板、size、sha256、默认配置、VLM 下载源）
│   ├── pipeline.json        # 流水线生效参数
│   ├── config.json          # 算法 / 模型下拉选项、OCR 来源、更新仓库配置
│   ├── app_version.h        # 版本号唯一来源
│   ├── app.manifest         # UTF-8 活动代码页 / 兼容性清单
│   ├── app.rc / app.ico     # 窗口与可执行文件图标（GUI 与 CLI 共用）
│   └── resource.h           # 资源 ID 定义
├── tools/
│   ├── fetch_models.py      # 下载、校验并解包 Paddle 模型至 ./models
│   ├── fetch_llama.py       # 下载 llama.cpp 运行时 / 头文件 / 导入库与 MinerU VLM GGUF
│   ├── fetch_pdfium.py      # 下载解包 PDFium 至 third_party/pdfium
│   ├── verify_golden.py     # 批量运行 verify/ 语料（含 PDF）并逐单元格比对
│   ├── verify_release_bundle.py # 发布前校验核心二进制完整性与延迟加载导入表
│   ├── compare_xlsx.py      # 逐单元格比对两个 XLSX
│   ├── py_dump.py           # 导出 Python 参考实现的中间结果用于排查对齐
│   └── make_icon.py         # 生成 resources/app.ico
├── guides/                  # 拆分后的详细文档（使用、云端、排障、构建与技术备注）
├── docs/                    # 官网静态页面（GitHub Pages / Cloudflare Pages 发布目录，含 DEPLOY.md）
├── functions/               # Cloudflare Pages Functions（/releases/* 下载中转）
├── scripts/                 # 官网构建与 Release 元数据同步脚本（build-pages.sh）
├── assets/                  # README 与官网展示截图
├── third_party/             # PDFium / Clipper / nlohmann_json / miniz / microtar（及本地下载的 Paddle / OpenCV / llama）
├── CMakeLists.txt           # CMake 构建配置
├── build.bat / build_gui.bat / build_cmake.bat / build_opencv5.bat
├── run_golden.bat           # 单图 Golden 对比脚本
├── uninstall.bat            # 发布包附带卸载脚本
├── wrangler.toml            # Cloudflare Pages 配置
├── AGENTS.md                # 自动化测试与基线约束
├── verify/                  # 本地 Golden 语料（图片 / PDF + 参考 xlsx，git 忽略）
├── out/                     # 构建日志、临时结果与 verify_actual（git 忽略）
├── build/                   # 可执行文件与运行时 DLL（git 忽略）
└── models/                  # 已解包的模型目录（由 fetch_models.py / fetch_llama.py 生成）
```

## 5. 合并单元格修正与 C++/Python 对齐技术备注

### 合并单元格异常兜底策略

`rowspan` / `colspan` 取自结构模型的 `pred_html`；列宽 / 行高不直接使用 `pred_html`（匹配不到 OCR 文本的单元格会被整格丢弃，导致下标错位），而是遍历结构模型 token 流，按每个 `<td` 与 `bbox` 的一一对应关系统计边界坐标。结构模型与单元格检测不一致时，走以下修正：

| 异常 | 修正方式 |
| --- | --- |
| 结构模型漏判 `rowspan`，某行少一列、后续单元格左移 | 行列数仍取自 token；把单元格检测框的边吸附到恰好这么多条网格线，由每个框覆盖的行列范围恢复 `rowspan` / `colspan`。 |
| RT-DETR 把上下相邻两格检测成一个跨行框 | token 结构规整且每格为 1×1 时，若某个检测框与两个以上网格格大半重叠，判定为误合并，改用结构模型 bbox 重建网格。 |
| RT-DETR 在表格范围外多检出一行 | token 各行等宽时，按行中心 y 过滤到结构 bbox 纵向范围内，使检测行与 token 行一一对应，避免整行文字被挤进上一行。 |

### 与 Python 版 PaddleX / MinerU v4.4.1 对齐时的 20 条关键实现细节

以下细节并非精度取舍，任何一处偏差均可能导致 C++ 与 Python 输出不一致：

1. **输入通道顺序差异**：运行时 `det` / `rec` / `struct` 的 `ReadImage` 使用 `BGR`，而 `table_cls` 与 `cell_det` 使用 `RGB`。
2. **`cv::Mat - 0.5` 语义差异**：OpenCV C++ 中 `Mat - 0.5` 仅对首通道生效，需逐像素计算 `(x / 255.0 - 0.5) / 0.5`。
3. **`pyclipper` 坐标截断**：`pyclipper`（Cython `cInt`）会将浮点坐标直接截断为整数，`unclip` 必须使用截断而非四舍五入。
4. **单元格匹配 IoU 分母**：`cells_det_results_reprocessing` 中 IoU 的分母为 OCR 文本框面积，而非单元格面积。
5. **SLANet_plus 坐标缩放**：按 `_get_bbox_scales` 逻辑，非 `SLANet` 时采用 `pad / ratio` 缩放，且 `.astype(int)` 为截断取整。
6. **首尾空行清理**：`SLANet_plus` 可能多预测 `<tr><td colspan="7"></td></tr>`，导出前按 `pipeline.json` 中的 tag 规则剔除。
7. **合并单元格与几何**：`rowspan` / `colspan` 取自 `pred_html`；列宽 / 行高遍历结构模型 token 流按 `<td` 与 `bbox` 一一对应统计边界坐标。
8. **结构模型漏判 rowspan 时的修正**：检测到 token 各行宽度不一致时，改用单元格检测框重建网格；行列数取自 token，把检测边吸附到网格线后由框覆盖范围恢复 `rowspan` / `colspan`；文字按“OCR 框面积 70% 落在格内”归位。
9. **单元格检测框误合并时的修正**：token 结构规整且每格为 1×1 时，若某检测框与两个以上网格格大半重叠，判定为误合并，改用结构模型 bbox 重建网格。
10. **检测框多出一行导致整行丢失时的修正**：当 token 各行等宽、且按行中心 y 落在结构 bbox 纵向范围内筛选后，检测行数恰好等于 token 行数时，改为与 token 一一对应（丢弃范围外的行），不再走 `mapAndGetMax` 重排。该分支与上一条互斥。
11. **RT-DETR 多类型输出**：第二路输出（box 数量）为 `int64`，读取张量时需按 dtype 分派，不可统一按 `float32` 解析。
12. **Paddle 3.2.2 新 IR 配置**：必须显式开启 `EnableNewIR`、`EnableNewExecutor` 与 `SetOptimizationLevel(3)`，否则加载 PIR 模型会触发 `memory_optimize_pass` 报错。
13. **非 ASCII（中文）路径**：所有文件读写都经 `src/win_path.h` 的宽字符 Win32 API，不依赖进程代码页；OpenCV `imread` 改为读入字节后 `imdecode`；Paddle 用 `SetProgFile` / `SetParamsFile` 并传入 `CP_ACP` 编码的路径（两参数 `SetModel` 在 ANSI 编码的路径上会 fastfail，`SetModelBuffer` 在此预编译包中对 PIR 模型会段错误）；CLI 的 `argv` 按 `CP_ACP` 转成 UTF-8。程序仍内嵌 `<activeCodePage>UTF-8</activeCodePage>` manifest（Windows 10 1803+ 生效），此时 `CP_ACP` 即 UTF-8，上述转换退化为无操作。
14. **WebP / TIFF 解码回退**：随包 OpenCV 5.0.0 只编译了 JPEG / PNG 解码器（`cvconfig.h` 中无 `HAVE_TIFF` / `HAVE_WEBP`），而 GUI 预览走 WIC，能显示 WebP / TIFF。`src/image_decode.h` 在 `imdecode` 返回空时回退到 WIC（`IWICImagingFactory` + `GUID_WICPixelFormat24bppBGR`），并按 `System.Photo.Orientation` 应用 EXIF 方向；解码线程自行调用 `CoInitializeEx(COINIT_MULTITHREADED)`（`RPC_E_CHANGED_MODE` 时不反初始化）。
15. **超宽 / 密集（有线）表的结构重建**：`SLANet_plus` 会把输入长边缩放到 488 px，对宽表或长页会合并行或丢列。OCR 文本行数 ≥ 6 时即尝试用原图分辨率重建结构：`src/wired_grid.h` 融合中性色与局部自适应阈值提取横 / 竖框线掩码，投影聚簇得到行列线，用并查集还原合并单元格，并复用整图 OCR 框按 70% 面积规则归位。只有行数或列数恢复至少 +2、合并区域为严格矩形且匹配框数与字符总量不低于原结果 95% 时才替换；CV 提线失败时在满足条件的有线表上回退到按竖线分栏拼接。
16. **高分辨率扫描的检测分辨率**：文本检测长边默认 960，长边超过 1600 px 时改用 1440，避免 A4 扫描缩小后漏检单字符数字，同时把 det 激活内存峰值控制在约 1.2–1.7 GB。
17. **跨列线文本框的切分**：长边 > 1600 px 的高分辨率页上，紧贴竖框线的两列文字被 DB 连成一个多边形时，用线掩码找出框内覆盖高度 ≥ 80% 的真实竖线，在两侧均有墨迹时切开分别识别（合并单元格内无画线，不会被切）。
18. **MinerU 基础版对齐**：`src/mineru_table.cpp` 按 MinerU v4.4.1 的 `PaddleTable` / `TableMatch` / `TableRecover` 移植：`SLANet_plus` 输出经 `adapt_slanet_plus` 还原逻辑点；有线表执行 `match_ocr_cell`（含跨格 OCR 切分）、`fill_blank_rec`、`sorted_ocr_boxes` / `gather_ocr_list_by_row` 与 `plot_html_table`；单元格内多行文本按 CJK / 拉丁 / 数字词边界规则拼接（对应 `table_text.py`）。
19. **MinerU VLM**：`src/mineru_vlm.cpp` 移植 MinerU2.5 的 OTSL→HTML 与 Layout Detection 解析。PDF 页先跑布局检测定位所有表格与旋转角，再逐表识别；图片直接做表格识别。默认使用进程内 llama.cpp + mtmd 后端，也可管理 `llama-server.exe` 子进程或改走远程 OpenAI 兼容接口；VLM 使用全部物理 P 核，GPU 通过 Vulkan / CUDA 卸载，初始化失败自动回退 CPU。
20. **PDF 文本层与跨页合并**：电子版 PDF 通过 PDFium 逐页提取字符与坐标，按行列聚类成表格，保留全角符号与换行；扫描件无文本层时回退渲染 + OCR。跨页合并按表头相似度去重（支持两行合并表头与单字噪声），过滤页码 / 打印时间页脚，并把 `CellSpan` 的 `anchorRow` 重锚定到合并后的行号；结构不兼容的表保留为独立工作表，避免破坏列。
