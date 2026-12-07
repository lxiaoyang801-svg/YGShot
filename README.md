# YGShot 1.2

> **最牛逼的截图画布工具**  
> 遥遥领先！！！
> 这么好的工具你咋不告诉我？
[![Platform](https://img.shields.io/badge/Platform-Windows%207%20SP1%20%2F%2010%20%2F%2011%20x64-0284c7.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![Language](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![Portable](https://img.shields.io/badge/Portable-Single%20EXE-16a34a.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![QQ Group](https://img.shields.io/badge/QQ%E4%BA%A4%E6%B5%81%E7%BE%A4-1136968890-12b7f5.svg)](#加入-qq-交流群)

**YGShot** 是一款基于 **C++20 / Win32 / Direct3D 11 / Direct2D 1.1 / DirectComposition / DirectWrite** 原生开发的 Windows 绿色便携截图、标注、演示画布、60FPS 滚动长截图、离线 OCR、离线翻译与截图收藏管理工具。

静态链接 MSVC 运行时（`/MT`），无需安装、不写脏目录，**单文件 `YGShot.exe`（约 13.0 MB，已内置离线 PP-OCRv6 Tiny 模型）** 开箱即用；所有配置与数据 100% 存储于程序同目录。

---

## 核心特性

### 1. 极速呼出与零卡顿保存
- **DXGI Desktop Duplication 多屏直采**：优先从显卡直读桌面合成帧，配合 1×1 隐形窗唤醒静止桌面与 10 秒熔断退避机制（旋转屏 / HDR / UAC / 远程桌面自动 0.01ms 回退 GDI），杜绝闪退与黑块。
- **延迟按需加载 + 30 秒空闲深度回收**：7 个图形/组件 DLL 采用 `/DELAYLOAD` 延迟加载，托盘冷启动常驻私有工作集低至 **0.15 ~ 0.36 MB（4 线程）**；全模块空闲 30 秒后自动释放全屏 RenderTarget、DXGI 缓冲与后台线程并收缩工作集。
- **零阻塞异步保存**：WIC PNG 采用 `WICPngFilterSub` 快速滤波（编码提速 3~5 倍），配合独立后台 I/O 线程异步写盘与写入收藏夹，点保存/复制瞬间关闭界面；退出时自动排空队列确保文件 100% 完整落盘。

### 2. 全功能高精度矢量标注截图（默认 `Ctrl + 1`）
- **三层融合智能选区与精准取色**：融合顶层/子窗口 HWND + 异步 Windows UI Automation 控件树 + 视觉矩形补盲，支持滚轮 / `Tab` 丝滑切换父子控件层级与缓动选框；实时放大镜取色支持按 `Shift` 一键切换 `HEX / RGB` 格式、按 `C` 复制当前格式色值。
- **丰富标注工具**：
  - 形状组：矩形、椭圆、三角形、直线、箭头、标尺测距（支持自定义比例尺/单位/小数位与双击原位直改）、角度测量（`180° / 360°`、角度/弧度）
  - 画笔组：自由画笔、半透明荧光笔（支持按 `Shift` 拉直线）
  - 遮挡组：像素马赛克、高斯模糊、**智能橡皮擦（双阶段内容识别背景填充）**（均支持**矩形框选**与**画笔自由涂抹**双模式，支持连续叠加消除与移动重算）
  - 特色工具：局部放大镜（圆形/方形双形态、`1.5x ~ 4.0x` 无级调节）、自动递增步骤序号、多行自由文字（支持系统字体选择、字号、粗体/斜体、自定义描边与颜色拾取）、斜向平铺自定义水印
- **多区域自由添加与异形透明合成**：框选后可通过工具条按钮或**再次按下截图快捷键**连续添加多个选区（选中子区域按 `Del` 删除、支持单独微调或 `Ctrl` 整体平移）；复制、保存、钉图、OCR 与翻译时自动按屏幕拓扑紧凑消隙合并（保留重叠异形与透明通道，多区域贴图自动沿异形外轮廓绘制 2px 实线蓝框并支持空白区鼠标穿透）。
- **完整编辑体验**：支持矢量图元选中二次拖动与属性调整、多级 `Undo / Redo`。

### 3. GPU 加速全屏实时演示画布（默认 `Ctrl + 2`）
- **D3D11 + Direct2D 1.1 + DirectComposition** 硬件加速渲染（老旧显卡或无 DComp 环境自动无缝回退软件层，不依赖静态导入 `dcomp.dll`）。
- **演示利器**：鼠标穿透模式（默认 `Tab` 一键切换，可在设置中心自定义，也可通过工具条切换；可边操作底层软件边保留标注）、渐隐激光笔、全套矢量标注（含智能橡皮擦、测距、角度、水印、圆/方放大镜）、聚光灯高亮、透明 / 白板 / 黑板三态画布、鼠标点击波纹特效、实时按键 OSD 显示。

### 4. 60FPS 双向滚动长截图
- **高速采帧 + 纯整型特征匹配内核**：优先走 DXGI 局部非阻塞 60FPS 采帧，支持**纵向与横向双向滚动拼接**，结合 L1/L2 缓存高亮特征表与 `nth_element` 线性截尾均值，单帧计算低至毫秒级。
- **深度覆盖清洗**：向下滚动时回退覆盖高达 2/3 内容视口高度，有效消除聊天窗口/网页底部的悬浮 `↓` 按钮重影与半透明渐变遮罩发灰。
- **强鲁棒性**：自动识别固定顶栏/底栏与**左右静止侧栏（单框跨分栏时自动首屏唯一保留静止侧栏并在延伸区按主底色平滑纯色延展，杜绝侧栏重复平铺）**、停稳尾部清晰帧刷新、超速失配绝不污染基准帧（微回滚即可自动接回续拼）。
- **一键自动滚动**：点击自动滚动后光标自动移入选区中心并自适应滚轮步长，移回控制条自动暂停；支持右侧实时长图缩略图预览与长图直接 OCR。

### 5. 离线 OCR 文字识别 & 离线中英互译（默认原图覆盖 + 原图对照）
- **仿 Snow Shot 原图覆盖显示**：识别与翻译结果默认直接贴合原图排版覆盖显示（带 OKLab 背景采样、倾斜文本框仿射旋转贴合与划词 `Ctrl+C` 复制，不烧录进导出图片），并在旁侧提供可拖拽「原图对照」预览卡；设置中心支持一键切回传统侧边面板。
- **开箱即用离线 OCR**：单 EXE 内置 **PP-OCRv6 Tiny** 检测/识别模型与 ONNX Runtime（通过 PE Overlay 按需释放至同目录 `data\runtime\`），独立 Worker 进程隔离推理，支持倾斜文本拉正、旋转逻辑阅读序、选区拖动缩放时流式随动识别与表格/Markdown 结构还原。
- **可选外置离线翻译**：基于 **Bergamot + Mozilla Firefox Translations INT8** 模型，纯本地 CPU 推理、零联网隐私安全，自动识别中/英方向互译，侧边栏完整支持双语对照、表格（TSV）与 Markdown 视图；只需将 `translate\` 目录放至 `YGShot.exe` 同目录即可启用。

### 6. 桌面贴图（Pin）、二维码识别与截图收藏夹
- **置顶贴图**：支持将截图、长截图或剪贴板图片/纯文本一键贴在桌面最前，支持滚轮缩放、透明度调节、右键保存与鼠标穿透。
- **离线二维码识别**：内置纯 C `quirc` 解码库，一键解析选区二维码内容并支持复制或打开链接。
- **便携截图收藏夹**：自动归档截图与长截图（含原图、缩略图、OCR 原文与译文），支持多关键词全文检索、自定义标签与分组管理。

### 7. 8 国语言国际化和自定义设置中心
- 内置 **简体中文、繁體中文、English、日本語、한국어、Français、Deutsch、Español** 8 种语言（支持跟随系统自动切换），实时覆盖托盘、截图工具条、演示画布、长截图、OCR/翻译面板与设置中心。
- 支持自定义全局热键、开机自启与收藏夹自动归档开关。

---

## 默认快捷键

| 快捷键 | 功能 | 说明 |
| --- | --- | --- |
| `Ctrl + 1` | 区域截图 / 标注 / OCR / 长截图 | 可在设置中心自定义 |
| `Ctrl + 2` | 开启 / 退出全屏演示画布 | 可在设置中心自定义 |
| `Tab`（画布中） | 切换画布鼠标穿透 | 穿透状态下可操作底层窗口，可在设置中心自定义 |
| `Shift` / `C`（取色时） | 切换 HEX↔RGB / 复制当前色值 | 放大镜取色状态下生效 |
| `Enter` / 双击选区 | 完成并复制到剪贴板 | 截图与长截图通用 |
| `Esc` | 取消当前截图 / 退出聚光灯或画布 | 通用退出键 |
| `Ctrl + Z` / `Ctrl + Y` | 撤销 / 重做标注 | 截图与演示画布通用 |

---

## 便携目录结构

YGShot 坚持 **100% 同目录便携存储**，无需注册系统 DLL（仅开启「开机自启」时写入当前用户 `HKCU\...\Run`）：

```text
dist/
├── YGShot.exe          # 唯一单文件主程序（内置 PP-OCRv6 Tiny 离线 OCR）
├── settings.ini        # 自动生成：语言、自定义热键、收藏夹分组等配置
├── data/               # 自动生成：截图收藏夹（history/）与 OCR 运行时缓存（runtime/）
└── translate/          # 可选外置：离线中英翻译引擎（bergamot.dll + models/）
```

---

## 从源码构建

### 环境要求
- **全功能推荐**：Windows 10 / 11 (x64)
- **兼容支持**：Windows 7 SP1 / 8 / 8.1 (x64，需已安装平台更新 KB2670838) 可运行截图、标注、演示画布（自动回退软件层）、滚动长截图、贴图、二维码识别与截图收藏夹；内置离线 OCR 及截图翻译受 ONNX Runtime 限制需 Windows 10 / 11。
- 构建环境：Visual Studio 2022（含 `MSVC v143` C++ 桌面开发工具链、CMake、Ninja）+ PowerShell 5.1+

### 一键编译与单文件打包
1. 确保 `assets/ocr_pack.zip` 存在（如需一并生成离线翻译外置包，可先运行 `download_translate_assets.ps1` 获取 `assets/translate_zh_en.zip`）。
2. 在 `YGShot` 目录执行：
   ```bat
   build.bat
   ```
3. 构建与打包完成后，成品将输出到 `dist\YGShot.exe`。

### 内置 CLI 自动化自测
```powershell
# 长截图算法三场景压力测试（固定顶底栏 0 误差 / 底部渐变+悬浮按钮 0 重影 / 超速失配回滚恢复）
.\dist\YGShot.exe --scroll-test

# 截图收藏夹持久化、标签/分组与多关键词检索自测
.\dist\YGShot.exe --history-test

# DXGI vs GDI 抓屏耗时基准对比
.\dist\YGShot.exe --bench-capture
```

---

## 项目源码结构

```text
YGShot/
├── CMakeLists.txt                  # CMake 构建配置（C++20 / /MT / /W4）
├── build.bat                       # 一键编译并调用单文件打包脚本
├── pack_single_exe.ps1             # PE Overlay 单 EXE 打包脚本
├── download_translate_assets.ps1   # 离线翻译模型下载脚本
├── THIRD_PARTY_NOTICES.md          # 第三方开源组件许可声明
├── res/                            # 应用图标与高 DPI 清单资源
├── third_party/quirc/              # 内置纯 C 二维码解码库 (ISC)
└── src/
    ├── main.cpp                    # 托盘宿主、单实例、热键调度与退出清理
    ├── dxgi_capture.h/.cpp         # DXGI Desktop Duplication 高速全屏/局部抓屏
    ├── capture.h/.cpp              # GDI 兜底抓屏、快速 WIC 编解码、剪贴板与后台异步 I/O
    ├── overlay.h/.cpp              # 区域截图覆盖窗、工具条与选区交互
    ├── smart_selector.h/.cpp       # HWND + UIA + 视觉补盲三层融合智能选区
    ├── smart_erase.h/.cpp          # 双阶段内容识别填充（智能橡皮擦）
    ├── annotation.h/.cpp           # 矢量标注文档、文字排版与离屏合成
    ├── presenter.h/.cpp            # D3D11 + D2D1.1 + DirectComposition 演示画布
    ├── scroll_capture.h/.cpp       # 60FPS 双向滚动长截图会话与覆盖式拼接内核
    ├── ocr_engine/worker/panel.*   # PP-OCRv6 Tiny 推理、独立进程与随动识别面板
    ├── ocr_overlay_layer.h/.cpp    # 仿 Snow Shot 原图覆盖 OCR/翻译渲染与划词复制
    ├── translate_engine/worker.*   # Bergamot 离线翻译推理与独立进程隔离
    ├── overlay_pack.h/.cpp         # PE Overlay 资源解析与按需自解压
    ├── pin.h/.cpp                  # 桌面置顶悬浮贴图管理
    ├── qr_scanner.h/.cpp           # 离线二维码识别与结果交互
    ├── history.h/.cpp              # 截图收藏夹持久化与全文检索
    ├── settings.h/.cpp             # 便携 INI 配置与全局热键解析
    ├── settings_window.h/.cpp      # 设置中心（常规 / 收藏夹 / 快捷键 / 关于）
    ├── lang.h/.cpp                 # 8 语言完整国际化词表
    └── tray.h/.cpp                 # 系统托盘图标与右键菜单
```

---

## 加入 QQ 交流群

使用问题、Bug 反馈与功能建议，欢迎加入 **YGShot 交流群（群号：1136968890）**。

<p align="center">
  <img src="./docs/qq-group.png" alt="YGShot 交流群二维码（群号 1136968890）" width="320">
</p>

<p align="center">扫码加入群聊，或在 QQ 中搜索群号 <b>1136968890</b></p>

---

## 致谢与第三方声明

YGShot 在设计、推理管线与开源组件上参考或集成了 `MrTangLuyao/sniplite`、`CM-idea/SnowAir`、`ONNX Runtime`、`PaddleOCR`、`Bergamot Translator`、`Mozilla Firefox Translations` 与 `dlbeer/quirc`。完整开源许可与版权声明请参阅 [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md)。
