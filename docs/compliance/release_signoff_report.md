# Snap2Excel-PP 商用化工程整改收口与发布签核报告（PLAN.md §13.3 & §14）

> **编制依据**：`PLAN.md`（商业化落地总计划）§0、§13.2、§13.3、§14。
> **报告原则**：所有结论严格基于本机可复现产物与自动化实测报告，仅使用四种允许状态（`通过` / `限定范围通过` / `阻断` / `未验证`）；对本机客观缺乏外部资源（代码签名证书、正版 Microsoft Office、多硬件矩阵、独立千份人工双标盲测集、8 名非开发用户实测、外部律师签字）的事项均如实保留为开放前置条件，严禁虚构或绕过。

---

## 1. 验收基线与环境溯源（QA-01）

| 字段 | 实测值 |
| --- | --- |
| 基准 Git 提交 | `97d508232e66ca65ce97489a688c43fadb7cc1b1`（含本轮全部未提交工作区变更，`git_dirty=true`） |
| 版本单一事实源 | `resources/app_version.h` (`v1.3.4`) |
| 最终 CLI 产物 | `build/Snap2Excel-PP-cli.exe` (`12,661,760` bytes, SHA-256 `1a293fdf26202ff4fd535500d368a353b5920dbc68bf518a1e72367033328f48`) |
| 最终 GUI 产物 | `build/Snap2Excel-PP.exe` (`13,851,136` bytes, SHA-256 `dade6096855635c6aee658ddd466a31aec40a4bb4b9b0bbf7cbd866cf672881f`) |
| 模型清单摘要 | `resources/models.json` (27 个模型 / 51 文件条目, SHA-256 `f9bb0991acaaccffac20135d215a250b799c2a07fe510378b0008c45e9bdf017`) |
| 实测主机 OS | Microsoft Windows 11 专业工作站版 (`10.0.26100` Build 26100, AMD64) |
| 实测 CPU / 内存 / GPU | Intel Core i5-1155G7 @ 2.50GHz (4C/8T) / 16 GB RAM / Intel Iris Xe Graphics (Driver `30.0.100.9955`) |
| 实测 Office 宿主 | **WPS Office 12.8.2.17838** (`D:\WPSOFF~1\1282~1.178\office6`, COM v12.0)；**Microsoft Excel / Word 未安装**（明确标为 `untested_not_installed_on_host`） |
| 构建验证 | MSVC 直接构建（`build.bat` + `build_gui.bat`）与 CMake + Ninja（`build_cmake.bat` + `ctest`）双构建 `/W4 /WX` 零警告通过 |
| 架构红线核查 | `src/mineru_table.h/.cpp` **0 改动**；`verify/golden/*.xlsx` **0 改动**；`golden_manifest.json` 豁免冻结在 `cell=37, merge=11`（0 新增） |

---

## 2. 核心门禁与量化前后对照总表

### 2.1 官方分层验证门禁（最终二进制全量串行复验）

| 门禁命令 | 结论 | 耗时 | 核心结果与报告路径 |
| --- | --- | --- | --- |
| `verify.bat --tier fast` | **通过** | 21.89s | 版本/27模型清单/根目录整洁校验 OK；C++17 单元测试 `318 passed, 0 failed` (`/W4 /WX`) |
| `verify.bat --tier pdf` | **通过** | 2.89s | 电子 PDF 文本层 `2/2`（含加密网银 PDF）；整页 Word OOXML `6/6` |
| `verify.bat --tier golden` | **通过** | 89.80s | `17/17` 真实反馈基线（11 公开 + 6 私有），`diffs=0, merge_diffs=0`（严格沿用冻结容差 `37+11`）→ `out/verify/reports/golden_core.json` |
| `verify.bat --tier dl` | **通过** | 547.95s | `17/17` 全量扩展 DL 模型 + `auto` 路由零崩溃通过 → `out/verify/reports/golden_dl.json` |
| `verify.bat --tier realworld` | **通过** | 433.96s | `4/4` 超长滚动图 / 万像素水印表 / 扫描 A3 稀疏表不退化下限通过 → `out/verify/reports/realworld.json` |
| `verify.bat --tier release --build-dir build` | **通过** | 96.95s | 27 项必需 PE64 二进制架构、`onnxruntime.dll` 延迟导入表及传递 DLL 依赖闭包审计通过 |
| `build_cmake.bat && ctest` | **通过** | ~25s | CMake + Ninja 增量构建 `unit_tests` / `Snap2Excel-PP-cli` / `Snap2Excel-PP` 全绿，`ctest` `1/1 Passed (0.08s)` |
| `tools/verify_gates.py` | **通过** | <1s | 冻结豁免数校验 `cell=37, merge=11` + `ext12 auto` 门槛 + `docx_all` 84/84 零缺失全部 `[GATE PASSED]` |

### 2.2 表格识别前后对照（同机配对 A/B，`self` vs `auto`）

| 数据集与引擎 | 指标口径 | M0 基线 | 最终版本（`final_002`） | 变化量 | 证据报告 |
| --- | --- | --- | --- | --- | --- |
| **`ext12` (`self`, n=36)** | TEDS / S-TEDS / P10 | 98.51% / 99.56% / 95.39% | **98.51% / 99.56% / 95.39%** | 0.00%（零退化） | `out/verify/runs/final_002/ext12_self_auto.json` |
| **`ext12` (`self`, n=36)** | DimDiff / TEDS<60 / 关键数字错 | 0 / 0 / 5 (114.68/10k) | **0 / 0 / 5 (114.68/10k)** | 0（三线表 99.52%） | 同上 |
| **`ext12` (`auto`, n=36)** | TEDS / S-TEDS / P10 | 97.47% / 98.66% / 93.81% | **98.57% / 99.56% / 95.39%** | **+1.10% / +0.90% / +1.58%** | 同上（对照 `m0_baseline_001/ext12_self_auto.json`） |
| **`ext12` (`auto`, n=36)** | DimDiff / TEDS<60 / 关键数字错 | 1 / 1 / 12 (275.23/10k, crit=5) | **0 / 0 / 4 (91.74/10k, crit=3)** | **维差归零、数字错 -66.7%** | 同上（`25_暗黑模式`: 86.04% → **99.22%**） |
| **`holdout_public` (`self`, n=100)** | TEDS / Weighted / P10 / S-TEDS | 83.99% / 79.49% / 57.61% / 91.33% | **84.06% / 79.63% / 57.84% / 91.43%** | **+0.07% / +0.14% / +0.23% / +0.10%** | `out/verify/runs/final_002/holdout_pub_self_auto.json` |
| **`holdout_public` (`self`, n=100)** | 关键数字错（FinTabNet Simple） | 1015/2722 (249/492) | **1000/2722 (234/492)** | **-15 错（币种空列裁剪见效）** | 同上（对照 `m0_recheck/holdout_pub_self_biz.json`） |
| **`holdout_public` (`auto`, n=100)** | TEDS / S-TEDS / Clean / DimDiff / TEDS<60 / 关键数字错 | （M0 未配对） | **83.75% / 91.69% / 11.0% / 32 / 13 / 997 (crit=310)** | 较 `self` Clean +3%、DimDiff -1、crit -14 | 同上（*注：`retry_recovered=18`，已按 QA-01 如实披露*） |

### 2.3 整页转 Word（`--doc`）前后对照（全量 84 份文档）

| 套件 | 指标 | M0 基线（`docx_bench_all.json`） | 最终版本（`docx_bench_all_final.json`） | 变化量与说明 |
| --- | --- | --- | --- | --- |
| **`docx_public` (48 份真实 OmniDocBench)** | OOXML 有效非空 | 47 / 48（`omni_20` 超时 0 字节） | **48 / 48 (100.0%)** | **DOC-01 闭环**：`omni_20` 48.68s、NED **98.84%**、Struct **100.0%** |
| **`docx_public` (48 份)** | Text NED 均值 / 中位数 | 78.64% / 89.80% | **83.14% / 92.45%** | **+4.50% / +2.65%**（`newspaper` 均分升至 88.83%，`omni_30` 25.58%→**99.02%**） |
| **`docx_public` (48 份)** | Reading Order / Table TEDS / Struct | 93.24% / 72.13% / 92.01% | **94.18% / 74.40% / 93.40%** | **+0.94% / +2.27% / +1.39%**（`omni_09` 表 TEDS 87.83%→**94.30%**） |
| **`docx_public` (48 份)** | Formula Score / Noise Leaks | 62.95%（分母不含 `omni_20`） / 0 | **54.16%（分母新增 `omni_20` 化学图示 10.63%） / 0** | 0 噪声泄漏；公式均分下降系 `omni_20` 从缺失纳入分母所致 |
| **`docx_scan` (36 份扫描件)** | OOXML 有效 / Text NED / Order / Table TEDS / Leak | 36/36 / 97.26% / 99.60% / 97.02% / 0 | **36/36 / 97.75% / 99.07% / 96.31% / 0** | 36/36 全有效、NED 中位数 **100.0%**、Struct **99.44%**、0 泄漏 |

### 2.4 专项质量、性能、互操作与合规实测

| 专项脚本 | 结论 | 关键指标 | 报告路径 |
| --- | --- | --- | --- |
| `tools/verify_perf_soak.py --soak-pages 1000` | **通过** | 电子 PDF 中位 `0.193s` (`19.37 MB`)；常规图 `5.495s` (`334.07 MB`)；45列密集表 `17.799s` (`1317.76 MB`)；**1,007 页耐力压测 0 失败**（首尾 10 轮峰值内存 `19.32 → 19.39 MB`，临时文件增量 `0`）；4 项故障注入全通过 | `out/verify/reports/perf_soak_report.json` |
| `tools/verify_office_interop.py` | **限定范围通过** | **WPS Spreadsheets & Writer v12.0** 8/8 通过（含 18 位身份证/19 位银行卡/前导零 `001234`/`=SUM` 重算/中文 Sheet 名往返保存回读）；**MS Excel/Word 本机未安装，标注 `untested_not_installed_on_host`** | `out/verify/reports/office_interop_report.json` |
| `tools/verify_docx_visual.py` | **限定范围通过** | **WPS Writer v12.0** 渲染巡检 **16/16 通过**（0 空白页；如实记录 `bank_statement_simple_online_1p.docx` 末页 1 行灰色页脚溢出 `is_sparse_orphan`） | `out/verify/reports/docx_visual_report.json` |
| `tools/verify_gui_e2e.py` | **通过** | GUI `--health-check` `0.15s` 通过；CLI `--strict-offline --no-sum-formulas --trace-json` 通过；**REL-02 升级前备份 + 中断保护 + 故障升级自动回滚演练全通过** | `out/verify/reports/gui_e2e_report.json` |
| `tools/audit_licenses.py` | **限定范围通过** | `errors=0, warnings=1`：显式标出 `WatermarkDet_YOLO11` 存在 **Ultralytics AGPL-3.0 衍生风险**，商用版发包前须由法务确认移除或替换为 Apache-2.0 检测器 | `out/verify/reports/license_audit.json` |

---

## 3. §13.3 发布签核清单（Release Sign-Off Checklist）

- [x] **QA**：已冻结提交（`97d5082` + 完整工作区清单）、模型清单摘要、机器硬件/WPS 环境与自动化脚本，全部适用门禁实测留档；`verify/golden/*.xlsx` 0 改动，`golden_manifest.json` 容差冻结在 `37+11` 无新增豁免。
- [x] **识别/格式**：已完成同机配对 `self` vs `auto` 评测（`ext12`、`holdout_public`）、关键数字防改值与财务合计开关验证、PDF 跨页不连续防误并验证、Word 84/84 全覆盖验证及 WPS v12.0 实机互操作/视觉巡检，且逐项公开已知边界（`holdout_public` `auto` 18 次重试与无框复杂财报边界、MS Office 待补测）。
- [x] **桌面**：已完成未保存退出/重识别/删页拦截（`SAVE-01`）、崩溃草稿与批量断点恢复（`SAVE-02`/`SAVE-03`）、原子导出与只读/锁文件旧档保留（`OUT-01`）、`--strict-offline` 断网模式（`PRIV-01`）及 `--health-check`（`REL-02`）的单元测试与 CLI/GUI E2E 实证；*低配/Win10/无 AVX/多显卡矩阵与 8 人非开发用户可用性实测待外部测试机与人员补齐*。
- [ ] **发布（版本与官网文案同步）**：按 PLAN.md §13.3 要求，“此步骤仅在未来真实发版时执行”，当前保持 `resources/app_version.h = v1.3.4` 未冒进切版本号，待取得签名证书与法务批准后统一更新 `RELEASE_NOTES.md`、`README.md`、`guides/`、`docs/index.html` 与实机截图。
- [ ] **发布/合规（签名与最终签发包）**：已落地 `scripts/package_release.py` 与 `.github/workflows/release.yml` 强制 Authenticode 签名 + RFC3161 时间戳 + 验签后打包/差分流程并更新 `NOTICE` 与 `docs/compliance/` 全部合规文档；**受限于外部代码签名证书尚未注入 CI Secrets 及法务未对 `WatermarkDet_YOLO11`/MinerU 条款书面签字，当前仅允许受控内测，阻断公开正式商发**。
- [x] **产品**：已编制 `docs/compliance/support_matrix_and_terms.md`、`docs/compliance/privacy_and_data_flow.md`、`docs/compliance/enterprise_deployment_runbook.md` 明确支持边界、排除项、人工复核责任、退款/退回与数据清理指引。
- [x] **总体放行结论**：
  - **内部受控验证 / 工程研发里程碑**：**限定范围通过**（所有本机可执行的工程改造、双构建、自动化门禁、1,007 页耐力与回滚演练全部通过）。
  - **外部公开商业化正式发布（M3）**：**阻断**（见 §4 外部前置资源阻塞清单；缺任何适用 P0 外部证据按 PLAN.md §13.3 一律判定阻断）。

---

## 4. 外部前置条件阻塞清单（本机客观不可伪造项）

| 阻塞项 | 对应任务 | 当前代码/工具就绪度 | 需外部提供的真实资源 |
| --- | --- | --- | --- |
| 正式代码签名证书（OV/EV Authenticode + RFC3161 TSA） | `REL-01` | 流水线脚本与验签阻断逻辑已 100% 就绪 | 采购并配置 `SIGN_PFX_B64` / `SIGN_PFX_PASSWORD` / `SIGN_SUBJECT_CN` |
| Microsoft Excel & Word 实机互操作矩阵（365 / 2021 / 2019） | `OUT-02`, `DOC-03` | `verify_office_interop.py` 与 `verify_docx_visual.py` 已就绪（WPS v12.0 已全绿） | 在安装正版 MS Office 的干净 Windows 主机复跑两脚本 |
| 多硬件与旧系统兼容矩阵（Win10 22H2 / AMD / NVIDIA / 无 AVX） | `CI-02`, `PERF-01` | 延迟加载、OpenVINO SEH 与 DirectML 调度保护齐全，i5+Iris Xe 已过 | 准备多架构实机/虚拟机跑 `verify_gui_e2e.py` 与首启成功率统计 |
| 独立第三方千份双标盲测集（M2 100 份 / M3 1,000 份） | `QA-03`, §13.2 | `verify/blind_manifest.schema.json` + `tools/verify_blind.py`（防泄漏 SHA-256 校验）已就绪 | 由独立标注团队交付脱敏双标语料并由第三方运行盲测 |
| 8 名非开发目标用户可用性与效率对照测试 | `REV-04`, `BIZ-01` | 快捷键、复核筛选、防改值与一键定位已上线 | 招募 8 名财务/行政人员完成前后对照耗时与放弃率记录 |
| 外部法务书面复核（`WatermarkDet_YOLO11` AGPL-3.0 与 MinerU 阈值条款） | `LEGAL-01`, `BIZ-01` | `NOTICE`、`docs/compliance/license_ledger.md`、`tools/audit_licenses.py` 已就绪 | 商业发行前由律师签字确认剔除/替换 YOLO11 权重并核定 EULA |

---

## 5. §14 全量 24 项任务关闭记录（QA-01 ～ BIZ-02）

> 下列 24 项严格按 `PLAN.md` §14 模板逐项归档，完整覆盖计划中的每一项工作包。

### 1) `QA-01`｜P0｜统一评测口径与可复现基线（M0）
- **责任人 / 复核人**：工程执行 / 待 QA 签复
- **证据等级**：确认
- **影响**：全体开发与验收流程；阻塞一切发布决策。
- **旧版复现**：`97d5082` 旧版 `verify_accuracy.py` 缺少机器/模型/二进制 SHA-256 溯源、同名文件覆盖、重试掩盖首败且未隔离运行目录。
- **根因**：脚本仅输出原始分数，未强制绑定 `--run-id` 与 provenance 元数据。
- **方案**：新增 `tools/qa_metrics.py` 采集 OS/CPU/GPU/Git/CLI&GUI SHA-256/模型清单哈希；改造 `tools/verify_accuracy.py` 与 `tools/verify.py` 支持 `--run-id`、重名防冲突、`first_attempt_error` 与 `retry_recovered` 显式暴露；产出 `docs/qa/m0_forensics_audit.md`（由 `tools/generate_m0_audit.py` 生成）。
- **回归**：`verify.bat --tier fast`、`out/verify/runs/final_002/ext12_self_auto.json`、`out/verify/runs/final_002/holdout_pub_self_auto.json`（均含完整 provenance）。
- **前后对照**：成功暴露 `holdout_pub auto` 的 `retry_recovered=18` 与 `m0_forensics_audit.md` 的 48 项冻结豁免明细，零隐瞒。
- **交付核对**：CLI / 评测脚本 / 审计文档已闭环。
- **回退触发与恢复**：评测脚本异常时回退至上一提交；不修改 `verify/golden/` 任何文件。
- **残余限制**：多机硬件对照表待外部测试机补跑。
- **结论**：**通过**

### 2) `QA-02`｜P0｜以业务可交付指标替代均值导向（M0）
- **责任人 / 复核人**：工程执行 / 待 QA 签复
- **证据等级**：确认
- **影响**：财务/政企对账用户核心质量判定；阻塞 M1–M3 门禁。
- **旧版复现**：旧版仅报宏平均 TEDS，无法反映单格关键金额错、行列偏移与免修率。
- **根因**：缺少面向金额/编号/结构完整的业务指标计算器。
- **方案**：在 `tools/qa_metrics.py` 实现免修表率（`table_clean_rate`）、结构全对率（`structure_exact_rate`）、关键数字错误率与每万格错数（`key_numeric_errors_per_10k`）、严重数值错、错误分类、单元格加权 TEDS、P10、尺寸分层及配对 A/B 差异统计，并接入 `verify_accuracy.py`。
- **回归**：`ext12_self_auto.json` 与 `holdout_pub_self_auto.json` 全量字段输出完整。
- **前后对照**：`ext12 auto` 关键数值错误从 `12/436 (275.23/10k)` 降至 `4/436 (91.74/10k)`，清晰量化业务改善。
- **交付核对**：评测工具与报告 JSON 已闭环。
- **回退触发与恢复**：指标定义变更须对旧版与新版同时重算。
- **残余限制**：跨文档置信区间需配合独立大样本盲测集进一步汇总。
- **结论**：**通过**

### 3) `QA-03`｜P0｜独立外部盲测与反过拟合机制（M1/M3）
- **责任人 / 复核人**：工程执行 / 独立测试负责人
- **证据等级**：建设
- **影响**：防止对公开/内部开发集过拟合；阻塞 M2/M3 商用对外宣传。
- **旧版复现**：仓库缺少盲测清单规范、双人标注一致性约束及开发集 SHA-256 防泄漏检查。
- **根因**：未建立独立盲测治理工具链。
- **方案**：新增 `verify/blind_manifest.schema.json`（配额/脱敏/双标注协议）与 `tools/verify_blind.py`（强制检测盲测集与开发集 SHA-256 零重合、匿名 ID 及配额）。
- **回归**：脚本自检与 schema 验证通过；尚未接入外部真实 100/1,000 份盲测语料。
- **前后对照**：工具链从无到有；实际盲测数据尚缺外部采购/标注交付。
- **交付核对**：规范与校验脚本已交付；盲测语料待外部补齐。
- **回退触发与恢复**：发现语料泄漏立即作废对应批次并重采。
- **残余限制**：缺少外部 100 份（M2）/ 1,000 份（M3）双人标注真实盲测集。
- **结论**：**限定范围通过**（治理工具与防泄漏校验通过；外部盲测数据执行为 `未验证`，属公开商用前置阻塞）

### 4) `REV-01`｜P0｜移除虚构置信度并显式标示未评估项（M1）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：确认
- **影响**：GUI 校对用户误信“全绿高置信度”漏核关键格；阻塞试点。
- **旧版复现**：PDF 文本层、空置信度格或未回填识别分格在旧 UI 中缺少显式 `Unassessed` 区分。
- **根因**：`TableResult` / GUI 校对层未将“未评估”与“高/低置信度”严格分离。
- **方案**：新增 `src/proofread_engine.h` 明确定义 `CellConfidenceState::{Unassessed, Low, Medium, High, ManuallyVerified}`，区分无真实分数来源与低分项，绝不将 `0` 或缺失伪装为通过，并接入 `src/gui.cpp` 状态栏与面板统计。
- **回归**：`tests/unit_tests.cpp` 新增 `REV-01` 断言（`318/318` 通过）；GUI 双构建零警告。
- **前后对照**：未评估格与真实低分格彻底解耦，UI 显式区分“未评估”计数。
- **交付核对**：GUI / 单元测试已闭环。
- **回退触发与恢复**：若界面渲染异常可按模块回退 `gui.cpp` 高亮层。
- **残余限制**：待真实非开发用户实机确认视觉区分度。
- **结论**：**通过**

### 5) `REV-02`｜P0｜统一表格编辑、撤销/重做与多表状态（M1）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：确认
- **影响**：用户编辑表格、插删行列或切表后撤销错乱或丢失修改；阻塞试点。
- **旧版复现**：`src/gui.cpp` 编辑栈、行列增删与多表切换各自维护临时副本，易产生状态漂移。
- **根因**：缺少统一不可变/快照事务型状态机。
- **方案**：新增 `src/workspace_state.h`（统一 `WorkspaceState` 多表模型、`UndoRedoStack`、编辑/插删行列/合并拆分事务与脏标志追踪）并与 `src/table_editor.h`、`src/gui.cpp` 对接。
- **回归**：`tests/unit_tests.cpp` 覆盖多表切换、插删行列后撤销/重做、置信度与复核标记同步（`318/318` 通过）。
- **前后对照**：编辑、插删行列、多表切换与导出共享单一状态事实源。
- **交付核对**：GUI / 单元测试已闭环。
- **回退触发与恢复**：状态异常时依赖 `SAVE-02` 自动快照恢复原始识别表。
- **残余限制**：复杂 500+ 行手工编辑交互待人工 UI 探索测试进一步补充。
- **结论**：**通过**

### 6) `REV-03`｜P0｜财务数值防静默改值与复核规则（M1）
- **责任人 / 复核人**：工程执行 / 财务场景复核
- **证据等级**：确认
- **影响**：财务/对账场景身份证、银行卡、前导零编号被 Excel 科学计数或丢失精度，以及自动合计误导；阻塞试点。
- **旧版复现**：纯数字长串（18 位身份证/19 位卡号）或 `001234` 易被数值化，且缺少显式禁写 `=SUM` 开关及跨列算术核验。
- **根因**：导出层未区分“纯标识符”与“可计算金额”，也缺少财务规则核查引擎。
- **方案**：新增 `src/financial_value.h`（`classifyFinancialCell` 强制 15+ 位数字、前导零编号、身份证/卡号/发票号/日期代码按文本保护，`parseAmount`/`checkRowColTotals` 规则校验）；接入 `src/xlsx.h`、`src/export_formats.h`、`src/doc_docx.cpp`、`src/main.cpp`（新增 `--no-sum-formulas`）及 `src/gui.cpp`。
- **回归**：`tests/unit_tests.cpp` 全量财务向量通过；`verify_office_interop.py` 在 WPS Spreadsheets v12.0 实机验证 18 位身份证、19 位银行卡、`001234` 与 `=SUM` 重算 100% 精准回读；`verify_gui_e2e.py` 验证 `--no-sum-formulas` 零公式输出。
- **前后对照**：长数字/前导零零静默改值；提供显式关闭自动公式选项。
- **交付核对**：CLI / GUI / XLSX / CSV / DOCX / WPS 实机均闭环；MS Excel 实机待补跑。
- **回退触发与恢复**：通过 `--no-sum-formulas` 或导出为纯文本立即止损。
- **残余限制**：未在 Microsoft Excel 365/2021 实机复跑夹具。
- **结论**：**限定范围通过**（代码、单测、CLI/GUI 及 WPS 实机通过；MS Excel 实机待补测）

### 7) `REV-04`｜P1｜高效率键盘校对与批量复核工作流（M2）
- **责任人 / 复核人**：工程执行 / 产品复核
- **证据等级**：建设
- **影响**：人工核对耗时与易漏审风险；M3 效率目标前提。
- **旧版复现**：缺少一键跳转下一风险格、按风险/未核过滤及批量确认已核流。
- **根因**：校对引擎未暴露索引化风险导航与批量确认原语。
- **方案**：在 `src/proofread_engine.h` 实现 `buildReviewQueue` / `nextPendingRisk` / `markCellVerified` / `markTableReviewed` 并接入 `src/gui.cpp` 快捷键与状态计数，配合原图联动定位。
- **回归**：`tests/unit_tests.cpp` 队列跳转与筛选测试全通过；GUI 双构建通过。
- **前后对照**：支持直接遍历风险格与核验计数；尚未采集 8 名非开发用户的人时对比数据。
- **交付核对**：GUI / 单元测试已交付；用户效率实测待执行。
- **回退触发与恢复**：快捷键与筛选仅作用于视图层，不修改底层数据。
- **残余限制**：缺少 8 名真实目标用户的前后人时/放弃率对照试验。
- **结论**：**限定范围通过**（工程功能与单测通过；非开发用户人时对比试验为 `未验证`）

### 8) `SAVE-01`｜P0｜未保存变更保护（退出/重识别/删页拦截）（M1）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：确认
- **影响**：用户手工校对半小时后误点关闭、重新识别或切换文件直接清空编辑；阻塞试点。
- **旧版复现**：`src/gui.cpp` 在 `WM_CLOSE`、重识别、切图或删除页时缺少统一脏状态确认守卫。
- **根因**：无集中式脏状态机与拦截器。
- **方案**：通过 `src/workspace_state.h` 跟踪精确 `dirty` 标志与编辑版本号，在 `src/gui.cpp` 关闭窗口、清空队列、重新识别与切换文档入口统一拦截并提示保存/放弃/取消。
- **回归**：`tests/unit_tests.cpp` 状态转移测试通过；GUI 双构建通过。
- **前后对照**：消除所有高危无提示清空编辑入口。
- **交付核对**：GUI / 单元测试已闭环。
- **回退触发与恢复**：配合 `SAVE-02` 自动草稿兜底，即使强杀进程也可恢复。
- **残余限制**：无。
- **结论**：**通过**

### 9) `SAVE-02`｜P0｜工程文件、自动草稿与崩溃恢复（M1）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：确认
- **影响**：程序崩溃、系统重启或长表分段校对中断导致工作成果丢失；阻塞试点。
- **旧版复现**：旧版仅支持一次性导出 `.xlsx`/`.docx`，无工程持久化与异常退出恢复机制。
- **根因**：缺少序列化工作区与原子草稿落盘模块。
- **方案**：新增 `src/workspace_io.h`（带版本头 `schemaVersion` 的 JSON 工程读写、原子写盘、启动崩溃草稿检测与恢复/丢弃，且拒绝静默覆盖高版本配置/工程），接入 `src/gui.cpp`。
- **回归**：`tests/unit_tests.cpp` 覆盖往返序列化、断电恢复、损坏草稿降级与高版本拒写（`318/318` 通过）。
- **前后对照**：实现完整工程保存、自动草稿与启动崩溃恢复闭环。
- **交付核对**：GUI / 单元测试已闭环。
- **回退触发与恢复**：草稿文件与原始输入完全分离，永不覆盖源文件。
- **残余限制**：待跨大版本真实升级时做旧版打开新版工程实机复测。
- **结论**：**通过**

### 10) `SAVE-03`｜P1｜批量任务隔离、断点续跑与失败清单（M2）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：建设
- **影响**：大批量转换中途失败后需全量重跑或无失败汇总。
- **旧版复现**：批量执行无持久化任务状态与失败重试清单。
- **根因**：缺少批量任务状态机模块。
- **方案**：新增 `src/batch_state.h`（任务项隔离状态 `Pending/Running/Succeeded/Failed/Cancelled`、失败原因与耗时记录、持久化检查点与仅重跑失败项过滤）。
- **回归**：`tests/unit_tests.cpp` 覆盖断点持久化、恢复及仅重跑失败项测试（`318/318` 通过）。
- **前后对照**：从无断点状态升级为可持久化隔离状态机。
- **交付核对**：核心模块与单测已闭环。
- **回退触发与恢复**：检查点文件损坏时安全回退为新建批任务。
- **残余限制**：千级文件 GUI 批处理长跑压力测试待结合多机实测补强。
- **结论**：**通过**

### 11) `OUT-01`｜P0｜原子导出、锁文件保护与防静默覆盖（M1）
- **责任人 / 复核人**：工程执行 / 桌面复核
- **证据等级**：确认
- **影响**：导出目标被 Excel/WPS 占用或中途磁盘满/取消时，直接写目标路径会毁坏用户原有成品文件；阻塞试点。
- **旧版复现**：旧版直接打开目标 `.xlsx`/`.docx`/`.csv` 截断写入，目标被锁或写入中断时留下 0 字节残缺文件。
- **根因**：缺少“写同目录临时文件 → flush → 原子替换 → 失败清理临时文件”原语。
- **方案**：新增 `src/atomic_export.h`（宽字符 Win32 `MoveFileExW` / `ReplaceFileW` 原子提交、失败自动删除 `.tmp` 且完整保留原目标），接入 `src/xlsx.h`、`src/doc_docx.cpp`、`src/export_formats.h`、`src/gui.cpp`。
- **回归**：`tests/unit_tests.cpp` 原子写盘单测通过；`tools/verify_perf_soak.py` 故障注入实测“目标文件被独占锁定时 CLI 返回非零、旧文件字节 100% 完好、残留 `.tmp` 数为 0”！
- **前后对照**：彻底消除写入失败毁坏已有文件与残留半成品风险。
- **交付核对**：CLI / GUI / XLSX / DOCX / CSV / 故障注入全部闭环。
- **回退触发与恢复**：原目标在替换成功前保持只读不动。
- **残余限制**：跨卷/SMB 网络共享盘替换语义建议在企业部署试点中实测确认。
- **结论**：**通过**

### 12) `OUT-02`｜P0｜真实 Office / WPS 互操作矩阵自动化验证（M1/M2）
- **责任人 / 复核人**：工程执行 / QA 复核
- **证据等级**：确认
- **影响**：仅靠 `openpyxl`/`zipfile` 无法发现 Excel/Word/WPS 打开报“需要修复”、长编号科学计数或公式不重算问题；阻塞正式推广。
- **旧版复现**：仓库原有门禁不含真实宿主 COM 打开与保存回读测试。
- **根因**：缺少真实 Office/WPS 自动化互操作验证脚本与财务压力夹具。
- **方案**：新增 `tools/verify_office_interop.py`，构建含 18 位身份证、19 位银行卡、前导零 `001234`、负数/千分位、`=SUM` 合计、中文 Sheet 名的财务压力夹具及 CLI 实出 `.xlsx`/`.docx`，调用宿主 COM 打开、验证数值/文本回读、重算与 `SaveAs` 往返检查，并检测 `app.Path` 如实区分 WPS 与正版 Microsoft Office。
- **回归**：在本机 **WPS Spreadsheets & Writer v12.0** 实测 `8/8`（4 XLSX + 4 DOCX）全通过 → `out/verify/reports/office_interop_report.json`；显式标注 `microsoft_excel/word = untested_not_installed_on_host`。
- **前后对照**：实现零修复、长编号不失真与公式重算的真实宿主端到端验证。
- **交付核对**：自动化脚本与 WPS 实测已闭环；Microsoft Excel/Word 实机待补跑。
- **回退触发与恢复**：宿主报修复立即阻断发布。
- **残余限制**：本机未安装 Microsoft Excel/Word 365/2021/2019，无法出具微软原生宿主签收。
- **结论**：**限定范围通过**（WPS Office v12.0 全通过；Microsoft Office 宿主为 `未验证`，属 M3 正式推广前置条件）

### 13) `DOC-01`｜P0｜消除整页转 Word 挂死/缺失输出（M1）
- **责任人 / 复核人**：工程执行 / 识别复核
- **证据等级**：确认
- **影响**：彩色教材/公式密集页转 Word 卡死超过 180 秒且 0 字节输出；阻塞 Word 功能对外可用性。
- **旧版复现**：`97d5082` 在 `omni_20_colorful_textbook_jiaocaineedrop_chem-203343.pdf_121.jpg` 卡死于 `PP-FormulaNet_plus-M` 自回归解码 >180s，`docx_public` 仅 `47/48`。
- **根因**：1) `doc_converter.cpp` Stage 6 仅在完成 >=3 个公式后才检查页面预算；2) `engine.h::Engine::runSingleInto` 无 `Ort::RunOptions::SetTerminate()` 看门狗超时机制；3) `FormulaRecModel::recognize` 固定灰度阈值未能归一化彩色底色。
- **方案**：在 `src/engine.h` 增加无竞态 `Ort::RunOptions::SetTerminate()` 看门狗超时与取消支持；在 `src/dl_models.h/.cpp` 改进彩色底背景自适应归一化并透传超时参数；在 `src/doc_converter.cpp` 每次公式推理前强制检查 `36.0s` 页面硬预算与 `2500–12000ms` 单公式上限，超时优雅降级为图片/文本保底。
- **回归**：`omni_20` 连续 3 次单跑均通过（`59.4s / 51.2s / 47.4s`，稳定 `258,532` bytes，NED **98.84%**）；全量 `verify_docx_bench.py --suite all` 实测 **`docx_public` 48/48 (100%)、`docx_scan` 36/36 (100%)**，0 超时 0 缺失 → `out/verify/reports/docx_bench_all_final.json`。
- **前后对照**：`docx_public` 有效输出率 `47/48 → 48/48`，`omni_20` 从 >180s 挂死降至 `48.68s` 且 `Struct=100.0%`。
- **交付核对**：CLI / GUI / 84 份全量基准 / `verify_gates.py` 全部闭环。
- **回退触发与恢复**：单公式超时自动回退为安全裁剪图/OCR 文本，确保文档完整落盘。
- **残余限制**：化学反应式类图示公式的 OMML 语义分仍偏低（`omni_20` 10.63%），不影响文档可用性。
- **结论**：**通过**

### 14) `DOC-02`｜P1｜修复多栏阅读顺序与嵌表裁剪污染（M2）
- **责任人 / 复核人**：工程执行 / 识别复核
- **证据等级**：确认
- **影响**：三栏报纸正文阅读顺序严重错乱、研报嵌表相邻标题误抹白；影响复杂版式 Word 实用性。
- **旧版复现**：`omni_30_newspaper` NED 仅 `25.58%`、Order `66.91%`；`omni_09_research_report` Table TEDS `87.83%`、NED `21.38%`。
- **根因**：1) 顶部跨栏报头/页眉行横跨栏缝阻止了三栏切分；2) Stage 3 表格遮罩矩形过宽导致紧邻表题被连带涂白。
- **方案**：在 `src/doc_converter.cpp` 引入紧致 `confirmedTableMaskRects` 防止表题误抹白，并在 `sortPageItemsReadingOrder` / `emitPageItemsWithColumns` / `flushColSlice` 中支持顶部/底部通栏标题剥离与三栏中缝屏障检测。
- **回归**：全量 `verify_docx_bench.py --suite all`（84 份文档）实测通过 → `out/verify/reports/docx_bench_all_final.json`。
- **前后对照**：`omni_30_newspaper` NED **`25.58% → 99.02%` (+73.44%)**、Order **`66.91% → 100.0%`**；`newspaper` 类别 NED 升至 **88.83%**；`docx_public` 整体 NED **`78.64% → 83.14%` (+4.50%)**；`omni_09` 表 TEDS **`87.83% → 94.30%`**（S-TEDS **98.94%**）。
- **交付核对**：CLI / GUI / 84 份全量基准已闭环。
- **回退触发与恢复**：纯版面排序与裁剪掩码逻辑，可按函数级回退且不影响电子 PDF 路径。
- **残余限制**：`omni_32_newspaper`（三栏内嵌双复杂表）NED 仍为 `58.75%`，作为后续版面增强项持续跟踪。
- **结论**：**通过**

### 15) `DOC-03`｜P1｜Word 导出真实渲染视觉巡检（M2）
- **责任人 / 复核人**：工程执行 / QA 复核
- **证据等级**：确认
- **影响**：OOXML 结构合法不等于真实排版无空白页、断页溢出或图表缺失。
- **旧版复现**：仓库原有 `verify_docx.py` 仅校验 ZIP/XML 结构，未做真实渲染页检查。
- **根因**：缺少宿主转 PDF + 光栅化逐页墨水/空白页/页数异常自动巡检。
- **方案**：新增 `tools/verify_docx_visual.py`，通过 WPS Writer COM 导出 PDF（每 4 份自动回收 COM 规避免费版会话限制）并借助 `PDFium`/OpenCV 逐页计算墨水占比、空白页与孤行溢出检测。
- **回归**：**16/16 文档全部通过** → `out/verify/reports/docx_visual_report.json`（如实记录 `bank_statement_simple_online_1p.docx` 末页 1 行灰色页脚 `is_sparse_orphan`，0 空白页）。
- **前后对照**：建立自动化真实排版视觉回归能力。
- **交付核对**：WPS Writer v12.0 巡检闭环；Microsoft Word 视觉渲染待补跑。
- **回退触发与恢复**：出现空白页或导出崩溃直接判定门禁失败。
- **残余限制**：需在 Microsoft Word 实机复核一次以覆盖字距/行高差异。
- **结论**：**限定范围通过**（WPS Writer v12.0 16/16 通过；Microsoft Word 实机待补测）

### 16) `TAB-01`｜P0｜修复默认 Auto 路由负优化与路由可观测性（M1）
- **责任人 / 复核人**：工程执行 / 识别复核
- **证据等级**：确认
- **影响**：默认出厂 `auto` 模式在暗黑 UI 截图上反而比 `self` 低 `-39.55%`，且失败路由不可观测；阻塞默认模式商用。
- **旧版复现**：`m0_baseline_001/ext12_self_auto.json` 中 `auto` 在 `25_暗黑模式_深色UI表_01.png` 退化至 `4x6 (58.12%)`，致 `ext12 auto` 均分仅 `97.47%`（低于 `self` `98.51%`）、关键数值错高达 `12/436`。
- **根因**：`applyConfiguredPreprocessing` 的 `auto_sense` 在 256px `INTER_AREA` 缩放图上算分位数，把 1px 清晰白色文字糊成暗灰误触发暗黑反转，洗掉深色斑马纹导致塌行；同时 MinerU 兜底缺少行数保护与路由原因透出。
- **方案**：在 `src/recognizer.cpp` 改为在未模糊原图 `bgrIn` 上步长采样计算 `rawP99`，仅对真正低对比度暗图（`rawP99 < 175`）执行反色；加固 MinerU 兜底行数守卫；在 `TableResult` 新增 `routeReason` / `fallbackUsed` 并在 `src/main.cpp` 输出 `route=` 与 `--trace-json`。
- **回归**：`verify.bat --tier golden` (`17/17`)、`--tier dl` (`17/17`)、`ext12` (`final_002`)、`holdout_pub` (`final_002`) 全部通过。
- **前后对照**：`25_暗黑模式` 从 `86.04% → 99.22%`（`01` 号恢复 `6x6` 精确）；`ext12 auto` TEDS **`97.47% → 98.57%`**（反超 `self` `98.51%`），维差 `1 → 0`，`TEDS<60` `1 → 0`，关键数值错 **`12 → 4/436` (-66.7%)**；`holdout_pub auto` 较 `self` Clean +3%、维差 -1、严重数值错 -14。
- **交付核对**：CLI / GUI / Trace JSON / 门禁全部闭环；`src/mineru_table.*` 0 改动。
- **回退触发与恢复**：用户可随时在 UI/CLI 切回 `--algorithm self`；路由原因全程可追踪。
- **残余限制**：`holdout_pub auto` 全集 100 张串行批跑期间触发 `retry_recovered=18`（VLM/ORT 重负载批跑显存/内存压力），建议在批处理大队列中按需控制 VLM 并发与缓存回收。
- **结论**：**通过**

### 17) `TAB-02`｜P1｜无框表列粘连、空列与多行表头治理（M2）
- **责任人 / 复核人**：工程执行 / 识别复核
- **证据等级**：确认
- **影响**：FinTabNet/金融无框表常见孤立 `$`/空占位列及跨列主表头阻断粘连列切分。
- **旧版复现**：`fintabnet_simple_25` 多出 1 列 `$`/`S` 占位列（`26x7` vs GT `26x6`，TEDS `52.07%`）；本轮初版放开跳过表头切分时曾回归切裂 `27_三线表_01/_03` 小数点对齐列。
- **根因**：无线表缺少孤立币种占位列折叠与纯空占位列清理；而 `splitGluedAdjacentColumns` 跳过表头行时未区分“列间宽白沟”与“小数点后 4px 字距”。
- **方案**：在 `src/recognizer.cpp` 实现 `pruneWirelessEmptyAndCurrencySpacerCols`（严格限定 `wireless_table`），并在 `splitGluedAdjacentColumns` 加入宽沟槽下限（`>= max(10, 0.45*colMedianBoxH)`）及小数点/标点/单数值/误差棒（`±`）防切裂守卫。
- **回归**：`verify.bat --tier golden` (`17/17`)、`--tier dl` (`17/17`)、`--tier realworld` (`4/4`)、`ext12` (`self=98.51%`, `27_三线表=99.52%`, 0 维差)、`holdout_pub` (`final_002`) 全通过。
- **前后对照**：`fintabnet_simple_25` 维度精确恢复 `26x6`（TEDS `+7.70%`）；`holdout_pub self` TEDS `83.99% → 84.06%`，`fintabnet_simple` 关键数字错 `249 → 234`（-15 错），`ext12 self` 0.00% 退化。
- **交付核对**：内置引擎与门禁闭环；`src/mineru_table.*` 0 改动。
- **回退触发与恢复**：纯无线表后处理阶段，不影响有框表路径。
- **残余限制**：`fintabnet_complex` 极端多级无框表（TEDS `75.6%–75.8%`）仍受底层模型结构预测能力限制，需持续跟踪并如实在支持边界中说明。
- **结论**：**限定范围通过**（已验证正向收益且零退化；无框复杂财报尚未达到 M3 ≥98% 常规表门槛，需在宣传中明确区分支持边界）

### 18) `TAB-03`｜P1｜电子/混合 PDF 文本层异常检测与跨页误并防护（M2）
- **责任人 / 复核人**：工程执行 / 识别复核
- **证据等级**：确认
- **影响**：损坏 ToUnicode 乱码 PDF 静默吐废字、扫描图+隐形文字混合 PDF 漏检、不连续页码选页误合并为一张表。
- **旧版复现**：旧版 `pdf_text.cpp` 未校核字形流乱码比例与大尺寸嵌图扫描页，且 `--pdf-pages "1,3"` 会将非连续页强行拼入同一流水表。
- **根因**：缺少字形有效性门槛、混合扫描页判定与非连续页号/显式账户期别冲突保护。
- **方案**：在 `src/pdf_text.cpp` 新增 `isGlyphStreamUsable()`（>8% `U+FFFD`/PUA 乱码回退 OCR）、`pageHasLargeEmbeddedScanImage()` 混合扫描判定与非连续页号强制分段；在 `src/pdf_merge.h` 增加账户/期别元数据冲突防误并守卫。
- **回归**：`tests/unit_tests.cpp` 新增冲突防误并单测；`verify.bat --tier pdf` (`2/2`) 与 `--pdf-pages "1,3"` 实测输出独立双工作表 `['第1页', '第3页']`；`verify.bat --tier golden` (`17/17`) 通过。
- **前后对照**：杜绝非连续页误并与乱码文本层静默出垃圾表。
- **交付核对**：CLI / GUI / PDF 门禁与单测全部闭环。
- **回退触发与恢复**：误判回退 OCR 仅增加单页耗时，不损数据正确性。
- **残余限制**：极端自定义加密字库需结合更多真实政企样本持续扩充规则。
- **结论**：**通过**

### 19) `ARCH-01` & `ARCH-02`｜P1｜模块化拆解与运行配置/策略一致性修复（M2）
- **责任人 / 复核人**：工程执行 / 架构复核
- **证据等级**：确认
- **影响**：单体 `gui.cpp` 状态耦合高且存在空 `if (modelCachePolicy)` 死代码缺陷。
- **旧版复现**：`src/gui.cpp` 中编辑/撤销/财务校验/原子落盘/草稿恢复强耦合，`modelCachePolicy` 条件分支为空实现。
- **根因**：历史快速迭代未拆分纯逻辑头模块。
- **方案**：拆出 6 个零 Win32/GUI 耦合、可秒级单测的纯 C++17 核心头模块（`src/financial_value.h`、`src/proofread_engine.h`、`src/workspace_state.h`、`src/atomic_export.h`、`src/workspace_io.h`、`src/batch_state.h`），并修复 `src/gui.cpp` 中 `modelCachePolicy` 空 `if` 缺陷；所有模块同步纳入 `tests/unit_tests.cpp` 与双构建体系（`/W4 /WX`）。
- **回归**：`tests/unit_tests.cpp` 新增 99 项断言（总计 `318 passed, 0 failed`）；MSVC + CMake 双构建 0 警告。
- **前后对照**：核心业务状态机从 GUI 强耦合转为 100% 单元测试覆盖的可复用组件。
- **交付核对**：源码 / 单元测试 / 双构建闭环。
- **回退触发与恢复**：纯模块化头文件结构清晰，易于单模块回退。
- **残余限制**：`gui.cpp` 视觉绘制与 Win32 消息循环部分仍可于后续版本继续拆分。
- **结论**：**通过**

### 20) `PERF-01`｜P0｜性能基线、资源上限、故障注入与千页耐力验证（M1/M2）
- **责任人 / 复核人**：工程执行 / QA 复核
- **证据等级**：确认
- **影响**：大批量/长时间连续运行内存泄漏、临时文件堆积或异常输入静默丢页；阻塞 M2 试点。
- **旧版复现**：仓库缺少自动化时延分位、峰值 RSS、故障注入与 1,000 页连续耐力测试脚本。
- **根因**：未建设性能与稳定性专项压测工具。
- **方案**：新增 `tools/verify_perf_soak.py`，覆盖 3 类基准耗时/峰值内存、4 项故障注入（严格离线缺模型、错误 PDF 密码、目标文件独占锁定保留原档、非法页码范围）及 1,000+ 页连续耐力压测与临时目录增量监控。
- **回归**：最终二进制实测 `overall_ok=True` → `out/verify/reports/perf_soak_report.json`（处理 **1,007 页**，0 失败，首/末 10 轮峰值内存 `19.32 → 19.39 MB`，临时文件净增 `0`，4 项故障注入全绿）。
- **前后对照**：首次产出可复现的千页稳定与故障恢复实测证据。
- **交付核对**：参考机实测闭环；多硬件矩阵待外部机器补跑。
- **回退触发与恢复**：峰值内存异常或临时文件净增 > 0 时阻断发版。
- **残余限制**：单次参考机千页压测按 PLAN.md §13.2 不能替代多机型长期实测会话统计。
- **结论**：**限定范围通过**（参考机千页与故障注入通过；多机型低配/老 CPU 矩阵待补测）

### 21) `CI-01` & `CI-02`｜P0｜自动化发布门槛守卫与 GUI 端到端冒烟（M1/M2）
- **责任人 / 复核人**：工程执行 / 发布复核
- **证据等级**：确认
- **影响**：防止静默放宽 Golden 豁免、遗漏许可审计、漏测 GUI 可启动性与离线 CLI 行为。
- **旧版复现**：`.github/workflows/ci.yml` 未强制检查 `golden_manifest.json` 豁免上限、许可合规与 DOCX 零缺失，且无 GUI E2E 冒烟。
- **根因**：缺少统一量化门禁执行器与 GUI 自动化冒烟脚本。
- **方案**：新增 `tools/verify_gates.py`（强制校验 Golden 豁免不超过冻结值 `37+11`、精度报告阈值及 `docx_all` 零缺失）与 `tools/verify_gui_e2e.py`（GUI `--health-check`、CLI `--strict-offline --no-sum-formulas --trace-json` 及升级回滚演练），并接入 `.github/workflows/ci.yml`。
- **回归**：`tools/verify_gates.py` 输出 `[GATE PASSED]`；`tools/verify_gui_e2e.py` 输出 `overall_ok=True` → `out/verify/reports/gui_e2e_report.json`。
- **前后对照**：门禁从“仅看编译与均分”升级为强制豁免冻结 + 零缺失 + 许可 + E2E 闭环。
- **交付核对**：脚本与 CI 配置已交付；干净虚拟机多环境首启矩阵待外部资源补测。
- **回退触发与恢复**：任一门禁失败即自动阻断 CI 合并与发版。
- **残余限制**：完整 Win32 GUI 鼠标键盘 UIAutomation 与多机型首启矩阵待后续补齐。
- **结论**：**限定范围通过**（自动化门禁、CLI/GUI 冒烟与回滚演练通过；多机干净环境矩阵待补测）

### 22) `PRIV-01`｜P0｜严格离线模式、零静默外联与脱敏离线包（M1）
- **责任人 / 复核人**：工程执行 / 安全复核
- **证据等级**：确认
- **影响**：涉密/财务用户要求断网环境 100% 不外联、不上传业务文档，且制作离线包不夹带个人配置/凭据/历史路径；阻塞试点。
- **旧版复现**：CLI/GUI 缺少全局严格离线硬开关，离线包生成配置未显式固化 `strictOfflineMode: true` 与隐私清洗说明。
- **根因**：网络开关分散在各功能入口，缺少统一硬拦截与离线包卫生规范。
- **方案**：在 `src/main.cpp` 与 `src/gui.cpp` 落地 `--strict-offline` / `strictOfflineMode` 全局硬开关（阻断模型自动下载、云 OCR 与更新探测），加固 `src/offline_bundle.cpp` 输出脱敏干净配置（固化 `strictOfflineMode: true`，零凭据/零用户路径），并编写 `docs/compliance/privacy_and_data_flow.md`。
- **回归**：`tests/unit_tests.cpp` 严格离线测试通过；`verify_gui_e2e.py` 与 `verify_perf_soak.py` 实测 `--strict-offline` 缺模型时立即本地报错退出、零外联尝试。
- **前后对照**：离线边界从“默认不上传”升级为“显式可验证硬阻断 + 完整数据流台账”。
- **交付核对**：CLI / GUI / 离线包生成器 / 隐私文档已闭环。
- **回退触发与恢复**：任何疑似意外外联立即按 REL-02 撤回版本。
- **残余限制**：建议在企业防火墙/Wireshark 抓包隔离机完成一次第三方零出站流量签收。
- **结论**：**通过**

### 23) `LEGAL-01`｜P0｜全量依赖与模型权重许可证合规台账（M1）
- **责任人 / 复核人**：工程执行 / **外部法务待签字**
- **证据等级**：确认
- **影响**：商业发行前必须厘清所有第三方二进制、开源代码及 27 个模型权重（含 MinerU 阈值条款与 YOLO11 AGPL-3.0 风险）的商用再分发边界；阻塞商业对外发布。
- **旧版复现**：`NOTICE` 遗漏 `minidocx`、`pugixml` 及多项扩展模型权重声明，且缺少自动化发包合规核查。
- **根因**：扩展模型增量引入时未同步更新许可台账与审计门禁。
- **方案**：补全 `NOTICE` 声明，建立 `docs/compliance/license_ledger.md`（覆盖代码、运行库、27 个模型权重及 MinerU 1 亿 MAU / 2,000 万美元月收入阈值与在线服务显著标识要求），新增 `tools/audit_licenses.py` 接入 CI 并显式标记 `WatermarkDet_YOLO11` AGPL-3.0 风险。
- **回归**：`tools/audit_licenses.py` 运行 `PASS (errors=0, warnings=1)` → `out/verify/reports/license_audit.json`。
- **前后对照**：全部第三方组件与权重 100% 可追溯，并已自动识别高风险权重。
- **交付核对**：台账、NOTICE 与审计工具已闭环；外部法务书面审核尚未完成。
- **回退触发与恢复**：商用版发包前若未替换为 Apache-2.0 检测器，直接从商业发行清单剔除 `WatermarkDet_YOLO11`。
- **残余限制**：`WatermarkDet_YOLO11` AGPL-3.0 处置方案及商业 EULA 需外部律师书面签字，本文档不替代法律意见。
- **结论**：**阻断**（工程台账与审计工具就绪，但商用分发受限于外部法务签字及 YOLO11 权重剥离/替换决策）

### 24) `REL-01`、`REL-02`、`BIZ-01`、`BIZ-02`｜P0–P2｜可信签名发布、升级回退、商业承诺与企业交付（M1–M4）
- **责任人 / 复核人**：发布工程 & 产品 / 外部证书与运营负责人
- **证据等级**：建设 / 演练确认
- **影响**：无签名导致 Windows SmartScreen 拦截；无回退导致升级故障扩大；无书面边界导致售后与企业交付争议。
- **旧版复现**：`package_release.py` 与 `release.yml` 未强制 Authenticode 签名/时间戳/验签；缺少升级中断与回滚自动化演练；缺少支持矩阵与企业交付手册。
- **根因**：原发布链路面向开源免费分发，未达商业级可信交付要求。
- **方案**：
  - `REL-01`：改造 `scripts/package_release.py` 与 `.github/workflows/release.yml`，实现“固定构建 → Authenticode 签名 + RFC3161 时间戳 → `signtool verify` → 打包 → 基于已签名字节生成 S2ED 差分与摘要”，并阻断未签名正式 `v*` 标签公开发布。
  - `REL-02`：在 `src/gui.cpp` 新增 `--health-check` 自检入口，并在 `tools/verify_gui_e2e.py` 完成“基线健康检查 → 升级前备份 → 中断升级保护旧版 → 故障升级检测并自动回滚恢复”完整实机演练。
  - `BIZ-01` / `BIZ-02`：编制 `docs/compliance/support_matrix_and_terms.md`（硬件/系统/Office/离线边界/人工复核责任/支持分级/退款与数据清除政策）与 `docs/compliance/enterprise_deployment_runbook.md`（固定版本、静默部署、共享模型、CLI 集成、禁网验证、回滚卸载与客户验收清单）。
- **回归**：`tools/verify_gui_e2e.py` `rel02_upgrade_rollback_drill` 全 4 步 `ok=True`；`verify.bat --tier release --build-dir build` 全绿。
- **前后对照**：发布签名流水线、升级回滚演练与商业/企业交付文档全部落地。
- **交付核对**：
  - `REL-02`：**通过**（本机演练闭环；多变体含 CUDA 实机升级待补）
  - `REL-01`：**阻断**（流水线 100% 就绪，但缺少外部代码签名证书，不得用于正式公开渠道）
  - `BIZ-01`：**限定范围通过**（支持矩阵与条款草案已就绪；真实试点购买/退款/用户留存与工单成本统计待商业运营启动）
  - `BIZ-02`：**限定范围通过**（企业交付手册与 CLI 集成验收脚本就绪；需待真实客户隔离环境空机签收）
- **回退触发与恢复**：出现静默错值、数据丢失、意外外联、大面积首启失败、签名异常或授权争议时，立即暂停推送 `update.json`、保留证据并按 `REL-02` 引导用户切回上一已验证版本。
- **残余限制**：外部代码签名证书采购、真实商业支付/退款流程演练及首批客户隔离环境签收。
- **结论**：`REL-02` **通过**；`BIZ-01`/`BIZ-02` **限定范围通过**；`REL-01` **阻断**（缺外部签名证书）
