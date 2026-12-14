#pragma once
#include "common.h"

struct IMFMediaType;
struct IMFSample;
struct IMFSourceReader;
struct ID3D11Texture2D;
struct IMFDXGIDeviceManager;

namespace yg {

enum class CursorEventType : uint8_t {
    Move = 0,
    LeftClick = 1,
    DoubleClick = 2,
    RightClick = 3,
};

struct CursorSample {
    int64_t timeMs = 0; // 已扣除暂停时长的源视频毫秒时间
    float cx = 0.5f;    // 相对录制区域归一化 X [0, 1]
    float cy = 0.5f;    // 相对录制区域归一化 Y [0, 1]
    CursorEventType eventType = CursorEventType::Move;
};

struct KeystrokeEvent {
    int64_t timeMs = 0;
    std::wstring text;  // 如 L"Ctrl + C" / L"Alt + Tab"
};

struct ZoomMarkEvent {
    int64_t timeMs = 0;
    float cx = 0.5f;
    float cy = 0.5f;
};

struct CamOverlayConfig {
    bool enabled = false;
    int style = 0;               // 0=矩形圆角, 1=圆形, 2=方形圆角
    int position = 4;            // 8 方位吸附: 0=左上, 1=上中, 2=右上, 3=右中, 4=右下, 5=下中, 6=左下, 7=左中
    bool mirror = true;          // 左右镜像
    float sizeRatio = 0.22f;     // 画中画宽度占画面宽比例 (0.12 ~ 0.36)
    bool autoShrinkOnZoom = true;// 运镜放大时自动轻微收缩避让
};

struct TimeRange {
    int64_t startMs = 0;
    int64_t endMs = 0;
};

enum class ZoomEasingMode : uint8_t {
    Cubic = 0,   // FoxRec 三次平滑贝塞尔 (0.65, 0, 0.35, 1)
    Quintic = 1, // FoxRec 五次电影贝塞尔 (0.82, 0, 0.18, 1)
    Spring = 2,  // 240Hz 临界阻尼弹簧
};

struct ZoomRegion {
    int64_t startMs = 0;
    int64_t endMs = 0;
    float scale = 1.8f;        // 1.1f ~ 3.0f
    float focusX = 0.5f;       // 归一化焦点 X [0, 1]（相对裁剪前源画面）
    float focusY = 0.5f;       // 归一化焦点 Y [0, 1]
    bool isSuggestion = false; // true = 自动运镜生成
    bool followCursor = true;  // true = 放大选区自动跟随鼠标轨迹（带阻尼平滑）
    float motionBlur = 0.0f;   // 该运镜自己的运动模糊强度 0.0 ~ 1.0（每个运镜独立，互不影响）
    ZoomEasingMode easing = ZoomEasingMode::Cubic; // 该运镜自己的缓动曲线（每个运镜独立）
    float followSmooth = 0.50f;  // 该运镜自己的跟随平滑 0.0 ~ 1.0（每个运镜独立）
};

struct SpeedRegion {
    int64_t startMs = 0;
    int64_t endMs = 0;
    float speed = 2.0f;        // 0.25f ~ 4.0f
};

struct CropRectNorm {
    float left = 0.0f;
    float top = 0.0f;
    float right = 1.0f;
    float bottom = 1.0f;

    bool isFull() const {
        return left <= 0.001f && top <= 0.001f && right >= 0.999f && bottom >= 0.999f;
    }
    void clampValid() {
        left = std::clamp(left, 0.0f, 0.92f);
        top = std::clamp(top, 0.0f, 0.92f);
        right = std::clamp(right, left + 0.08f, 1.0f);
        bottom = std::clamp(bottom, top + 0.08f, 1.0f);
    }
};

struct TimelineSegment {
    int64_t srcStartMs = 0;
    int64_t srcEndMs = 0;
    int64_t outStartMs = 0;
    int64_t outEndMs = 0;
    float speed = 1.0f;
};

struct CameraViewRect {
    float scale = 1.0f;
    // 在源视频帧 [0,1]x[0,1] 空间内最终取景视口（已叠加 Crop + Zoom 弹簧过渡 + 边界夹紧）
    float srcLeft = 0.0f;
    float srcTop = 0.0f;
    float srcRight = 1.0f;
    float srcBottom = 1.0f;

    static CameraViewRect full() { return CameraViewRect{}; }
};

struct VideoEditProject {
    std::wstring sourceMp4Path;
    std::wstring camMp4Path;         // 独立摄像头画中画临时流（不随运镜放大裁糊）
    int sourceWidth = 0;
    int sourceHeight = 0;
    int sourceFps = 30;
    int64_t sourceDurationMs = 0;
    bool exportAsGif = false;
    bool deleteSourceOnClose = true; // 临时录屏文件在关闭剪辑窗后清理
    bool deleteCamOnClose = true;    // 临时摄像头文件在关闭剪辑窗后清理

    // 无损剪辑状态（修剪/删减 + 画面裁剪 + 运镜 + 变速 + 非破坏式叠加层）
    int64_t trimStartMs = 0;
    int64_t trimEndMs = 0;
    std::vector<TimeRange> cutRanges;     // 中间修剪删减段
    CropRectNorm crop;                    // 画面空间裁剪
    std::vector<ZoomRegion> zooms;        // 手动运镜 + 自动运镜 + 录中打点运镜
    std::vector<SpeedRegion> speeds;      // 加速 / 减速区域
    std::vector<CursorSample> cursorSamples;
    std::vector<KeystrokeEvent> keyEvents;

    // 非破坏式交互提示与独立摄像头画中画叠加
    bool showClickRipples = false;
    bool showKeyOsd = false;
    CamOverlayConfig camOverlay;

    // FoxRec / Recordly 风格运镜增强参数
    ZoomEasingMode zoomEasing = ZoomEasingMode::Cubic; // 非线性三次贝塞尔缓动曲线
    bool zoomSmoothConnect = true;  // 平滑衔接：相邻镜头直连平移
    float zoomFollowSmooth = 0.50f; // 跟随平滑：0.0 ~ 1.0
    float zoomMotionBlur = 0.0f;    // 运动模糊：0.0 ~ 1.0
};

// 将 Trim + CutRanges + Speeds 编译为有序非重叠输出段（参考 Recordly videoTimelineSegments.ts）
std::vector<TimelineSegment> buildTimelineSegments(const VideoEditProject& proj);

// 计算经过修剪与变速后的最终输出总时长（毫秒）
int64_t computeOutputDurationMs(const std::vector<TimelineSegment>& segs);

// 双向时间映射（输出时间 <-> 源视频时间）
bool mapOutputMsToSourceMs(const std::vector<TimelineSegment>& segs, int64_t outMs,
                           int64_t& outSrcMs, float* outSpeed = nullptr);
int64_t mapSourceMsToOutputMs(const std::vector<TimelineSegment>& segs, int64_t srcMs);

// FoxRec 同款非线性三次贝塞尔曲线精确求解（牛顿迭代 + 二分兜底，精度 < 1e-5）
float evaluateCubicBezierY(float normalizedX, float x1, float y1, float x2, float y2);

// 按缓动曲线模式采样进度（Cubic / Quintic / Spring）
float sampleZoomCurve(float progress, ZoomEasingMode mode);

// 240Hz 预采样弹簧缓动缩放曲线（progress ∈ [0,1] -> [0,1]）
float sampleZoomSpring(float progress, float targetDurationMs = 520.0f);

// 计算源视频 srcMs 时刻经平滑阻尼滤波后的鼠标归一化坐标（供「跟随鼠标」使用）
// smooth01 = 该运镜自己的跟随平滑度 [0,1]（每个运镜独立，互不影响）
bool sampleSmoothedCursorAt(const VideoEditProject& proj, int64_t srcMs, float& outX, float& outY, float smooth01);

// 取 srcMs 时刻"当前生效运镜"自己的运动模糊强度（每个运镜独立；无运镜时退回项目级默认值）
float zoomMotionBlurAt(const VideoEditProject& proj, int64_t srcMs);

// 计算暂停编辑态下「紫色放大选区框」在源画面 [0,1]x[0,1] 中的精确归一化矩形
CameraViewRect evaluateZoomSelectionRectAt(const VideoEditProject& proj, const ZoomRegion& z, int64_t srcMs);

// 在已有区间列表 existing 中围绕 anchorMs 寻找不重叠的可插入区间 [outStart, outEnd]
// 若 anchorMs 落在已有区间内部或可用空隙 < minDurMs，返回 false（严格防重叠）
bool computeNonOverlappingInsertRange(const std::vector<TimeRange>& existing,
                                      int64_t anchorMs, int64_t desiredDurMs, int64_t minDurMs,
                                      int64_t minLim, int64_t maxLim,
                                      int64_t& outStart, int64_t& outEnd);

// 计算源视频 srcMs 时刻的最终取景框（叠加 Crop + 跟随鼠标 + 相邻直连平滑衔接 + 非线性贝塞尔曲线 + 防黑边夹紧）
CameraViewRect evaluateCameraAtSourceMs(const VideoEditProject& proj, int64_t srcMs);

// 判断项目是否无任何剪辑修改且输出尺寸不变，可走零重编码秒保存快路径（< 20ms）
bool isProjectUnmodifiedForFastCopy(const VideoEditProject& proj, int recResolutionMode);

// 基于光标点击聚类（2500ms 合并）+ 停留检测（450~2600ms, 移动半径 < 2%）生成自动缩放建议（参考 Recordly）
std::vector<ZoomRegion> generateAutoZoomSuggestions(const VideoEditProject& proj);

// 将录制过程中通过快捷键手动打的运镜标记点转换为严格非重叠运镜区间
std::vector<ZoomRegion> buildZoomRegionsFromMarks(const VideoEditProject& proj, const std::vector<ZoomMarkEvent>& marks);

// 轻量纯 C++ OLA/WSOLA 立体声音频变速（保音调自然变速，不依赖 FFmpeg）
std::vector<float> timeStretchStereoPcm(const float* inInterleaved, size_t inFrames,
                                        int sampleRate, float speed);

// 按 CameraViewRect 从源 BGRA 帧双线性高质量渲染到目标分辨率（导出 MP4/GIF 与预览复用）
void renderCroppedZoomedFrameBgra(const uint8_t* srcBgra, int srcW, int srcH,
                                  const CameraViewRect& cam,
                                  uint8_t* dstBgra, int dstW, int dstH);

// 渲染完整项目单帧（叠加 Crop + 跟随鼠标 + 平滑衔接 + 基于镜头速度矢量的定向运动模糊）
void renderProjectFrameBgra(const VideoEditProject& proj, const uint8_t* srcBgra, int srcW, int srcH,
                            int64_t srcMs, uint8_t* dstBgra, int dstW, int dstH);

// 统一 Media Foundation RGB32 样本安全拷帧（保留 IMF2DBuffer::Lock2D + 自校验步长 + 裁剪对齐黑边，彻底根治歪斜）
bool copyMfRgb32SampleToBgra(IMFSample* sample, int visW, int visH, int bufH,
                             LONG defaultStride, std::vector<uint8_t>& outBgra);

struct GpuNv12Frame {
    ID3D11Texture2D* tex = nullptr;
    UINT subresource = 0;
    uint64_t frameId = 0;
};

// 统一 Media Foundation 视频帧读取器（供预览、胶片缩略图、导出、自测复用，强制处理 CURRENTMEDIATYPECHANGED）
class MfVideoFrameReader {
public:
    MfVideoFrameReader();
    ~MfVideoFrameReader();

    bool open(const std::wstring& path, bool preferHardware = true);
    // 直接以 H.264 解码器原生 NV12 输出打开（跳过 RGB32 色彩转换），仅供"无任何画面处理的整段导出"使用。
    // 打开失败或输出布局非常规时返回 false，调用方必须回退到 open(BGRA) 路径。
    bool openNv12(const std::wstring& path, bool preferHardware = true);
    // 绑定共享 IMFDXGIDeviceManager，让硬解直接输出 GPU 显存上的 NV12 ID3D11Texture2D（零 CPU 色彩转换）。
    // 不支持或失败时返回 false，调用方必须回退到 open(BGRA) 路径。
    bool openGpuNv12(const std::wstring& path, IMFDXGIDeviceManager* dxgiMgr);
    bool nv12Mode() const { return nv12Mode_; }
    bool gpuNv12Mode() const { return gpuNv12Mode_; }
    void close();
    bool isOpen() const { return reader_ != nullptr; }

    int width() const { return visW_; }
    int height() const { return visH_; }
    int fps() const { return fps_; }
    int64_t durationMs() const { return durationMs_; }

    // 随机时间轴拖动读帧（允许前跳/回跳，支持预览拖拽）
    bool readFrameAt(int64_t targetMs, std::vector<uint8_t>& outBgra, int64_t* outActualMs = nullptr);

    // 导出专用单调顺序零拷贝读帧（绝不因帧时间戳微抖倒退 Seek 重解整个 GOP，返回内部 BGRA 指针与递增 frameId）
    const uint8_t* readFrameSequential(int64_t targetMs, uint64_t* outFrameId = nullptr);

    // NV12 模式专用顺序读帧：返回紧凑 width*height*3/2 的内部缓冲指针（同样带 frameId 去重）。
    // 布局无法保证（负步长 / 奇异 pitch）时返回 nullptr，调用方据此整体回退。
    const uint8_t* readFrameSequentialNv12(int64_t targetMs, uint64_t* outFrameId = nullptr);

    // GPU NV12 显存纹理顺序读帧：返回的 tex 在下次调用或 close() 前由内部 sample 持有有效。
    // 若某帧驱动未返回 DXGI 表面则返回 false，调用方据此降级。
    bool readFrameSequentialGpuNv12(int64_t targetMs, GpuNv12Frame& out);

private:
    bool openInternal(const std::wstring& path, bool enableHw);
    void refreshMediaType();

    std::wstring openedPath_;
    bool usingHardware_ = false;
    ComPtr<IMFSourceReader> reader_;
    int visW_ = 0;
    int visH_ = 0;
    int bufW_ = 0;
    int bufH_ = 0;
    LONG stride_ = 0;
    int fps_ = 0;
    int64_t durationMs_ = 0;
    int64_t lastDecodedMs_ = -1;
    uint64_t frameId_ = 0;
    std::vector<uint8_t> lastFrameBgra_;
    bool nv12Mode_ = false;
    std::vector<uint8_t> lastFrameNv12_;
    uint64_t nv12FrameId_ = 0;
    bool gpuNv12Mode_ = false;
    ComPtr<IMFSample> lastGpuSample_;
    ComPtr<ID3D11Texture2D> lastGpuTex_;
    UINT lastGpuSubresource_ = 0;
    uint64_t gpuFrameId_ = 0;
};

// 自顶向下 32bpp BGRA -> 紧凑 NV12（BT.601 Studio Range Y[16..235] UV[16..240]，供 MF H.264 硬/软编零花屏直写）
// 要求 w、h 均为偶数，nv12Out 长度至少为 w * h * 3 / 2 字节
void convertBgraTopDownToNv12(const uint8_t* bgra, int w, int h, uint8_t* nv12Out);

// CLI 自动化自测入口（YGShot.exe --record-test）
int runRecordSelfTestCli();

// CLI 导出像素闸门（YGShot.exe --export-pixel-test）
// 锁死导出像素链路的 601 系数与编解码保真度，任何"提速改动"破坏效果时在此 return 非 0。
int runExportPixelTestCli();

// CLI 自测（YGShot.exe --nv12-convert-test）：预览用 NV12->BGRA 与导出用 BGRA->NV12 严格互逆
int runNv12ConvertSelfTest();

// CLI 诊断（YGShot.exe --decode-profile-test=<mp4>）：同一源片分别以 RGB32（经 Video Processor
// 色彩转换）与解码器原生 NV12 顺序读完，分别给出每帧耗时，用于判定导出耗时属于"解码"还是
// "解码后的色彩转换"。纯测量，不参与任何导出路径。
int runDecodeProfileCli(const std::wstring& cmdLine);

// CLI 诊断（YGShot.exe --decode-color-compare=<mp4>）：同一源帧分别用「解码器 RGB32 输出」与
// 「原生 NV12 + 本机 601 逆变换」得到两版 BGRA，直接逐像素比对。用于在真正动导出路径之前，
// 量化两条色彩路径的差异（MAD / RGB 均值差 / 最大偏差）。纯测量。
int runDecodeColorCompareCli(const std::wstring& cmdLine);

// CLI 诊断（YGShot.exe --clip-diff="A.mp4" "B.mp4"）：两个 mp4 按帧序号逐帧比对解码原生 NV12，
// 输出 Y 平面 MAD / 最大偏差 / 均值差与 UV 平面 MAD。用于验证导出改动对成片的像素影响。
// 纯测量，不参与任何导出路径。
int runClipDiffCli(const std::wstring& cmdLine);

} // namespace yg
