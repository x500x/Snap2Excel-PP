# PaddleOCR 表格识别 C++ 桌面工具 —— 完整方案

> 状态：**仅方案，不落地代码**。  
> 前提：全程 C++，纯 Win32 API 手搓 Fluent 风格 UI；Paddle Inference C++ API 直接推理；不做 ONNX、不量化。

---

## 0. 目标与验收标准

### 目标
做一个 Windows 桌面小工具：

1. 拖入或选择一张图片；
2. 自由选择表格结构识别、文本检测、文本识别模型组合；
3. 模型从官方地址自动下载、校验、缓存，也支持指定本地已有模型目录；
4. 默认使用已验证的最优方案；
5. 输出 XLSX，并在界面内预览表格结果。

### 验收标准（硬性）
- C++ 工具对 `<redacted-path>` 的输出，与 `<redacted-path>` **逐单元格完全一致**。
- 同一输入下，C++ 与 Python 端模型输出张量数值一致（FP32，无 ONNX 转换）。
- 断网时可加载已缓存模型正常工作。

---

## 1. 无损的定义与保障

| 层面     | 说明                                                         |
| -------- | ------------------------------------------------------------ |
| 模型推理 | C++ 与 Python 调用同一个 `libpaddle_inference`，同一套 FP32 权重，**数值无损** |
| 转换     | 不使用 ONNX，不量化，不换引擎                                |
| 前后处理 | 存在“实现写错”的风险，但这不是精度损失；通过共用 `pipeline.json` + golden test 保证一致 |
| 空行清理 | 去除结构模型多预测的首尾空行，是为了对齐正确结果，不是丢数据 |

**结论**：方案本身无损；正确性靠配置统一和逐格比对验收。

---

## 2. 技术栈与依赖

| 类别        | 选择                                                       |
| ----------- | ---------------------------------------------------------- |
| 语言/编译器 | C++17 / MSVC x64                                           |
| 构建        | CMake + vcpkg                                              |
| UI          | 纯 Win32 API，无 Qt / MFC / WPF / WinUI3                   |
| 绘制        | Direct2D + DirectWrite，WIC 辅助                           |
| 主题        | DWM Mica / Acrylic，Segoe UI Variable + Segoe Fluent Icons |
| 推理        | Paddle Inference C++ 库（3.x，与模型版本匹配）             |
| 图像处理    | OpenCV 4.x                                                 |
| 下载        | WinHTTP                                                    |
| XLSX        | libxlsxwriter                                              |
| 解压        | 自写极简 tar 读取器（官网模型包是未压缩 tar）              |
| 线程        | `std::thread` + `PostMessage` 回 UI 线程                   |

Windows 版本：Win10 1809+ / Win11；Mica 需 Win11 22H2，低版本降级为 Acrylic 或纯色背景。

---

## 3. 默认最优方案

| 模块         | 默认模型                                                     |
| ------------ | ------------------------------------------------------------ |
| 表格结构识别 | SLANet_plus                                                  |
| 文本检测     | PP-OCRv6_medium_det                                          |
| 文本识别     | PP-OCRv6_small_rec                                           |
| 表格分类     | PP-LCNet_x1_0_table_cls                                      |
| 单元格检测   | RT-DETR-L_wired_table_cell_det + RT-DETR-L_wireless_table_cell_det |
| 文档方向分类 | 关闭                                                         |
| 文本图像矫正 | 关闭                                                         |
| MKLDNN       | 关闭（绕开 Paddle 3.3.1 oneDNN 报错）                        |
| 后处理       | 去除首尾空行                                                 |

该组合已验证：端到端约 **10.9 s/张（CPU）**，结果与理想文件逐格一致。

---

## 4. 模型仓库设计

### `models.json`
每条记录包含：

```json
{
  "id": "SLANet_plus",
  "type": "structure",
  "display": "SLANet_plus（推荐）",
  "url": "https://paddle-model-ecology.bj.bcebos.com/paddlex/official_inference_model/paddle3.0.0/SLANet_plus_infer.tar",
  "size": 7997440,
  "sha256": "...",
  "default": true,
  "local_dir_override": "<redacted-path>"
}
```

### 覆盖模型

| 类型      | 可选模型                                                     |
| --------- | ------------------------------------------------------------ |
| structure | SLANet / SLANet_plus / SLANeXt_wired / SLANeXt_wireless      |
| det       | PP-OCRv6_medium/small/tiny_det、PP-OCRv5_server/mobile_det、PP-OCRv4_server_det |
| rec       | PP-OCRv6_medium/small/tiny_rec、PP-OCRv5_server/mobile_rec、PP-OCRv4_server_rec_doc |
| aux       | PP-LCNet_x1_0_table_cls、RT-DETR-L_wired/wireless_table_cell_det |

URL 统一模板：

```
https://paddle-model-ecology.bj.bcebos.com/paddlex/official_inference_model/paddle3.0.0/{ModelName}_infer.tar
```

### 缓存与校验
- 默认缓存：`%LOCALAPPDATA%\PPTableOCR\models`
- 下载先写 `%TEMP%`，校验 `size + sha256` 通过后原子移动到缓存目录
- 支持断点续传、取消、重试
- 支持「使用本地目录」跳过下载

### 组合规则
- 允许 structure × det × rec 任意组合
- SLANeXt 系列：强制启用单元格检测（其结构模型输出 cell bbox 无效）
- v6_small_det：允许选择，但提示“小字号可能漏检”
- 切换模型时自动检查缓存并触发下载

---

## 5. 配置体系：`pipeline.json`

为避免 C++ 与 Python 两边各写一套参数导致不一致，前后处理参数集中到配置文件，Python 端导出、C++ 端读取。

内容示例：

```json
{
  "det": {
    "limit_side_len": 960,
    "limit_type": "max",
    "thresh": 0.3,
    "box_thresh": 0.6,
    "unclip_ratio": 2.0,
    "mean": [0.485, 0.456, 0.406],
    "std": [0.229, 0.224, 0.225],
    "pad_to_multiple_of": 32
  },
  "rec": {
    "height": 48,
    "max_width": 960,
    "mean": 0.5,
    "std": 0.5,
    "ctc_blank": 0
  },
  "cell_det": { "threshold": 0.3 },
  "postprocess": {
    "drop_empty_edge_rows": true,
    "empty_row_tag": "<tr><td colspan=\"7\"></td></tr>"
  },
  "runtime": {
    "enable_mkldnn": false,
    "use_doc_orientation_classify": false,
    "use_doc_unwarping": false
  }
}
```

> 具体数值以 Python 实际运行配置导出为准，不硬编码猜测。

---

## 6. 总体架构

```
┌──────────────────────────────────────────────────────────┐
│                 Win32 Fluent UI 主线程                    │
│  自定义标题栏 / 拖拽 / 文件对话框 / D2D 预览 / 自绘控件     │
└───────────────┬──────────────────────────────────────────┘
                │ PostMessage(WM_APP_PROGRESS / WM_APP_DONE)
┌───────────────▼──────────────────────────────────────────┐
│                 PipelineWorker 工作线程                   │
│  ModelRegistry → ModelDownloader → PaddleEngine           │
│       → OcrPipeline → TableStructParser → CellAssigner     │
│       → XlsxExporter                                       │
└──────────────────────────────────────────────────────────┘
```

UI 线程不接触 Paddle Predictor；所有推理在单工作线程串行执行。

---

## 7. 核心模块详细设计

### 7.1 ModelRegistry
- 加载 `models.json`
- 按 type 分组供 UI 下拉框使用
- 校验模型组合合法性
- 解析模型目录路径（缓存目录或用户指定）

### 7.2 ModelDownloader
- WinHTTP 异步下载
- 进度回调 → `PostMessage` → UI 进度环
- 支持取消、重试、断点续传
- 下载完成后校验 size/sha256

### 7.3 TarExtractor
- 读取 512 字节 tar header
- 解析 name / size（八进制）/ typeflag
- 路径安全检查（防目录穿越）
- 支持 PAX/GNU 长文件名扩展（这些模型包通常不需要，但要兼容）

### 7.4 PaddleEngine
RAII 封装：

```cpp
class PaddleEngine {
public:
  explicit PaddleEngine(const ModelSpec& spec);
  ~PaddleEngine();

  std::vector<std::string> inputNames() const;
  TensorShape inputShape(const std::string& name) const;
  void setInput(const std::string& name, const float* data, const TensorShape& shape);
  void run();
  std::vector<float> output(const std::string& name, TensorShape* shape) const;

private:
  paddle::inference::Config config_;
  std::unique_ptr<paddle::inference::Predictor> predictor_;
};
```

要点：
- Config 设置 `inference.json` + `inference.pdiparams`
- 默认关闭 MKLDNN
- Predictor 只在 Worker 线程创建和销毁

### 7.5 OcrPipeline
- `detectText(cv::Mat) -> vector<TextBox>`
  - resize / pad / normalize / CHW
  - DBNet 后处理：阈值、轮廓、unclip、框还原
- `recognizeText(cv::Mat, TextBox) -> string`
  - `warpPerspective` 裁剪
  - resize 到固定高度、宽度 padding
  - CTC 贪心解码
- 字典从识别模型目录读取

### 7.6 TableStructParser
- 结构模型输出 HTML token 序列
- 解析 `<tr>`、`<td>`、`colspan`
- 生成二维 `vector<vector<Cell>>`
- 根据 `pipeline.json` 去除首尾空行

### 7.7 CellAssigner
- 输入：`cell_box_list` 或 RT-DETR-L 单元格检测框
- 输入：OCR 文本框与识别结果
- 规则：文本框中心落入哪个 cell 就填哪个；同一 cell 多段文本按 x 坐标排序拼接
- 与 Python 端 `pred_html` 生成逻辑逐行对齐

### 7.8 XlsxExporter
- libxlsxwriter 创建 worksheet
- 按二维 cell 写入字符串
- 支持导出 HTML / JSON 作为调试副产物

### 7.9 PipelineWorker
- `std::thread` 执行完整流程
- `std::atomic<bool> cancel_` 支持阶段间取消
- 每个阶段通过 `PostMessage(hwnd, WM_APP_PROGRESS, ...)` 回报
- 异常捕获后通过 `WM_APP_ERROR` 回报

---

## 8. Win32 Fluent UI 设计

### 8.1 窗口结构

```
+--------------------------------------------------------------+
| [自定义标题栏] 图标  表格识别工具          —   □   ×           |
+-----------+--------------------------------------------------+
|           |  图片预览区（圆角、D2D 绘制、拖拽高亮）           |
|  模型     +--------------------------------------------------+
|  配置     |  结构识别 [SLANet_plus            ▼]             |
|  面板     |  文本检测 [PP-OCRv6_medium_det    ▼]             |
|           |  文本识别 [PP-OCRv6_small_rec     ▼]             |
|           |  [x] 表格分类   [x] 单元格检测                   |
|           |  [恢复最优方案]              [开始识别]           |
|           |  下载进度环 / 状态日志                           |
|           +--------------------------------------------------+
|           |  结果表格预览（滚动）        [导出 XLSX]          |
+-----------+--------------------------------------------------+
```

### 8.2 Fluent 实现要点

| 特性         | 实现                                                         |
| ------------ | ------------------------------------------------------------ |
| Mica 背景    | `DwmSetWindowAttribute(DWMWA_SYSTEMBACKDROP_TYPE, DWMWA_SYSTEMBACKDROP_MICA)` |
| 深色模式     | `DWMWA_USE_IMMERSIVE_DARK_MODE`                              |
| 自定义标题栏 | `WM_NCCALCSIZE` 去掉默认标题栏，D2D 自绘 caption 与按钮      |
| 圆角         | Win11 Mica 窗口自动；自绘区域用 D2D rounded rectangle        |
| 字体         | DirectWrite `Segoe UI Variable`；图标用 `Segoe Fluent Icons` |
| 自绘按钮     | `BS_OWNERDRAW` + `WM_DRAWITEM`，hover/pressed/disabled 状态  |
| 自绘下拉框   | `CBS_OWNERDRAWFIXED` + `WM_DRAWITEM` / `WM_MEASUREITEM`      |
| 进度环       | D2D `DrawArc` + 定时器动画                                   |
| 图片预览     | OpenCV 解码 → BGRA → `ID2D1Bitmap` → D2D 圆角裁剪绘制        |
| 高 DPI       | `SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2)`，坐标按 DPI 缩放 |
| 拖拽         | `DragAcceptFiles` + `WM_DROPFILES`，拖入时高亮预览区         |
| 文件选择     | `IFileOpenDialog`，过滤 png/jpg/jpeg/bmp                     |
| 滚动结果表   | 自绘网格 + `WM_VSCROLL` / `WM_MOUSEWHEEL`                    |

### 8.3 UI 状态机

```
Idle → Downloading → Ready → Running → Done
                         ↓
                       Error
```

每个状态下按钮可用性、进度显示、日志输出明确区分。

---

## 9. 实施阶段与里程碑

| 阶段               | 内容                                       | 验收标准                    |
| ------------------ | ------------------------------------------ | --------------------------- |
| 1. CLI golden test | 不写 UI，命令行跑通最优组合，输出 xlsx     | 与理想文件逐格一致          |
| 2. 核心引擎        | PaddleEngine + 前后处理 + pipeline.json    | 中间张量与 Python 一致      |
| 3. Win32 外壳      | 窗口、Mica、自定义标题栏、拖拽、文件对话框 | 可拖入图片并显示预览        |
| 4. 模型管理        | models.json、下载、校验、tar 解压、缓存    | 断网可用缓存，下载可取消    |
| 5. 结果预览与导出  | D2D 表格预览、XLSX 导出                    | 导出文件与 golden test 一致 |
| 6. 模型组合 UI     | 下拉框、勾选框、预设、规则校验             | 自由切换组合均能正常运行    |
| 7. 打包发布        | vcpkg 依赖静态/动态打包、manifest、安装包  | 新机器可运行                |

**阶段 1 是最重要的门槛**：它不过，后面全部没有意义。

---

## 10. 测试策略

### 10.1 Golden test
- 输入：`<redacted-path>`
- 期望：`<redacted-path>`
- 比较：逐单元格字符串相等
- 每次修改前后处理代码后自动跑

### 10.2 数值一致性测试
- 同一输入分别用 Python 与 C++ 推理
- 比较模型输出张量：`max abs diff < 1e-5`

### 10.3 模型组合测试
- 默认组合
- SLANeXt_wired / wireless + 强制 cell det
- v6_small_det 组合（验证漏检提示）
- 本地目录覆盖路径

### 10.4 异常测试
- 下载中断、校验失败、损坏 tar
- 图片格式错误、空文件
- 模型目录缺文件

---

## 11. 风险与对策

| 风险                        | 对策                                                         |
| --------------------------- | ------------------------------------------------------------ |
| 前后处理实现不一致          | `pipeline.json` 统一参数 + golden test 逐格 diff             |
| Paddle 3.x 模型路径设置差异 | 按 Paddle 3.x C++ 文档使用 `inference.json` / `inference.pdiparams` |
| oneDNN 崩溃                 | 默认 `EnableMKLDNN(false)`                                   |
| 下载模型损坏                | size + sha256 双校验                                         |
| 自写 tar 解压兼容性         | 支持 PAX/GNU 扩展；失败时提示改用 7z 手动解压                |
| 自绘控件工作量大            | 先做最小可用视觉，再逐步加 hover/动画                        |
| 工作线程取消不即时          | 在阶段边界检查 `cancel_`，不承诺毫秒级中断                   |
| 字典文件缺失                | 下载后校验模型目录内字典文件存在                             |

---

## 12. 交付物清单

1. 源码工程：`CMakeLists.txt`、`src/`、`resources/`
2. 配置文件：`models.json`、`pipeline.json`
3. 构建脚本：vcpkg 依赖清单、MSVC 构建说明
4. 可执行文件 + Paddle/OpenCV/xlsxwriter 运行时依赖
5. Golden test 数据与比对脚本
6. 用户说明：模型管理、拖拽用法、导出格式、常见问题

