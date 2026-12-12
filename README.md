# YGShot 1.4

> **最牛逼的截图录屏画布工具**
>
> 
> 遥遥领先！！！
> 这么好的工具你咋不告诉我？

[![Platform](https://img.shields.io/badge/Platform-Windows%207%20SP1%20%2F%2010%20%2F%2011%20x64-0284c7.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![Language](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![Portable](https://img.shields.io/badge/Portable-Single%20EXE-16a34a.svg)](https://github.com/lxiaoyang801-svg/YGShot)
[![License](https://img.shields.io/badge/License-AGPL--3.0-orange.svg)](./LICENSE)
[![QQ Group](https://img.shields.io/badge/QQ%E4%BA%A4%E6%B5%81%E7%BE%A4-1136968890-12b7f5.svg)](#-加入-qq-交流群)

**YGShot** 是一款基于 **C++20 / Win32 / Direct3D 11 / Direct2D 1.1 / DirectComposition / DirectWrite / Media Foundation** 原生开发的 Windows 绿色便携一体化工具：**屏幕录制、视频剪辑、截图标注、演示画布、60FPS 滚动长截图、离线 OCR、离线中英互译、桌面贴图与截图收藏管理**，全部收在一个 exe 里。

设计理念：
免费，绿色，低占用，高性能

拒绝繁琐的设置界面，拒绝上面一大堆东西看的眼花缭乱！（对， 我就是点名snow-shot）

静态链接 MSVC 运行时（`/MT`），无需安装、不写脏目录，**单文件 `YGShot.exe`（约 13.7 MB，已内置离线 PP-OCRv6 Tiny 模型）** 开箱即用；所有配置与数据 100% 存储于程序同目录。

## 本版新增（1.4）

1.4 是一次**细节打磨**版本，核心是把标注手感与录制稳定性补齐：

- **每工具独立颜色**：截图与演示画布的标注颜色改为每个工具各自记忆（与粗细滑块同款机制），文字工具选白色不再让其它工具的默认色也变成白
- **方形标注圆角**：四角内部圆点随拖动沿对角线跟手移动；按住 `Shift` 时四角统一为被拖角的弧度，拖动途中实时感应 `Shift`
- **长截图自动滚动**：光标锚点从选区正中心改为右下角内缩 10px，避开内容中央的按钮高亮、Tooltip 与文本插入符
- **录屏音频更稳**：工具条「系统声音 / 麦克风」改为纯开关，去掉设备选择；设置弹窗麦克风下拉一并移除，不再把设备号写进 `settings.ini`，避免重启后设备号失效导致怎么都录不到声音
- 1.3 带来的屏幕录制、视频剪辑、截图、演示画布、长截图、OCR / 翻译、贴图、收藏夹等能力全部保留

---

## 一、屏幕录制（默认 `Ctrl + 3`）

### 框选与开录
- **与截图同源的稳妥框选**：冻结桌面快照 → 顶层窗口吸附（兜底当前显示器全屏）→ 自由拖拉；确认后落位 **8 蓝点微调边框**，可整体拖动与单边拉伸
- 深色 Direct2D 抗锯齿极简工具条 + 悬浮 Tooltip + 界面内 Toast，全部自绘，不出现系统直角菜单
- 开录前按 `Esc` 可取消，参数随时可改

### 三路采集自由切换
| 采集方式 | 适用场景 | 说明 |
| --- | --- | --- |
| **DXGI**（推荐） | 全屏 / 区域录制 | 显卡直读合成帧，开销最低 |
| **WGC** | 只想录某个窗口 | 单窗口纯净捕获：被别的窗口遮挡不入镜，目标窗口拖动时**自动跟随** |
| **GDI** | 兜底 | 硬件路径初始化失败时自动降级，保证一定能录 |

### 编码与画质
- **Media Foundation H.264**：硬件编码优先、软件兜底；输入统一转紧凑 `NV12`（偶数宽高 + `Lock2D` 正负步长处理，杜绝花屏与越界）
- 帧率 `24 / 30 / 60 FPS`；分辨率 **原始尺寸 / 1080p / 720p**；画质 `10 ~ 100%` 连续可调

### 音频
- **WASAPI 系统回环 + 麦克风双路实时混音**，跟随系统默认输出设备与默认麦克风（WASAPI 按需延迟加载，不用不占资源；切换默认设备后无需重配，重启也不会失效）
- 录制中可单独静音系统声或麦克风，工具条麦克风图标带**实时电平动效**，一眼看出是否真的收到声音

### 录制中的操作
- **暂停 / 继续**（计时自动扣除暂停时间）、实时计时读数
- **`Alt + Z` 一键打点运镜**：边录边标记重点，录完自动生成运镜区间
- 鼠标点击遥测（左/右键、双击位置与时间），供剪辑阶段生成波纹
- 结束后自动打开剪辑界面；也可取消录制并删除半成品

### 摄像头画中画
- 三种形态：**矩形 / 圆形 / 圆角方形**，支持左右镜像、**8 方位吸附**、`12% ~ 36%` 大小无级调节
- 录制时摄像头写入**独立轻量临时流**，不烧死进桌面帧 —— 剪辑阶段才合成，运镜放大时不会被裁糊

### 不入镜与输出
- **只有真正开录后**才对选区框、工具条、设置窗启用 `WDA_EXCLUDEFROMCAPTURE`；平时这些悬浮 UI 仍可被正常截图
- 工具条带「工具条入镜」开关，想录进教程画面就打开
- **MP4 / GIF 双格式**：GIF 由内置纯 C++ GIF89a 编码器产出（5-bit 直方图中位切分自适应 256 色局部调色板 + 标准变位宽 LZW），支持 `10 / 15 / 20 FPS` 与 `原始 / 720p / 480p`
- 输出目录默认 `<exeDir>\Recordings`，可在设置中修改

---

<p align="center">
  <img src="./docs/录制工具条.png" width="780" alt="YGShot 录屏选区与工具条：拖动 / 录制停止 / 暂停 / 计时 / MP4 格式 / 入镜开关 / 窗口跟随 / 系统声 / 麦克风 / 摄像头 / 设置 / 关闭">
</p>

## 二、视频剪辑（录完自动打开）

### 时间轴与预览
- 深色极简剪辑窗口：**裁剪头尾、删除中间段、`0.25x ~ 4x` 变速**；运镜轨与变速轨**严格非重叠**，双击已有块改属性，不允许重叠堆叠
- 后台 **Latest-Wins 异步 Scrubbing** 解码线程 + GPU 硬件源矩形，**60fps 零卡顿实时运镜预览**，可顺滑停在删减段内预览
- 录制期间已预采样 32 张胶片缩略图（96×54，< 660KB），进入剪辑界面 **0ms 秒出**，无需等待解码

### 自动运镜
- **自动运镜**（由 `Alt + Z` 打点与鼠标轨迹生成）+ **手动运镜**（紫色 4 角放大选区框，焦点定位与倍率滑块双向联动）
- 三档缓动：**三次平滑 / 五次电影 / 弹簧**
- 相邻镜头**直连平移平滑衔接**；跟随鼠标**阻尼 `0 ~ 100%`**；运镜**运动模糊 `0 ~ 100%`**

### 叠加层：预览所见即导出
- **点击波纹**：左键青蓝扩散环、右键琥珀环、双击双环，随当前运镜视口精准坐标映射
- **按键 OSD**：与演示画布同款深炭黑半透明圆角胶囊，末 350ms 平滑淡出
- **摄像头画中画**：三种形态 + 8 方位吸附 + 镜像，运镜放大时轻微收缩避让
- 以上全部由同一份 Direct2D 叠加绘制代码产出，**预览与导出 100% 一致**，不存在"预览有、导出没"

### 保存
- **无剪辑 / 仅裁剪头尾 / 仅删中间段** → H.264 + AAC 压缩样本**直拷重封装，完全不重编码（< 20ms 秒出）**
- 需要重编码时（变速、运镜、叠加层）走完整导出，**原子临时文件写入**，写失败不留半个坏文件
- 未导出就关窗有**防丢片保护**提示

---

<p align="center">
  <img src="./docs/视频剪辑.png" width="780" alt="YGShot 剪辑器：上方运镜预览框，下方时间轴含视频轨、运镜轨、变速轨，底栏为叠加 / 删除段 / 裁剪画面 / 变速 / 自动运镜 / 添加运镜 / 打开目录 / 保存 / 导出">
</p>

## 三、截图标注（默认 `Ctrl + 1`）

- **三层融合智能选区与精准取色**：顶层/子窗口 HWND + 异步 Windows UI Automation 控件树 + 视觉矩形补盲，滚轮 / `Tab` 丝滑切换父子控件层级与缓动选框；放大镜取色支持 `Shift` 切换 `HEX / RGB`、`C` 复制当前色值
- **标注工具全览**：
  - 形状组：矩形、椭圆、三角形、直线、箭头、标尺测距（自定义比例尺/单位/小数位，双击原位直改）、角度测量（`180° / 360°`、角度/弧度）
  - 画笔组：自由画笔、半透明荧光笔（`Shift` 拉直线）
  - 遮挡组：像素马赛克、高斯模糊、**智能橡皮擦（双阶段内容识别背景填充）**，三者均支持**矩形框选**与**画笔自由涂抹**，可连续叠加消除、移动后重算
  - 特色工具：局部放大镜（圆形/方形、`1.5x ~ 4.0x`）、自动递增步骤序号、多行自由文字（系统字体 + 字号 + 粗体/斜体 + 描边 + 取色）、斜向平铺自定义水印
- **多区域异形合成**：框选后再按一次截图快捷键即可追加选区（`Del` 删除子区、`Ctrl` 整体平移）；复制/保存/钉图/OCR/翻译时按屏幕拓扑紧凑消隙合并，保留重叠异形与透明通道
- 矢量图元支持选中二次拖动与属性调整、多级 `Undo / Redo`

<p align="center">
  <img src="./docs/截图工具展示.png" width="780" alt="YGShot 截图标注示例：矩形框、编号标记、圆形、箭头、弧形箭头、三角形、角度与尺寸标注，底部为截图工具条">
</p>

## 四、演示画布（默认 `Ctrl + 2`）

- **D3D11 + Direct2D 1.1 + DirectComposition** 硬件加速，老旧显卡或无 DComp 环境自动回退软件层（不静态导入 `dcomp.dll`）
- 鼠标穿透（`Tab` 切换，穿透后仍保留标注、可操作底层软件）、渐隐激光笔、聚光灯、透明/白板/黑板三态画布、鼠标点击波纹、实时按键 OSD
- 与截图共用整套矢量标注能力（含智能橡皮擦、测距、角度、水印、圆/方放大镜）

<p align="center">
  <img src="./docs/画布工具条展示.png" width="780" alt="YGShot 演示画布工具条：字体与字号、加粗、描边、色板与透明度；拖动 / 鼠标穿透 / 箭头 / 画笔 / 马赛克 / 放大镜 / 步骤编号 / 文字 / 方框 / 聚光 / 白板 / 激光笔 / 波纹 / 按键 / 撤销重做 / 清空">
</p>

## 五、60FPS 双向滚动长截图

- DXGI 局部非阻塞 60FPS 采帧 + 纯整型特征匹配内核，支持**纵向与横向双向拼接**；L1/L2 缓存高亮特征表 + `nth_element` 线性截尾均值，单帧计算毫秒级，关键路径走 SIMD（AVX2 可用则加速，否则 SSE2 兜底）
- **深度覆盖清洗**：向下滚动回退覆盖高达 2/3 视口高度，消除聊天窗/网页底部悬浮 `↓` 按钮重影与半透明渐变发灰
- 自动识别固定顶栏/底栏与**左右静止侧栏**（跨分栏时只在首屏保留一次，延伸区按主底色平滑纯色延展，不重复平铺）；停稳尾部清晰帧刷新；超速失配绝不污染基准帧，微回滚即可接回
- 一键自动滚动（光标自动停到选区右下角内缩 10px 的安全点、自适应滚轮步长、移回控制条自动暂停）；右侧实时缩略图预览；长图可直接 OCR

## 六、离线 OCR 与离线中英互译

- **原图覆盖显示**（默认）：识别/翻译结果贴合原图排版直接覆盖（OKLab 背景采样、倾斜文本仿射旋转贴合、划词 `Ctrl+C` 复制，不烧录进导出图），旁侧可拖拽「原图对照」预览卡；设置中心可切回传统侧边面板
- **开箱即用离线 OCR**：单 EXE 内置 **PP-OCRv6 Tiny** 检测/识别模型与 ONNX Runtime（PE Overlay 按需释放到 `data\runtime\`），独立 Worker 进程隔离推理并防双开；支持倾斜拉正、旋转逻辑阅读序、拖动缩放时流式随动识别、表格 / Markdown 结构还原
- **可选外置离线翻译**：**Bergamot + Mozilla Firefox Translations INT8**，纯本地 CPU 推理、零联网；自动识别中/英方向，侧边栏支持双语对照、表格（TSV）与 Markdown 视图 —— 把 `translate\` 目录放到 exe 同目录即启用

## 七、贴图、二维码与收藏夹

- **置顶贴图（Pin）**：截图 / 长截图 / 剪贴板图片与纯文本一键贴桌面最前，滚轮缩放、透明度调节、右键保存、鼠标穿透
- **离线二维码**：内置纯 C `quirc` 解码库，一键解析并复制或打开链接
- **便携收藏夹**：自动归档截图与长截图（原图 + 缩略图 + OCR 原文 + 译文），多关键词全文检索、自定义标签与分组

<p align="center">
  <img src="./docs/设置页面3.png" width="780" alt="YGShot 截图收藏夹：全部与自定义分组、缩略图墙、按内容全文检索、打开目录与清空收藏夹">
</p>

## 八、性能与便携

- **DXGI Desktop Duplication 多屏直采**，配 1×1 隐形窗唤醒静止桌面与 10 秒熔断退避（旋转屏 / HDR / UAC / 远程桌面自动 0.01ms 回退 GDI）
- **延迟按需加载 + 30 秒空闲深度回收**：7 个图形/组件 DLL 走 `/DELAYLOAD`，托盘常驻私有工作集低至 **0.15 ~ 0.4 MB**；空闲 30 秒释放全屏 RenderTarget、DXGI 缓冲与后台线程并收缩工作集
- **零阻塞异步保存**：WIC PNG 走 `WICPngFilterSub` 快速滤波（编码提速 3~5 倍），独立后台 I/O 线程写盘与写收藏夹，点保存/复制瞬间关界面，退出时排空队列保证落盘完整
- **100% 同目录便携**：只写 `settings.ini`、`data\`、`Recordings\`；仅在开启「开机自启」时写 `HKCU\...\Run`

## 九、8 国语言与设置中心

- 内置 **简体中文、繁體中文、English、日本語、한국어、Français、Deutsch、Español** 8 种语言（可跟随系统），覆盖托盘、截图工具条、演示画布、长截图、录屏工具条与设置窗、剪辑窗口、OCR/翻译面板、设置中心
- 设置中心四页：**常规 / 快捷键 / 收藏夹 / 关于**
  - 快捷键支持单键、两键、三键以及「键盘 + 鼠标左右键」组合，带**系统占用探测**与**系统保留键体检**（区分"软件内重复""系统或他人占用""通用常用键提醒""系统保留禁止"）
  - 录制偏好（分辨率 / 帧率 / 编码器 / 画质 / 采集 API / 摄像头 / 输出目录）、OCR 显示模式、收藏夹自动归档、开机自启
  - 所有下拉框、悬浮菜单与 Tooltip 均为统一深炭黑 Direct2D 抗锯齿自绘控件

---

<p align="center">
  <img src="./docs/设置页面.png" width="780" alt="YGShot 设置中心 · 常规：开机自启动、截图自动保存到收藏夹、智能选区、OCR/翻译结果显示方式、界面语言">
</p>

<p align="center">
  <img src="./docs/设置页面2.png" width="780" alt="YGShot 设置中心 · 快捷键：区域截图 / 演示画布 / 屏幕录制 / 画布鼠标穿透，支持改键、重置与恢复默认">
</p>

## 默认快捷键

| 快捷键 | 功能 | 说明 |
| --- | --- | --- |
| `Ctrl + 1` | 区域截图 / 标注 / OCR / 长截图 | 可在设置中心自定义 |
| `Ctrl + 2` | 开启 / 退出全屏演示画布 | 可在设置中心自定义 |
| `Ctrl + 3` | 屏幕录制（框选后开始） | 可在设置中心自定义 |
| `Alt + Z` | 录制中打点标记运镜 | 剪辑时自动生成运镜区间 |
| `Tab` | 画布中切换鼠标穿透 | 穿透状态下可操作底层窗口，可自定义 |
| `Shift` / `C` | 取色时切换 HEX↔RGB / 复制色值 | 放大镜取色状态下生效 |
| `Enter` / 双击选区 | 完成并复制到剪贴板 | 截图、长截图与录屏框选通用 |
| `Esc` | 取消当前截图 / 录制，退出聚光灯或画布 | 通用退出键 |
| `Ctrl + Z` / `Ctrl + Y` | 撤销 / 重做标注 | 截图与演示画布通用 |

**录屏工具条按钮**（从左到右）：拖动 · 录制/停止 · 暂停 · 计时 · 格式(MP4/GIF) · 工具条入镜 · 窗口跟随 · 系统声 · 麦克风 · 摄像头 · 设置 · 关闭

---

## 便携目录结构

```text
dist/
├── YGShot.exe          # 唯一单文件主程序（内置 PP-OCRv6 Tiny 离线 OCR）
├── settings.ini        # 自动生成：语言、热键、录制偏好、收藏夹分组等
├── data/               # 自动生成：截图收藏夹（history/）与 OCR 运行时缓存（runtime/）
├── Recordings/         # 自动生成：录屏与剪辑成品输出目录（可改）
└── translate/          # 可选外置：离线中英翻译引擎（bergamot.dll + models/）
```

---

## 从源码构建

### 环境要求
- **全功能推荐**：Windows 10 / 11 (x64)
- **兼容支持**：Windows 7 SP1 / 8 / 8.1 (x64，需装平台更新 KB2670838) 可运行截图、标注、演示画布（自动回退软件层）、滚动长截图、贴图、二维码、收藏夹；**离线 OCR、截图翻译与屏幕录制**受 ONNX Runtime / Media Foundation 版本限制，需 Windows 10 / 11
- 构建环境：Visual Studio 2022（`MSVC v143` C++ 桌面开发 + CMake + Ninja）+ PowerShell 5.1+

### 一键编译与单文件打包
1. 确认 `assets/ocr_pack.zip` 存在（如需离线翻译外置包，先跑 `download_translate_assets.ps1` 取 `assets/translate_zh_en.zip`）
2. 在 `YGShot` 目录执行：
   ```bat
   build.bat
   ```
3. 成品输出到 `dist\YGShot.exe`


## 项目源码结构

```text
YGShot/
├── CMakeLists.txt                  # CMake 构建配置（C++20 / /MT / /W4）
├── build.bat                       # 一键编译并调用打包脚本
├── pack_single_exe.ps1             # PE Overlay 单 EXE 打包
├── download_translate_assets.ps1   # 离线翻译模型下载
├── THIRD_PARTY_NOTICES.md          # 第三方许可声明
├── res/                            # 图标、版本信息、高 DPI 清单、关于页二维码
├── docs/                           # README 插图
├── third_party/quirc/              # 纯 C 二维码解码（ISC）
└── src/
    ├── main.cpp                    # 托盘宿主、单实例、热键调度、崩溃日志、退出清理
    ├── dxgi_capture.h/.cpp         # DXGI Desktop Duplication 高速全屏/局部抓屏
    ├── wgc_capture.h/.cpp          # WGC 单窗口纯净捕获
    ├── wgc_monitor_capture.h/.cpp  # WGC 显示器捕获与窗口跟随几何同步
    ├── capture.h/.cpp              # GDI 兜底抓屏、WIC 编解码、剪贴板、异步 I/O
    ├── screen_recorder.h/.cpp      # 录屏内核：采集 + WASAPI 混音 + MF H.264 + 光标遥测
    ├── recorder_ui.h/.cpp          # 录屏框选会话、深色工具条、设置弹窗、共享自绘控件
    ├── video_timeline.h/.cpp       # 剪辑数据模型：裁剪/变速/运镜/波纹/按键 OSD
    ├── video_editor.h/.cpp         # 剪辑窗口、异步 Scrubbing 预览与导出
    ├── gpu_compositor.h/.cpp       # 预览/导出共享的 Direct2D 叠加层绘制
    ├── gif_encoder.h/.cpp          # 纯 C++ GIF89a 编码器（中位切分 + LZW）
    ├── mp4_remux.h/.cpp            # 裁剪/删段直拷重封装快路径（零重编码）
    ├── overlay.h/.cpp              # 截图覆盖窗、工具条与选区交互
    ├── smart_selector.h/.cpp       # HWND + UIA + 视觉补盲三层融合选区
    ├── selection_region.h/.cpp     # 多区域拓扑合并与异形透明合成
    ├── smart_erase.h/.cpp          # 双阶段内容识别填充（智能橡皮擦）
    ├── annotation.h/.cpp           # 矢量标注文档、文字度量缓存与离屏合成
    ├── presenter.h/.cpp            # D3D11 + D2D1.1 + DirectComposition 演示画布
    ├── scroll_capture.h/.cpp       # 60FPS 双向滚动长截图与拼接内核
    ├── scroll_simd.h/.cpp          # 长截图特征匹配 SIMD 加速
    ├── ocr_engine/worker/panel.*   # PP-OCRv6 Tiny 推理、独立进程与随动识别面板
    ├── ocr_overlay_layer.h/.cpp    # 原图覆盖 OCR/翻译渲染与划词复制
    ├── translate_engine/worker.*   # Bergamot 离线翻译推理与进程隔离
    ├── overlay_pack.h/.cpp         # PE Overlay 解析与按需自解压
    ├── pin.h/.cpp                  # 置顶贴图管理
    ├── qr_scanner.h/.cpp           # 离线二维码识别
    ├── history.h/.cpp              # 收藏夹持久化与全文检索
    ├── settings.h/.cpp             # 便携 INI、热键解析、原子写盘
    ├── settings_window.h/.cpp      # 设置中心（常规 / 快捷键 / 收藏夹 / 关于）
    ├── lang.h/.cpp                 # 8 语言词表
    └── tray.h/.cpp                 # 托盘图标与菜单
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

YGShot 在设计、交互与推理管线上移植或集成了下列项目，**这里列的不是客套致谢，而是真实落到代码里的实现**，逐条可核对（详见 [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md)）：

- **[Snow Shot](https://github.com/mg-chao/snow-shot)**（GPL-3.0-or-later）—— 截图智能选区的框体缓动时长、窗口 / UI 控件层级吸附与视觉补盲、选区紧凑合并、OKLab 主背景色提取、倾斜校正；覆盖层排版与悬浮胶囊提示的交互质感也向它致敬。
- **[Recordly](https://github.com/webadderallorg/Recordly)**（AGPL-3.0）—— 剪辑器运镜弹簧曲线与 240Hz 预采样、时间轴分段模型、相邻镜头 900ms 直连、自动缩放聚类阈值、定向运动模糊。
- **[PastePlus](https://github.com/k7airos/PastePlus)**（GPL-3.0）—— 录屏 WASAPI 音频双路径采集、`IAudioClient` 二次初始化规避、QPC 按音频包尾换算期望帧号。
- **[FoxRec](https://github.com/uinaqx/FoxRec)**（MIT）—— 运镜贝塞尔求解器（先 7 次牛顿迭代、不收敛退回 18 次二分）与三 / 五次贝塞尔控制点。
- **[openscreen](https://github.com/getopenscreen/openscreen)**（MIT）—— 录屏丢帧时以 `devicePosition` 间隔检测补帧的回退思路。
- **sniplite**（MrTangLuyao/sniplite，MIT）—— PP-OCRv6 Tiny 推理管线、表格还原、长截图拼接与无边框 OCR 面板。
- **SnowAir**（CM-idea/SnowAir）—— 设置中心热键分类与配置项组织方式参考。
- **ONNX Runtime** / **PaddleOCR** —— 离线 OCR 推理引擎与 PP-OCRv6 Tiny 检测识别模型。
- **Bergamot Translator** / **Mozilla Firefox Translations** —— 离线中英翻译模型与推理管线。
- **[quirc](https://github.com/dlbeer/quirc)**（dlbeer/quirc）—— 纯 C 二维码解码库，ISC 许可。

---

## 开源许可

本项目以 **GNU Affero General Public License v3.0（AGPL-3.0）** 发布。你可以自由使用、修改、分发，也可以商业销售，但**分发时必须一并提供完整对应源码**，且不得附加额外限制。

Copyright (C) 2026 YGShot contributors（https://github.com/lxiaoyang801-svg/YGShot）

- 许可全文：[LICENSE](./LICENSE)
- 第三方组件、版权与用途清单：[THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md)
