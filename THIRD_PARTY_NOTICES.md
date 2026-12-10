# Third-Party Notices

YGShot 以 **GNU Affero General Public License v3.0（AGPL-3.0）** 发布，完整许可全文见仓库根目录 [LICENSE](./LICENSE)。

YGShot 在实现过程中移植、改写或集成了下列开源项目。每条都标注了实际使用位置，可由源码注释交叉核对。**未在此列出的项目，本项目未使用其任何代码。**

---

## A. 继承型许可（Copyleft）—— 与本项目 AGPL-3.0 相互兼容

### 1. webadderallorg/Recordly（AGPL-3.0）
- Repository: https://github.com/webadderallorg/Recordly
- 使用内容（视频剪辑器运镜与时间轴）：
  - 运镜弹簧曲线的 240Hz 预采样与临界阻尼参数（移植自其 `zoomTransition.ts` 思路）
  - 时间轴分段模型（参考其 `videoTimelineSegments.ts`）
  - 相邻镜头直连平移的最大间隔常量 `kZoomConnectMaxGapMs = 900`
  - 自动缩放镜头聚类的合并阈值 2500ms / 停留区间 450~2600ms / 移动半径 <2% 判定
  - 定向运动模糊
- License: GNU Affero General Public License v3.0
- 说明：AGPL-3.0 是本项目整体许可的直接原因，本项目按 AGPL-3.0 第 5 条提供全部对应源码。

### 2. k7airos/PastePlus（GPL-3.0）
- Repository: https://github.com/k7airos/PastePlus
- 使用内容（录屏音频采集）：
  - WASAPI 采集的双路径设计（事件驱动 + 轮询回退）
  - `IAudioClient` 不能二次 `Initialize` 的规避方式
  - 以 QPC 时间戳按音频包尾换算期望视频帧号
- License: GNU General Public License v3.0

### 3. mg-chao/snow-shot（GPL-3.0-or-later）
- Repository: https://github.com/mg-chao/snow-shot
- 使用内容（截图智能选区与视觉处理）：
  - 智能选区框缓动时长（Soft 档 101ms / Fast 档 67ms）
  - 窗口 / UI 控件层级吸附模型（对齐其 `screenshotintelligentselectionmodel.cpp` 的层级判定与补盲逻辑）
  - 选区紧凑合并（CompactionPlan 同款合并策略）
  - OKLab 主背景色提取用于工具条取色
  - 小角度倾斜校正（`alignSmallTilts`）
  - Ink Bounds 内容边界收敛
- License: GNU General Public License v3.0 or later
- 说明：本仓库**不包含** snow-shot 的源码副本，`third_party/snow-shot/` 已被 `.gitignore` 排除；上述为算法与参数层面的移植。

---

## B. 宽松型许可（Permissive）—— 保留声明即可

### 4. uinaqx/FoxRec（MIT License）
- Repository: https://github.com/uinaqx/FoxRec
- 使用内容（运镜贝塞尔求解）：
  - `ZoomBezierCurve` 求解器移植：先 7 次牛顿迭代，不收敛则退回 18 次二分
  - 三次贝塞尔控制点 `(0.65, 0, 0.35, 1)` 与五次贝塞尔缓动参数
- License: MIT License
- Copyright (c) 2026 神烦老狗 (Original DogSC)
- Copyright (c) 2026 uinaqx (FoxRec Windows adaptation & enhancements)

### 5. MrTangLuyao/sniplite（MIT License）
- Repository: https://github.com/MrTangLuyao/sniplite
- 使用内容：PP-OCRv6 Tiny ONNX 推理管线（SSE2 预处理、DBNet 连通域框提取、多线程行识别、几何表格还原）、8 条带稀有哈希的长截图拼接（`scroll.c`）、无边框自动收起的 OCR 面板（`ocr_ui.c`）、PE Overlay 自解压 ZIP 设计。
- License: MIT License

### 6. CM-idea/SnowAir（Apache License 2.0）
- Repository: https://github.com/CM-idea/SnowAir
- 使用内容：离线翻译工作流设计、语言文种识别与自动方向切换（`TranslateLangs`）、小图上采样预处理、单字误检过滤、水平拖动条交互、音频采集双路径参考。
- License: Apache License 2.0
- 依 Apache-2.0 第 4 条：本项目对上述部分的复用已作改写，未使用其项目名称或商标。

### 7. ONNX Runtime（MIT License）
- Repository: https://github.com/microsoft/onnxruntime
- 使用内容：本地 CPU 神经网络推理（`onnxruntime.dll`）。
- License: MIT License

### 8. PaddleOCR / PP-OCRv6 Tiny Models（Apache License 2.0）
- Repository: https://github.com/PaddlePaddle/PaddleOCR
- 使用内容：离线中英文文字检测与识别模型（`PP-OCRv6_det_tiny.onnx`、`PP-OCRv6_rec_tiny.onnx`）。
- License: Apache License 2.0
- 依 Apache-2.0 第 4 条：模型文件未作修改，未使用 PaddlePaddle 名称或商标背书本项目。

### 9. Bergamot Translator & BergamotTranslatorSharp（MPL-2.0 / MIT）
- Repositories: https://github.com/browsermt/bergamot-translator, https://github.com/Freeesia/BergamotTranslatorSharp
- 使用内容：本地 CPU 神经机器翻译动态库（`bergamot.dll`）。
- License: MPL-2.0 / MIT

### 10. Mozilla Firefox Translations INT8 Models（CC-BY-4.0 / MPL-2.0）
- Source: Mozilla Firefox Translations Data (`moz-fx-translations-data--303e-prod-translations-data`)
- 使用内容：离线中英（`zh-en`、`en-zh`）INT8 量化翻译模型、词汇短列表与 SentencePiece 词表。
- License: CC-BY-4.0 / MPL-2.0

### 11. dlbeer/quirc（ISC License）
- Repository: https://github.com/dlbeer/quirc
- 使用内容：内嵌离线二维码识别（`third_party/quirc/`，编译为 `quirc.lib` 并直接调用 `quirc_begin` / `quirc_end`）。
- License: ISC License

### 12. getopenscreen/openscreen（MIT License）
- Repository: https://github.com/getopenscreen/openscreen
- 使用内容：仅一处思路参考——录屏丢帧时以 `devicePosition` 间隔（gap）检测作为补帧回退判定，无代码移植。
- License: MIT License

---

## 关于许可合规

- 本项目整体以 AGPL-3.0 发布：任何人分发 YGShot 或其衍生作品，必须一并提供完整对应源码，且不得附加额外限制。
- A 档三个项目与本项目许可相互兼容（GPL-3.0 / GPL-3.0-or-later / AGPL-3.0 均可并入 AGPL-3.0 作品）。
- B 档项目的版权声明与许可文本保留于本文件；若需各许可证全文，请访问上列仓库获取。
- 本项目未使用上述项目的名称、商标或图标暗示其为本项目背书。
