# Snap2Excel-PP 企业内网部署、离线升级与 CLI 集成运维手册（BIZ-02 / REL-02）

> 本手册面向企业 IT 运维、桌面终端管理员与 RPA / 批量流水线集成工程师，提供无外联内网环境下的标准化部署、升级、回滚、诊断与 CLI 契约说明。

---

## 1. 企业内网零外联标准部署步骤

### 1.1 准备离线部署包（在可访问外网的摆渡机/构建机）
1. 获取已校验 `SHA256SUMS.txt` 与 Authenticode 代码签名的官方发布包（如 `Snap2Excel-PP-win64.zip`）。
2. 在构建机下载并验证企业所需模型集合（基础表格套件约 ~360 MB；完整 DL 套件含 `PP-DocLayoutV4`/`PP-FormulaNet_plus-M` 约 ~1.6 GB；若需商业合规洁净包，请按 `docs/compliance/license_ledger.md` 决定是否剔除 `WatermarkDet_YOLO11`）。
3. 通过 GUI「打包离线完整包」或管理员脚本生成带脱敏配置（`strictOfflineMode: true`、`autoCheckUpdate: false`、`useCloudOcr: false`、`useTencentOcr: false`）的离线分发目录。

### 1.2 终端静默部署（Windows x64，无需管理员权限也可绿色解压）
```powershell
# 示例：解压至固定目录并校验核心二进制与 DLL 依赖闭包
$InstallDir = "C:\Program Files\Snap2Excel-PP"
Expand-Archive -Path ".\Snap2Excel-PP-win64.zip" -DestinationPath $InstallDir -Force
Expand-Archive -Path ".\models-offline-bundle.zip" -DestinationPath "$InstallDir\models" -Force

# 锁定企业纯离线配置（覆盖为脱敏严格离线模板）
Copy-Item ".\enterprise_settings_offline.json" "$InstallDir\settings.json" -Force

# 部署后立即运行离线健康检查
& "$InstallDir\Snap2Excel-PP.exe" --health-check
if ($LASTEXITCODE -ne 0) { throw "Health check failed with exit code $LASTEXITCODE" }
```

---

## 2. 灰度升级与一键回滚演练流程（REL-02）

### 2.1 内网离线更新步骤
1. 校验新版本压缩包或 S2ED 差分包（`Snap2Excel-PP-diff-*.zip`）的 SHA-256 哈希与数字签名。
2. 升级前自动备份当前可执行文件与核心 DLL 至 `<InstallDir>\backup_<old_ver>\`（**切勿删除 `models\` 与用户配置 `settings.json`**）。
3. 替换新版本二进制文件。
4. 执行安装后健康检查：
   ```powershell
   & "$InstallDir\Snap2Excel-PP.exe" --health-check
   ```
   `--health-check` 将静默校验配置解析、工作区核心结构与本地 OOXML 原子写出能力并在 2 秒内返回 `0`（不弹窗、不联网）。
5. 若健康检查返回非 0，立即执行自动回滚：将 `backup_<old_ver>\` 原样覆盖回 `<InstallDir>\`，再运行一次 `--health-check` 确认恢复正常。

### 2.2 更新中断恢复保障
- 应用内更新器在下载校验通过并完成解压至临时暂存目录前，绝不覆盖现有运行目录文件。
- 若下载中断或校验失败，临时文件被安全丢弃，旧版本保持完整可启动。
- 若用户目录中存在升级前未导出的工作区草稿（`drafts\*.s2ew`），格式版本向后兼容；若回滚至无法解析新版 Schema 的旧程序，程序以只读保护模式提示且不静默覆盖损坏草稿。

---

## 3. CLI 自动化集成契约与退出码规范

### 3.1 常用企业批处理命令
```powershell
# 1. 纯离线严格模式提取电子 PDF / 扫描件表格（带视觉样式、合计校验，禁用公式自动写回）
Snap2Excel-PP-cli.exe "D:\in\statement.pdf" `
  --out "D:\out\statement.xlsx" `
  --strict-offline `
  --algorithm auto `
  --styled --verify-sums --no-sum-formulas `
  --pdf-password "123456" `
  --trace-json "D:\out\statement.trace.json"

# 2. 整页文档转 Word（.docx）
Snap2Excel-PP-cli.exe "D:\in\scan_report.pdf" `
  --doc --strict-offline `
  --out "D:\out\scan_report.docx"
```

### 3.2 CLI 关键参数契约
- `--strict-offline`：硬阻断一切外部网络（模型自动下载、云端 OCR、远程 VLM），缺失模型时直接返回非零错误并列出缺失目录。
- `--styled` / `--verify-sums` / `--no-sum-formulas`：分别控制原表视觉样式保真、合计行审计校验，以及是否写入 `=SUM(...)` 活跃公式（金融审计系统要求“纯值导入、禁止活跃公式”时务必传 `--no-sum-formulas`）。
- `--trace-json <path>`：输出结构化运行追踪 JSON（含每张表的维度、使用引擎、预处理模式、置信度汇总与导出路径），便于 RPA/ETL 平台审计与对账。
- `--pdf-pages <spec>`：1-based 页码范围（如 `1-3,5`）；**不连续页码区间（如第 3 页与第 5 页之间）严禁自动跨页合并**，确保业务对账边界清晰。

### 3.3 标准退出码约定

| 退出码 | 含义 | 上游调度建议 |
| --- | --- | --- |
| `0` | 成功完成识别与原子写出（已通过 ZIP/OOXML 写后校验） | 正常流转至下游 |
| `1` | 识别或导出运行时错误（文件损坏、密码错误、缺模型、磁盘空间不足、目标文件被占用） | 记录 `stderr` 错误详情，按需重跑或转人工处理 |
| `2` | 命令行参数错误或输入路径不存在 | 修正调用脚本参数 |

---

## 4. 常见内网排障速查

1. **老机器或虚拟机启动失败 / 提示缺少运行库**：确认发布目录完整保留 `MSVCP140*.dll`、`VCRUNTIME140*.dll` 且未误删 `onnxruntime.dll`；程序通过延迟加载预检输出具体缺失项，可加 `--device cpu` 强制纯 CPU 路径排查。
2. **输出文件被 Excel/WPS 占用导致无法覆盖**：程序采用同目录临时文件原子替换机制，目标被锁定时会明确报错并**完整保留旧文件**，不会写出半截损坏文件。关闭占用进程后重试即可。
3. **诊断排障日志**：位于程序目录 `logs\`（不含云端密钥与 PDF 密码）；如遇异常退出，可在 `dumps\` 目录下检查对应时间戳的 `.dmp` 堆栈文件。
