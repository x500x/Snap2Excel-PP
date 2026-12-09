# 云端识别配置（可选）

Snap2Excel-PP 默认完全离线运行。如遇本地硬件不支持 AVX、或需要特定云端接口能力，可选配以下两种云端通道。

## 1. 百度 AI Studio 云端 PP-OCR

可在 GUI 的 **文本来源** 中选择 `云端 PP-OCRv6` 或 `云端 PP-OCRv5`，或在 CLI 中传入 `--cloud` 参数。该模式仅将**文本检测 + 文本识别**替换为 PaddleOCR AI Studio 异步任务 API，表格结构、表格分类与单元格检测仍在本地执行。

1. 前往 [AI Studio 访问令牌](https://aistudio.baidu.com/account/accessToken) 获取 Token。
2. **GUI 配置**：切换至云端模式后，识别配置区会显示「云端 Token」输入框。粘贴后点击 **保存 Token** 或按 `Enter`（支持右侧眼睛图标切换掩码，按 `Ctrl+T` 可快速聚焦）。Token 通过 Windows DPAPI 加密保存于 `HKCU\Software\PPTableOCR`，仅当前用户可解密；若未保存则自动回退读取环境变量 `PADDLEOCR_TOKEN`。
3. **CLI / 脚本化调用**：

```bat
set PADDLEOCR_TOKEN=你的token
Snap2Excel-PP-cli.exe table.png --models models --cloud PP-OCRv6 --out result.xlsx
Snap2Excel-PP.exe --models models --image table.png --cloud PP-OCRv6 --run 1 --export result.xlsx
```

**注意事项：**

- **识别效果**：`PP-OCRv6` 对相邻表头文本的切分通常优于 `PP-OCRv5`（实测同一张表，`PP-OCRv6` 云端 + 本地结构可与 Golden 参考文件逐格一致，而 `PP-OCRv5` 可能将相邻表头合并）。
- **排队与超时**：`PP-OCRv6` 高峰时段可能长时间排队（返回 `10010` 或任务持续 `pending`）。客户端会短暂重试并展示排队状态，可随时取消；超过 10 分钟未完成时将提示切换至 `PP-OCRv5` 或本地模式。
- **配额与限制**：每个模型每日 20,000 页配额，本地上传单文件不超过 50 MB，队列满或超配额返回 `429`。
- **数据隐私**：云端模式会将图片上传至百度 AI Studio，请勿用于敏感数据。
- **测试范围**：云端结果不保证与本地 Golden Test 逐格一致，`tools\verify_golden.py` 仅针对本地模型。

## 2. 腾讯云表格识别

除本地模型与 PaddleOCR AI Studio 文本通道外，还支持把整张表交给腾讯云**表格识别**接口：V3 `RecognizeTableAccurateOCR`、V2 `RecognizeTableOCR`、V1 `TableOCR`（旧版，仅老客户可继续使用）。该模式直接返回单元格行列号、合并范围与文字，因此不再加载本地的表格结构 / 分类 / 单元格检测模型。

**V2/V3 支持一张图片内多张表**：每张表写入独立工作表（`Sheet1`、`Sheet2`…），GUI 结果区右上角可用 `<` / `>` 切换预览；导出 XLSX 写出全部工作表，复制 TSV 与写入 WPS 针对当前选中的表。

1. **获取密钥**：在腾讯云控制台「访问管理 → API 密钥管理」创建 `SecretId` / `SecretKey`，并确认已开通文字识别服务。
2. **GUI 配置**：在 **文本来源** 中选择「腾讯云表格识别 V3/V2/V1」，填写 `SecretId` / `SecretKey` 后点击 **保存腾讯云密钥**（或按 `Enter`）。密钥通过 Windows DPAPI 加密保存在 `HKCU\Software\PPTableOCR`，仅当前用户可解密；未保存时回退读取环境变量。
3. **CLI / 脚本化调用**：

```bat
set TENCENTCLOUD_SECRET_ID=你的SecretId
set TENCENTCLOUD_SECRET_KEY=你的SecretKey
rem 可选：set TENCENTCLOUD_REGION=ap-guangzhou
Snap2Excel-PP-cli.exe table.png --tencent v3 --out result.xlsx
```

腾讯云模式不需要 `--models`，也不能与 `--cloud` 同时使用；GUI 中选择腾讯云后，识别算法下拉不可用（由云端直接返回表格结构）。

**注意事项：**

- **图片大小**：`ImageBase64` 上限 V3 10 MB、V2 7 MB、V1 3 MB；客户端会先尝试 PNG，超限再降 JPEG 质量并等比缩小，仍超限则报错。
- **频率限制**：V3 默认 2 次/秒，V2/V1 10 次/秒；批量识别遇到限频会自动退避重试。
- **V1 限制**：V1 是旧版接口，官方不再升级，新账号可能无法调用（返回 `FailedOperation.UnOpenError`）；表头单元格可能不带行列坐标，客户端会跳过这些无法定位的单元格。
- **多表与工作表**：V1 为单表；V2/V3 返回多张表时每张表一个工作表。表名按 `Sheet1..SheetN` 命名。
- **测试范围**：腾讯云结果不参与 `tools\verify_golden.py`（该脚本只覆盖本地模型）；其单元格位置依赖腾讯云返回的行列索引。
- **数据隐私与计费**：图片会上传至腾讯云，接口按调用计费，请勿用于敏感数据。
