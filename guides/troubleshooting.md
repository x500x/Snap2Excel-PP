# 系统要求与常见报错排查

## 系统与硬件要求

Windows 10 1803+ / Windows 11 x64。程序**自带全部运行时依赖**（`paddle_inference.dll`、`phi.dll`、`mkldnn.dll`、`common.dll`、`mklml.dll`、`libiomp5md.dll`、`vcomp140.dll`、`pdfium.dll`、`ggml.dll`、`ggml-base.dll`、`libomp.dll`、`MSVCP140.dll`、`VCRUNTIME140.dll`、`VCRUNTIME140_1.dll`，以及 VLM 用的 `llama.dll` / `mtmd.dll` 与 `llama\` 后端目录），解压即用，**无需安装 Visual C++ 运行库**。其中 `vcomp140.dll` 是 `mkldnn.dll` 依赖的 OpenMP 运行时；`pdfium.dll` 与 `ggml.dll` 是 exe 的普通导入，缺失会导致程序无法启动。

- **本地识别硬件要求**：CPU 必须支持 **AVX 指令集**（2011 年后的 Intel / AMD 处理器基本都支持）。在虚拟机 / 云桌面 / 远程桌面上运行时，需要在宿主机或虚拟化平台**开启 AVX（及 XSAVE）透传**，否则本地推理引擎无法加载。仅使用腾讯云识别图片时不需要 AVX，也不需要本机推理 DLL；识别 PDF 仍需 `pdfium.dll` 在本地渲染页面。
- **OCR 推理设备**：官方小体积主包内置 **CPU 版** Paddle Inference；GUI 的「OCR 推理设备」可选自动 / 仅 GPU / 仅 CPU。选择「仅 GPU（CUDA）」需要解压 `Snap2Excel-PP-cuda-ocr.zip`（GPU 版 Paddle + CUDA 11.8 / cuDNN 8.9），或直接使用 `Snap2Excel-PP-win64-cuda-full.zip`；否则会提示内置的是 CPU 版 Paddle。
- **VLM 硬件要求（MinerU Standard / Advanced）**：CPU 模式同样要求 AVX；GPU 加速可选，支持 Vulkan 与 CUDA，显存不足或驱动不支持时自动回退 CPU。VLM 权重（Q8_0 约 1.2 GB）首次使用时下载，CPU 推理建议至少 8 GB 可用内存。可选 `Snap2Excel-PP-cuda-vlm.zip` 为 VLM 提供 CUDA 后端；`Snap2Excel-PP-cuda-ocr.zip` 为 OCR / 表格模型提供 GPU 版 Paddle。

### 企业版与受控环境注意事项

- 请先把整个 zip **完整解压**到本地英文路径（不要从压缩包预览窗口直接双击运行，也不要只复制 exe）。
- 若 zip 来自浏览器下载，解压前右键 zip → 属性 → 勾选**解除锁定**；或解压后对目录执行 `Get-ChildItem -Recurse | Unblock-File`（清除 MotW 下载锁定）。
- 若开启了 **Exploit Protection（CIG / ACG）**、AppLocker / WDAC，或安装了企业杀毒 / EDR，请把程序目录加入信任白名单，否则未签名的推理 DLL 可能被拦截。
- 本地推理组件被拦截或缺失时，程序**仍可正常打开**（`paddle_inference.dll`、`llama.dll`、`mtmd.dll` 均为延迟加载），点击「开始识别」会在信息条显示具体原因（缺哪个 DLL、是否缺 AVX、是否被策略拦截），此时可改用腾讯云识别。

## 常见失败与原因

识别流程抛出的错误会原样显示在界面顶部信息条（`识别失败：<原因>`），CLI 则输出到 stderr 并以退出码 `1` 结束。下面按失败点说明具体原因与处理办法。

### 无法读取图片

读取与解码在 `src/recognizer.cpp` 的「读取图片」阶段完成，失败时抛出 `无法读取图片：<原因>`：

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
| 请先在「云端 Token」中填写访问令牌 | 选择云端 OCR 但未配置 Token | 见 [云端识别配置](cloud-ocr.md)，或改用本地模型 |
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
| 缺少 llama.cpp 运行时（llama.dll / mtmd.dll / ggml*.dll） | 发布包不完整，或只复制了 exe | 完整解压发布包（含 `llama\` 目录）；或改用自研 / MinerU v4.4.1 基础版 / 腾讯云 |
| 扫描件红章压字导致个别单元格不一致 | 红色业务章不透明覆盖交易文字，底层笔画已丢失 | 无法通过 OCR 恢复；保留原扫描件或向出具方索取电子版 |
| 导出失败 / cannot write xlsx | 目标路径不可写、文件被 Excel/WPS 占用 | 关闭已打开的同名文件，或换保存位置 |
| 当前 CPU 或虚拟机未启用 AVX 指令集… | 处理器无 AVX，或虚拟机 / 云桌面未开启 AVX 透传 | 换支持 AVX 的设备，或在虚拟化平台开启 AVX；也可改用腾讯云识别 |
| 程序目录缺少本地推理组件 `<dll>` | 未完整解压，或只复制了 exe | 完整解压发布包（两个 exe + 全部 DLL + `llama\` 目录）后重试 |
| 本地推理组件 `<dll>` 初始化失败（0xc0000142） | 企业安全策略（AppLocker / WDAC / 杀软 / EDR）拦截未签名 DLL，或 MotW 未解除 | 解除下载锁定，把程序目录加入白名单；或改用腾讯云识别 |
| 本地推理组件 `<dll>` 加载时崩溃（异常码 0x…） | 驱动 / 硬件异常或安全软件 Hook 导致 DLL 初始化崩溃 | 更新驱动；把程序目录加入安全软件白名单 |
| 本地推理组件 `<dll>` 的依赖文件缺失（错误 126） | 发布包不完整 | 重新下载并完整解压 |
| 本地推理组件 `<dll>` 与当前程序架构不符（错误 193） | 混入了 32 位 DLL | 使用 win64 发布包，勿替换 DLL |

> 提示：CLI 会把异常打印到 stderr 并返回 `1`。旧版本中这类异常未被捕获，进程会以 `0xC0000409` 直接终止且没有任何输出，排查时容易误以为是程序崩溃。
