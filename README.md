# table_rec — PaddleOCR 表格识别 C++ 工具

纯 C++ 实现：输入一张表格图片，输出逐单元格与 PaddleX/PaddleOCR 完全一致的 XLSX。
提供命令行工具 `table_rec` 和 Win32 + Direct2D 图形界面 `table_rec_gui`。

- 推理：Paddle Inference C++（`libpaddle_inference`，FP32，无 ONNX、无量化）
- 前/后处理：与 `paddlex 3.8.0` 的 `TableRecognitionPipelineV2` 逐行对齐
- 图像处理：OpenCV 5.0.0（与 Python 端 `cv2` 同版本，保证轮廓/`minAreaRect`/`unclip` 数值一致）

## 验收结果

对 `<redacted-path>` 的输出与 `<redacted-path>`：

```
16 rows x 7 cols, 0 mismatched cell(s)
```

CPU 单张端到端约 11 s（初始化约 1.4–2.2 s）。

## 目录

```
src/
  engine.h        Paddle Inference 的 RAII 封装（PIR / inference.json + inference.pdiparams）
  yaml_lite.h     只解析 inference.yml 用到的 YAML 子集
  models.h        DB 文本检测、CTC 文本识别、SLANet 表格结构模型（含前后处理）
  pipeline.h      表格分类、RT-DETR 单元格检测、OCR 流水线、单元格↔文本匹配、HTML 生成
  recognizer.h/.cpp  可复用的端到端流水线（CLI 与 GUI 共用）
  cloud_ocr.h/.cpp   可选云端 OCR（PaddleOCR AI Studio 异步任务 API）
  xlsx.h          无依赖的 XLSX 写出器（inline string + stored ZIP）
  main.cpp        CLI 入口
  gui.cpp         Win32 + Direct2D 图形界面
resources/
  models.json     模型清单（URL 模板、size、sha256、默认项）
  pipeline.json   实际生效的流水线参数
  app.rc/app.ico  窗口与 exe 图标（app.ico 由 tools/make_icon.py 生成）
  resource.h      图标资源 ID
tools/
  fetch_models.py   下载 + 校验 + 解包模型到 ./models
  compare_xlsx.py   逐单元格比对两个 xlsx（golden test）
  py_dump.py        导出 Python 参考实现的中间结果
  make_icon.py      生成 resources/app.ico（圆角蓝底 + 白色表格网格）
third_party/        Paddle Inference / OpenCV / Clipper（见下）
models/             已解包的模型（由 fetch_models.py 生成）
```

## 构建

依赖已放在 `third_party/`：

| 依赖 | 来源 |
| --- | --- |
| Paddle Inference 3.3.1 (Windows CPU, VS2019 x64) | `https://paddle-inference-lib.bj.bcebos.com/3.3.1/cxx_c/Windows/CPU/x86-64_avx-mkl-vs2019/paddle_inference.zip` |
| OpenCV 5.0.0 静态库（core/geometry/imgproc/imgcodecs） | 由 `build_opencv5.bat` 从 5.0.0 源码构建到 `third_party/opencv5_install` |
| Clipper 6.4.2 | pyclipper 1.3.0.post6 sdist 内的 `clipper.cpp/.hpp` |
| nlohmann/json 3.11.3 | 单头文件 |

两种方式任选：

```bat
rem 1) 直接用 MSVC 命令行
build.bat        rem 构建 CLI -> build\table_rec.exe
build_gui.bat    rem 构建 GUI -> build\table_rec_gui.exe

rem 2) CMake（Ninja + cl），一次构建两个目标
build_cmake.bat
```

两者都会把 Paddle 运行时 DLL（`paddle_inference.dll`、`phi.dll`、`common.dll`、`mkldnn.dll`、`mklml.dll`、`libiomp5md.dll`）复制到可执行文件旁。

## 准备模型

```bat
python tools\fetch_models.py
```

脚本按 `resources/models.json` 下载官方 tar 包（未压缩 tar），校验 size + sha256 后解包到 `models/<id>/`。

## 运行

命令行：

```bat
build\table_rec.exe <图片> --models models --out 结果.xlsx
```

图形界面：

```bat
build\table_rec_gui.exe --models models
```

界面采用 Fluent 风格：Mica/Acrylic 背景、自绘标题栏、自绘圆角下拉框与按钮（含 hover/pressed）、进度环动画、D2D 自绘可滚动结果表，自动跟随系统浅色/深色主题并支持每显示器 DPI。
左侧选择模型组合（「恢复最优方案」回到默认），右侧拖入或打开图片后点「开始识别」，结果表格显示在下方，点「导出 XLSX」保存。
预览区和结果表随窗口缩放；未指定 `--models` 时依次查找可执行文件旁的 `models\` 和其上一级目录的 `models\`（即 `build\` 所在仓库根目录）。

GUI 也支持脚本化调用，便于自动化测试：

```bat
build\table_rec_gui.exe --models models --image 图片.png --run 1 --export 结果.xlsx
```

`--export` 会在识别成功后写出 xlsx 并自动退出。

默认模型组合（已验证最优）：

| 模块 | 模型 |
| --- | --- |
| 表格结构 | SLANet_plus |
| 文本检测 | PP-OCRv6_medium_det（960 / max / thresh 0.3 / box_thresh 0.4 / unclip 1.5） |
| 文本识别 | PP-OCRv6_small_rec |
| 表格分类 | PP-LCNet_x1_0_table_cls |
| 单元格检测 | RT-DETR-L_wired/wireless_table_cell_det（threshold 0.3，NMS IoU 0.3） |
| 文档方向/矫正/版面 | 关闭 |
| MKLDNN | 关闭 |

## 云端识别（可选）

默认完全离线。也可以在 GUI 的「文本来源」里选择 `云端 PP-OCRv6` / `云端 PP-OCRv5`，
或用 CLI 的 `--cloud`，把**文本检测 + 文本识别**换成 PaddleOCR AI Studio 的异步 API；
表格结构、表格分类、单元格检测仍然在本地运行。

1. 在 [AI Studio 访问令牌](https://aistudio.baidu.com/account/accessToken) 获取 Token。
2. GUI：把「文本来源」切到云端后，模型配置里会出现「云端 Token」输入框（本地模式不显示）。
   粘贴令牌后点「保存 Token」或按 `Enter`；输入框右侧的眼睛图标可切换掩码，`Ctrl+T` 可快速聚焦输入框。
   Token 会用 Windows DPAPI 加密后保存在当前用户注册表（`HKCU\Software\PPTableOCR`），
   仅当前用户可解密。也可以用 `PADDLEOCR_TOKEN` 环境变量提供，GUI 会先读保存的 Token，
   再回退到环境变量。
3. CLI / GUI 脚本化模式使用环境变量：

   ```bat
   set PADDLEOCR_TOKEN=你的token
   build\table_rec.exe 图片.png --models models --cloud PP-OCRv6 --out 结果.xlsx
   build\table_rec_gui.exe --models models --image 图片.png --cloud PP-OCRv6 --run 1 --export 结果.xlsx
   ```

注意：

- PP-OCRv6 对相邻表头文本的切分通常优于 PP-OCRv5；实测同一张图，PP-OCRv6 云端 +
  本地结构可与 golden 逐格一致，PP-OCRv5 会把相邻表头粘成一行。
- PP-OCRv6 高峰时段可能长时间排队（提交返回 `10010`，或任务长时间 `pending`）。
  客户端会短暂重试并显示排队状态，可随时取消；10 分钟未完成会提示改用 PP-OCRv5 或本地。
- 每个模型每日 20000 页配额；本地上传单文件 ≤ 50 MB；队列满/超配额返回 429。
- 图片会上传至百度 AI Studio，请勿用于敏感数据。
- 云端结果不保证与本地 golden test 逐格一致；`run_golden.bat` 仍然只跑本地模型。

## Golden test

```bat
run_golden.bat
```

对固定图片运行，并调用 `tools/compare_xlsx.py` 与参考文件逐单元格比较，`EXITCODE=0` 表示完全一致。

## 与 Python 对齐时踩到的坑（实现备注）

这些是实现细节，不是精度损失，但任何一处写错都会让结果不一致：

1. **通道顺序因模型而异**。运行时 det/rec/struct 的 `ReadImage` 是 `BGR`，而 table_cls 与 cell_det 是 `RGB`。
2. **`cv2` 的 `Mat - 0.5` 语义**。C++ 里 `Mat - 0.5` 只减第一个通道，必须逐像素 `(x/255 - 0.5)/0.5`。
3. **`pyclipper` 把浮点坐标截断成整数**（Cython `cInt` 转换），`unclip` 必须用截断而非四舍五入。
4. **`cells_det_results_reprocessing` 的 IoU 除以 OCR 框面积**，不是单元格面积。
5. **SLANet_plus 结构模型的 bbox 缩放**按 `_get_bbox_scales`：非 SLANet 时用 `pad/ratio`，且 `.astype(int)` 是截断。
6. **首尾空行**：SLANet_plus 会多预测 `<tr><td colspan="7"></td></tr>`，导出前按 `pipeline.json` 里的 tag 删除。
7. **RT-DETR 第二路输出是 int64**（box 数量），读张量时要按 dtype 分派，不能一律 `float32`。
8. **Paddle 3.3.1 需要显式开启新 IR/执行器**（`EnableNewIR` + `EnableNewExecutor` + `SetOptimizationLevel(3)`），否则 PIR 模型报 `memory_optimize_pass` 错误。

## 许可证

本项目采用 [Apache License 2.0](LICENSE) 许可。
