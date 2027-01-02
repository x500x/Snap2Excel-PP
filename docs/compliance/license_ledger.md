# Snap2Excel-PP 开源许可、模型权重与第三方运行时合规台账（LEGAL-01）

> **重要合规说明**：本台账由工程团队结合仓库源码、`NOTICE`、`LICENSES/`、`resources/models.json` 与 `build/` 运行时清单自动核对并整理（可通过 `python tools/audit_licenses.py` 复核）。涉及商业收费、企业大客户分发与特定模型权重（尤其 `WatermarkDet_YOLO11` 与 `MinerU` 附加条款）的最终法律意见，**仍须由执业法律顾问完成正式签审（当前状态：待外部法务签审）**。

---

## 1. 自研核心与衍生源码许可台账

| 组件 / 文件范围 | 许可证 | 关键条款与商业分发要求 | 风险等级 |
| --- | --- | --- | --- |
| Snap2Excel-PP 自研核心源码（`src/*`，除 MinerU 移植文件外） | Apache License 2.0 | 允许商用、修改与闭源衍生，须保留版权声明与 `LICENSE`/`NOTICE`。 | 低（宽松） |
| MinerU 移植模块（`src/mineru_table.h/.cpp`、`src/mineru_vlm.h/.cpp`）及链接该模块的发布二进制 | **MinerU Open Source License**（Apache-2.0 + 附加条款，见 `LICENSES/MinerU-Open-Source-License.txt`） | 1. 合并口径 **MAU > 1 亿** 或 **月总收入 > 2000 万美元** 须另行获取 MinerU 商业授权；<br>2. 向第三方提供**在线服务**时必须在界面或公开文档显著位置标明使用了 MinerU；<br>3. 违反上述任一条款将自动终止授权；<br>4. 仓库硬红线：`mineru_table.*` 保持冻结对照移植，自研引擎与 MinerU 清晰隔离。 | **中（条件商用，需监控规模与在线场景）** |

---

## 2. 编译期链接与随包分发第三方库 / 运行时 DLL 台账

| 组件 | 位置 / 文件 | 许可证 | 随包分发义务 | 适用变体 |
| --- | --- | --- | --- | --- |
| ONNX Runtime | `onnxruntime.dll`, `onnxruntime_providers_shared.dll`, `onnxruntime_providers_cuda.dll` | MIT License | 保留版权与 MIT 声明（已列入 `NOTICE`） | 全变体（CUDA EP 仅 `cuda-ocr`/`cuda-full`） |
| Microsoft DirectML | `DirectML.dll` | Microsoft DirectML Redistributable License | 随 Windows 应用再分发，保留声明（已列入 `NOTICE`） | 全变体 |
| OpenVINO & oneTBB | `openvino*.dll`, `tbb*.dll`, `cache.json` | Apache License 2.0 | 保留 Apache-2.0 与 `NOTICE` | 全变体 |
| Khronos OpenCL ICD Loader | `OpenCL.dll` | Apache License 2.0 | 保留 Apache-2.0 与 `NOTICE` | 全变体 |
| LLVM OpenMP | `libomp.dll` | Apache-2.0 with LLVM Exception | 保留声明（已列入 `NOTICE`） | 全变体 |
| OpenCV 5.0.0（静态链接） | `third_party/opencv5_install` | Apache License 2.0（含 `etc/licenses/` 子依赖声明） | 保留版权声明；发行说明/合规包注明 `etc/licenses/` | 全变体 |
| PDFium | `pdfium.dll` | BSD 3-Clause（原 Foxit 版权 + Chromium 子依赖） | 保留 BSD-3-Clause 与 `third_party/pdfium/licenses/` 归属 | 全变体 |
| llama.cpp / ggml | `llama.dll`, `mtmd.dll`, `ggml*.dll` | MIT License | 保留 MIT 声明 | 全变体（`ggml-cuda.dll` 仅 CUDA 包） |
| Clipper 6.4.2 | `third_party/clipper.*` | Boost Software License 1.0 | 仅源码分发要求保留许可头，二进制无附加限制 | 全变体 |
| nlohmann/json 3.11.3 | `third_party/json.hpp` | MIT License | 保留 MIT 声明 | 全变体 |
| minidocx | `third_party/minidocx` | MIT License | 保留 MIT 声明（已补充写入 `NOTICE`） | 全变体 |
| pugixml 1.13 | `third_party/minidocx/3rdparty/pugixml-1.13` | MIT License | 保留 MIT 声明（已补充写入 `NOTICE`） | 全变体 |
| miniz | `third_party/miniz` | MIT License | 保留 MIT 声明 | 全变体 |
| microtar | `third_party/microtar` | MIT License | 保留 MIT 声明 | 全变体 |
| MSVC C++ Redistributable | `MSVCP140*.dll`, `VCRUNTIME140*.dll` | Microsoft Visual Studio Redistributable Terms | 仅允许以未修改原文件随使用 VS 编译的程序再分发 | 全变体 |
| NVIDIA CUDA 12 / cuDNN 9 Runtime | `cudart64_12.dll`, `cublas*.dll`, `cudnn*.dll` | NVIDIA CUDA Toolkit & cuDNN EULA | 仅随独立可选 CUDA 加速包分发，不得违反 NVIDIA 再分发列表 | 仅 `cuda-vlm` / `cuda-ocr` / `cuda-full` |

---

## 3. 运行时按需下载模型权重合规台账（`resources/models.json`）

> 所有模型权重均**不包含在源码仓库或默认安装包内**，由用户按需下载或通过企业离线包部署。

| 模型族 / 目录 | 来源与上游项目 | 许可证 | 商用 / 再分发风险与处置建议 |
| --- | --- | --- | --- |
| `PP-OCRv6_*`、`PP-OCRv5_*`、`PP-LCNet_*`、`SLANet*`、`SLANeXt_*`、`RT-DETR-L_*`、`PP-DocLayout*`、`UVDoc`、`PP-FormulaNet_plus-M` | PaddlePaddle / PaddleOCR / PaddleX | Apache License 2.0 | **低风险**：允许商用与企业内网离线分发，须保留 PaddlePaddle 归属声明。 |
| `LaMa` (Big-LaMa FP32) | Samsung AI Center (`advimman/lama`) | Apache License 2.0 | **低风险**：允许商用与离线分发，保留版权声明。 |
| `RealESRGAN_x4v3` | Tencent ARC / Xintao Wang | BSD 3-Clause | **低风险**：允许商用，须保留 BSD-3-Clause 版权与免责声明。 |
| `WiredLineUNet` | Snap2Excel-PP 导出权重 | Apache License 2.0 | **低风险**：随项目协议分发。 |
| `MinerU2.5-Pro-1.2B`（GGUF + mmproj） | OpenDataLab / MinerU | **MinerU Open Source License** | **中风险（条件商用）**：与主程序 MinerU 代码同受 1 亿 MAU / 2000 万美元月营收门槛及在线服务显著标识约束；离线桌面端分发需同步附带 `LICENSES/MinerU-Open-Source-License.txt`。 |
| **`WatermarkDet_YOLO11`** | YOLO11 架构导出权重 | **高关注：上游 Ultralytics YOLO11 为 AGPL-3.0** | **高风险（发版前法务必审）**：若未取得 Ultralytics 商业授权，商业闭源发行版或收费版**严禁将 AGPL-3.0 训练/导出权重默认捆绑进商业发行包**。工程隔离方案：该模型当前为可选扩展模型，缺失时自动回退至内置 OpenCV 零依赖水印检测；商业版应默认剔除该权重或替换为 Apache-2.0 架构（如 RT-DETR / PP-YOLOE）重新训练的检测器。 |

---

## 4. 各发布包变体合规清单核验

`scripts/package_release.py` 已在主包与完整包根目录随附 `LICENSE`、`NOTICE` 与 `LICENSES/MinerU-Open-Source-License.txt`。

| 发布包变体 | 内含合规文件 | 特殊合规注意事项 |
| --- | --- | --- |
| `Snap2Excel-PP-win64.zip` | `LICENSE`、`NOTICE`、`LICENSES/MinerU-Open-Source-License.txt` | 含 MinerU 移植代码、DirectML、OpenVINO、PDFium、MSVC Runtime；不含 CUDA/cuDNN；不含模型权重。 |
| `Snap2Excel-PP-cuda-vlm.zip` | 叠加至主包（需主包已含 `NOTICE`） | 含 NVIDIA `cudart64_12` / `cublas*` 与 `ggml-cuda.dll`，须遵守 NVIDIA CUDA Redistributable EULA。 |
| `Snap2Excel-PP-cuda-ocr.zip` | 叠加至主包 | 含 ONNX Runtime CUDA EP 与 NVIDIA CUDA 12 / cuDNN 9 Redistributable。 |
| `Snap2Excel-PP-win64-cuda-full.*` | `LICENSE`、`NOTICE`、`LICENSES/` | 完整集合上述全部运行时与声明；不含模型权重。 |
| 企业离线模型包（`offline_bundle`） | `manifest.json` + 建议随包附带 `NOTICE` | **若企业采购商业闭源授权，构建离线包时建议排除 `WatermarkDet_YOLO11` 并按需评估是否包含 `MinerU2.5-Pro-1.2B`。** |

---

## 5. 待外部确认阻塞项

- [ ] **执业法务最终签审**：核定 `MinerU Open Source License` 在商业收费与企业私有化部署中的合同边界，以及 `WatermarkDet_YOLO11` 的剔除或替换方案。
- [ ] **第三方许可证正文打包完备性**：建议在未来发行脚本中同步归档 `third_party/pdfium/licenses/` 与 `third_party/opencv5_install/etc/licenses/` 精简摘要至 `LICENSES/third_party/`。
