# Snap2Excel-PP

![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6) ![C++](https://img.shields.io/badge/C%2B%2B-Win32%20%2F%20Direct2D-00599C) ![Paddle Inference](https://img.shields.io/badge/Paddle%20Inference-3.3.1%20FP32-2932E1) ![OpenCV](https://img.shields.io/badge/OpenCV-5.0.0-5C3EE8) ![License](https://img.shields.io/badge/License-Apache%202.0-green)

**Snap2Excel-PP** 是一款基于 Paddle Inference C++ 实现的离线表格图片识别工具。输入表格图片或剪贴板截图，即可输出与 PaddleX / PaddleOCR 逐单元格完全一致的 Excel（`.xlsx`）文件，同时支持一键写入 WPS 或复制为 TSV。项目提供原生 Win32 + Direct2D 图形界面（`Snap2Excel-PP.exe`）与命令行工具（`Snap2Excel-PP-cli.exe`），零 Python 运行时依赖。

| 亮色模式 | 暗色模式 |
| --- | --- |
| ![Snap2Excel-PP 图形界面（亮色）](assets/screenshot-light.png) | ![Snap2Excel-PP 图形界面（暗色）](assets/screenshot-dark.png) |

## 核心特性

- **与 Python 端逐单元格对齐**：基于 Paddle Inference 3.3.1 C++（FP32，无 ONNX 转换、无量化），前后处理与 `paddlex 3.8.0` 的 `TableRecognitionPipelineV2` 逐行对齐，并采用同版本 OpenCV 5.0.0 保证轮廓、`minAreaRect` 与 `unclip` 数值一致。
- **开箱即用的 Fluent 风格界面**：Mica / Acrylic 材质背景、自绘标题栏与圆角控件、进度环动画、Direct2D 可滚动结果表；自动跟随系统浅色/深色主题，支持每显示器 DPI 缩放与窗口置顶。
- **高效输入与多种导出**：支持拖拽图片、文件打开或 `Ctrl+V` 直接粘贴截图（支持 PNG / JPG / BMP / WebP）；识别结果支持 **导出 XLSX**、**写入 WPS** 与 **复制表格 (TSV)**。
- **保留合并单元格与版面比例**：结构模型预测的 `rowspan` / `colspan` 会写入 XLSX 的合并区域、WPS 的合并单元格以及复制时的 HTML 表格；列宽 / 行高按结构模型给出的单元格几何还原，导出结果与截图版式基本一致。
- **全局快捷键 + 系统托盘**：在任意程序中按 `Ctrl+Win+V`，即可把剪贴板里最新的图片识别成表格并**自动复制到剪贴板**，直接粘贴进 Excel / WPS；关闭主窗口时可选择**最小化到托盘**在后台继续运行，或**完全退出**。
- **默认完全离线，按需扩展云端**：本地默认离线运行；也可将文本检测与识别切换至百度 AI Studio 云端 PP-OCRv6 / PP-OCRv5 API，同时保留本地表格结构与单元格检测。
- **支持命令行与自动化**：内置无依赖 XLSX 写出器，CLI 与 GUI 均支持脚本化批量调用。

## 系统要求

Windows 10 1803+ / Windows 11 x64。程序**自带全部运行时依赖**（`paddle_inference.dll`、`phi.dll`、`mkldnn.dll`、`common.dll`、`mklml.dll`、`libiomp5md.dll`、`vcomp140.dll`），解压即用，**无需安装 Visual C++ 运行库**。其中 `vcomp140.dll` 是 `mkldnn.dll` 依赖的 OpenMP 运行时，随包分发可避免系统运行库缺失或版本不符时启动失败（`0xc0000142`，`STATUS_DLL_INIT_FAILED`）。

## 快速开始

### 1. 准备模型

**图形界面（GUI）无需手动准备模型**：首次点击「开始识别」时，会按 `resources/models.json` **按需下载**——只取当前下拉所选的表格结构 / 检测 / 识别模型，以及必需的表格分类模型；单元格检测模型要等图片分类出「有线 / 无线」后，**只下载实际用到的那一个**，不会两个都下。每个包都校验文件大小与 SHA-256 后解包到可执行文件同级目录的 `models\<id>\`，界面顶部显示进度。下载失败会提示网络问题。

如需离线、批量预下载，或给 CLI 使用，可运行脚本（按同一份清单下载、校验、解包至 `./models`）：

```bat
python tools\fetch_models.py
```

**模型配置与自动更新**：下拉框选项与 OCR 来源由 `resources/config.json` 定义，模型清单（下载地址 / 大小 / SHA-256）由 `resources/models.json` 定义；两者构建时内嵌进 exe 作为默认值。每次启动时 GUI 会在后台静默检查本仓库 GitHub **最新 Release** 中的 `config.json` / `models.json`（仅版本号更高才下载），保存到 exe 同目录，**下次启动生效**；网络失败不影响使用。发布此类更新时：修改对应 JSON、递增 `version`，并在 GitHub Release 附件中附上 `config.json` / `models.json` 即可。

**软件本体自动更新**：当前应用版本 **1.0.1**（见 exe 文件属性 / 窗口标题）。启动时还会检查最新 Release 的 `update.json`（文件名可在 `config.json` 的 `github.software.manifest` 中修改），格式为：

```json
{ "version": "1.0.1", "zip": "Snap2Excel-PP-win64.zip", "sha256": "<zip 的 sha256>" }
```

若 `version` 高于当前版本，则下载该 zip、校验 SHA-256、解包到 `update\staging\`；**正常退出时**会自动生成的小脚本把 exe / dll 覆盖到程序目录，下次启动即为新版本（不中断当前使用，也无需手动替换运行中的 exe）。发布新版时：把 exe + dll 打成 zip（可含一层顶层文件夹，会被自动展平）、把 `version` 与 zip 的 `sha256` 写进 `update.json`，作为同一 Release 的附件上传即可。

**更新提醒**：发现新版本并暂存后会立即提示；之后只要窗口在托盘里，每次最小化到托盘（每次会话首次）会弹出「新版本 X 已就绪」的气泡，托盘右键菜单也会把该条显示为「新版本 X 已就绪（退出后更新）」，点击即可手动重新检查。窗口正常显示时不再弹气泡通知，只在窗口内顶部的信息条提示。

**断点续传**：模型包与更新 zip 的下载都支持中断续传——网络中断、取消或关闭程序后，已下载的部分会保留在磁盘上，下次（包括重启后）从断点继续，而不是从头再来。续传使用 HTTP `Range` 请求；若服务器不支持（返回 200 而非 206），会自动丢弃残缺文件从头下载。续传后仍会做完整的大小与 SHA-256 校验，校验不通过则删除并从头重下一次。

### 2. 使用图形界面（GUI）

```bat
build\Snap2Excel-PP.exe --models models
```

> 未指定 `--models` 时，程序会依次查找可执行文件同级目录的 `models\` 以及上一级目录的 `models\`（即仓库根目录）。

**基本操作：**

1. 点击 **打开图片**、**粘贴截图**（`Ctrl+V`），或直接将图片拖入中间预览区。
2. 在左侧「模型配置」中按需调整模型组合（可随时点击 **恢复推荐方案** 重置为默认配置）。
3. 点击 **开始识别**，结果表格将实时显示在右侧区域。
4. 点击 **导出 XLSX**、**写入 WPS** 或 **复制表格 (TSV)** 获取结果。

> **后台快速识别**：在任意程序中按 `Ctrl+Win+V`（全局快捷键），程序会读取剪贴板里最新的图片，识别完成后自动把表格（TSV）复制到剪贴板并弹出托盘通知，此时直接在 Excel / WPS 中 `Ctrl+V` 即可。窗口最小化到托盘时同样有效。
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
| ⚙ 设置 | 打开「快捷键设置」：自定义或清空所有全局与应用内快捷键，支持一键恢复默认（也可从托盘右键菜单进入） |
| ⓘ 关于 | 打开项目的 GitHub 仓库页面 |

**常用快捷键：**

| 默认快捷键 | 作用 |
| --- | --- |
| `Ctrl+O` | 打开图片 |
| `Ctrl+V` | 粘贴剪贴板截图（未聚焦输入框时） |
| `F5` | 开始识别 |
| `Esc` | 取消识别 / 关闭下拉框 / 取消选中单元格 |
| `Ctrl+S` | 导出 XLSX |
| `Ctrl+C` | 复制选中单元格；未选中时复制整张表格 (TSV) |
| `Ctrl+T` | 聚焦云端 Token 输入框 |
| `Ctrl+Win+V` | **全局**：识别剪贴板最新图片，完成后自动复制表格到剪贴板，可直接粘贴进 Excel / WPS（任意程序可用，含托盘后台运行） |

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

**批量识别**：一次传入多张图片（或用 `--list` 指定路径清单），模型只加载一次，省去每张图片 1.4–2.2 s 的初始化时间：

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

### 4. 卸载

发布包内附带 `uninstall.bat`，将其与程序放在同一目录下双击运行即可卸载。它会：

- 结束正在运行的 `Snap2Excel-PP.exe` / `Snap2Excel-PP-cli.exe`；
- 删除注册表项 `HKCU\Software\PPTableOCR`（云端 Token 等用户设置）；
- 删除用户缓存 `%LOCALAPPDATA%\PPTableOCR`（如存在）；
- 删除程序所在目录（含已下载的模型与更新暂存文件）。

如需保留模型以便日后重装，可先备份程序目录下的 `models\`。

## 默认推荐模型组合

以下组合经过逐单元格一致性验证，为程序默认配置：

| 模块 | 模型 / 配置 |
| --- | --- |
| 表格结构识别 | `SLANet_plus` |
| 文本检测 | `PP-OCRv6_medium_det`（960 / max / thresh 0.3 / box_thresh 0.4 / unclip 1.5） |
| 文本识别 | `PP-OCRv6_small_rec` |
| 表格分类 | `PP-LCNet_x1_0_table_cls` |
| 单元格检测 | `RT-DETR-L_wired/wireless_table_cell_det`（threshold 0.3，NMS IoU 0.3） |
| 文档方向 / 矫正 / 版面 | 关闭 |
| MKLDNN | 关闭 |

## 云端识别（可选）

默认完全离线。如需使用云端文本识别，可在 GUI 的 **文本来源** 中选择 `云端 PP-OCRv6` 或 `云端 PP-OCRv5`，或在 CLI 中传入 `--cloud` 参数。该模式仅将**文本检测 + 文本识别**替换为 PaddleOCR AI Studio 异步任务 API，表格结构、表格分类与单元格检测仍在本地执行。

1. 前往 [AI Studio 访问令牌](https://aistudio.baidu.com/account/accessToken) 获取 Token。
2. **GUI 配置**：切换至云端模式后，模型配置区会显示「云端 Token」输入框。粘贴后点击 **保存 Token** 或按 `Enter`（支持右侧眼睛图标切换掩码，按 `Ctrl+T` 可快速聚焦）。Token 通过 Windows DPAPI 加密保存于 `HKCU\Software\PPTableOCR`，仅当前用户可解密；若未保存则自动回退读取环境变量 `PADDLEOCR_TOKEN`。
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
- **测试范围**：云端结果不保证与本地 Golden Test 逐格一致，`run_golden.bat` 仅针对本地模型。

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
| 导出失败 / cannot write xlsx | 目标路径不可写、文件被 Excel/WPS 占用 | 关闭已打开的同名文件，或换保存位置 |

> 提示：CLI 现在会把异常打印到 stderr 并返回 `1`。旧版本中这类异常未被捕获，进程会以 `0xC0000409` 直接终止且没有任何输出，排查时容易误以为是程序崩溃。

## 从源码构建

### 依赖准备

构建依赖位于 `third_party/` 目录：

| 依赖 | 说明 / 来源 |
| --- | --- |
| Paddle Inference 3.3.1 (Windows CPU, VS2019 x64) | [paddle_inference.zip](https://paddle-inference-lib.bj.bcebos.com/3.3.1/cxx_c/Windows/CPU/x86-64_avx-mkl-vs2019/paddle_inference.zip) |
| OpenCV 5.0.0 静态库（`core`/`geometry`/`imgproc`/`imgcodecs`） | 运行 `build_opencv5.bat <OpenCV 5.0.0 源码目录>` 构建至 `third_party/opencv5_install` |
| Clipper 6.4.2 | 来自 `pyclipper 1.3.0.post6` sdist 的 `clipper.cpp` / `clipper.hpp` |
| nlohmann/json 3.11.3 | 单头文件 |
| miniz 3.0.2 | 读取 Release 更新包（deflate zip），MIT |
| microtar 0.1.0 | 读取模型包（未压缩 ustar tar），MIT |

### 编译命令

任选以下方式之一（均会自动将 `paddle_inference.dll`、`phi.dll`、`common.dll`、`mkldnn.dll`、`mklml.dll`、`libiomp5md.dll` 以及从 VC++ Redistributable 取得的 `vcomp140.dll` 复制至可执行文件同级目录）：

```bat
rem 方式 1：直接使用 MSVC 命令行脚本
build.bat        rem 构建 CLI -> build\Snap2Excel-PP-cli.exe
build_gui.bat    rem 构建 GUI -> build\Snap2Excel-PP.exe

rem 方式 2：使用 CMake（Ninja + cl）一次性构建两个目标
build_cmake.bat
```

> 构建脚本以脚本所在目录为根、使用相对路径，无需修改任何路径。若未自动找到 MSVC 工具链，请在 **Developer Command Prompt** 中运行，或设置环境变量 `VCVARS64` 指向 `vcvars64.bat` 的完整路径。

## 验收与 Golden Test

```bat
run_golden.bat <图片> <参考.xlsx>
```

脚本用给定图片运行 CLI 完成识别，并调用 `tools/compare_xlsx.py` 与参考 XLSX 逐单元格比对，`EXITCODE=0` 表示完全一致：

```text
N rows x M cols, 0 mismatched cell(s)
```

CPU 单张端到端耗时约 **11 s**（引擎初始化约 **1.4–2.2 s**）。

## 项目结构

```text
Snap2Excel-PP/
├── src/
│   ├── engine.h           # Paddle Inference RAII 封装（PIR / inference.json + inference.pdiparams）
│   ├── yaml_lite.h        # 轻量 YAML 解析器（覆盖 inference.yml 所需子集）
│   ├── image_decode.h     # 图片读取与解码（OpenCV 优先，WebP/TIFF 回退 WIC，含 EXIF 方向）
│   ├── models.h           # DB 文本检测、CTC 文本识别、SLANet 表格结构模型及前后处理
│   ├── pipeline.h         # 表格分类、RT-DETR 单元格检测、OCR 流水线、单元格匹配与 HTML 生成
│   ├── recognizer.h/.cpp  # 可复用的端到端识别流水线（CLI 与 GUI 共用）
│   ├── cloud_ocr.h/.cpp   # 可选云端 OCR（PaddleOCR AI Studio 异步任务 API）
│   ├── xlsx.h             # 无依赖 XLSX 写出器（inline string + stored ZIP）
│   ├── main.cpp           # CLI 入口（单张 / 批量）
│   └── gui.cpp            # Win32 + Direct2D 图形界面
├── resources/
│   ├── models.json        # 模型清单（URL 模板、size、sha256、默认配置）
│   ├── pipeline.json      # 流水线生效参数
│   ├── app.rc / app.ico   # 窗口与可执行文件图标（GUI 与 CLI 共用，由 tools/make_icon.py 生成）
│   └── resource.h         # 资源 ID 定义
├── tools/
│   ├── fetch_models.py    # 下载、校验并解包模型至 ./models
│   ├── compare_xlsx.py    # 逐单元格比对两个 XLSX（Golden Test）
│   ├── py_dump.py         # 导出 Python 参考实现的中间结果用于排查对齐
│   └── make_icon.py       # 生成 resources/app.ico
├── assets/                # README 展示截图
├── third_party/           # Paddle Inference / OpenCV / Clipper / nlohmann_json / miniz / microtar
└── models/                # 已解包的模型目录（由 fetch_models.py 生成）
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
12. **Paddle 3.3.1 新 IR 配置**：必须显式开启 `EnableNewIR`、`EnableNewExecutor` 与 `SetOptimizationLevel(3)`，否则加载 PIR 模型会触发 `memory_optimize_pass` 报错。
13. **非 ASCII（中文）路径**：所有文件读写都经 `src/win_path.h` 的宽字符 Win32 API，不依赖进程代码页；OpenCV `imread` 改为读入字节后 `imdecode`；Paddle 用 `SetProgFile` / `SetParamsFile` 并传入 `CP_ACP` 编码的路径（两参数 `SetModel` 在 ANSI 编码的路径上会 fastfail，`SetModelBuffer` 在此预编译包中对 PIR 模型会段错误）；CLI 的 `argv` 按 `CP_ACP` 转成 UTF-8。程序仍内嵌 `<activeCodePage>UTF-8</activeCodePage>` manifest（Windows 10 1803+ 生效），此时 `CP_ACP` 即 UTF-8，上述转换退化为无操作。
14. **WebP / TIFF 解码回退**：随包 OpenCV 5.0.0 只编译了 JPEG / PNG 解码器（`cvconfig.h` 中无 `HAVE_TIFF` / `HAVE_WEBP`），而 GUI 预览走 WIC，能显示 WebP / TIFF。若识别阶段只调用 `cv::imdecode`，用户会看到预览正常、识别却报「无法读取图片」。`src/image_decode.h` 在 `imdecode` 返回空时回退到 WIC（`IWICImagingFactory` + `GUID_WICPixelFormat24bppBGR`），并按 `System.Photo.Orientation` 应用 EXIF 方向，与 OpenCV 的默认行为一致。WIC 需要 COM，GUI 的工作线程未初始化 COM，因此解码时用 `CoInitializeEx(COINIT_MULTITHREADED)` 自行初始化（`RPC_E_CHANGED_MODE` 时不反初始化）。

</details>

## 许可证

本项目采用 [Apache License 2.0](LICENSE) 开源许可。
