#pragma once
#include "common.h"
#include "video_timeline.h"

struct ID2D1Factory;
struct ID2D1Factory1;
struct ID2D1Device;
struct ID2D1DeviceContext;
struct ID2D1Bitmap1;
struct ID2D1SolidColorBrush;
struct ID2D1Layer;
struct ID2D1Geometry;
struct IDWriteTextFormat;
struct IDWriteTextLayout;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11VideoDevice;
struct ID3D11VideoContext;
struct ID3D11VideoProcessorEnumerator;
struct ID3D11VideoProcessor;
struct ID3D11VideoProcessorInputView;
struct ID3D11VideoProcessorOutputView;
struct IMFDXGIDeviceManager;

namespace yg {

// 预览与导出 100% 共享的非破坏式 Direct2D 叠加层绘制：
// 1) 点击波纹（左键青蓝扩散环、右键琥珀环、双击双环，自动随当前 CameraViewRect 精准坐标映射）
// 2) 按键 OSD 提示胶囊（与演示画布同款深炭黑半透明圆角胶囊，末 350ms 平滑淡出）
// 3) 独立摄像头画中画（支持矩形圆角/圆形/圆角方形、8 方位吸附、左右镜像、运镜放大时轻微避让收缩，不被运镜放大裁糊）
void drawEditorOverlaysD2D(ID2D1RenderTarget* rt,
                           ID2D1Factory* d2dFactory,
                           IDWriteFactory* dwFactory,
                           const VideoEditProject& proj,
                           const CameraViewRect& cam,
                           int64_t srcMs,
                           const D2D1_RECT_F& dstRect,
                           ID2D1Bitmap* camBmp,
                           float camBmpW,
                           float camBmpH);

// 导出专用 D3D11 + Direct2D 离屏 GPU 帧合成器（在导出工作线程独立运行，零 UI 线程锁竞争）：
// 一次 GPU 渲染完成「裁剪 + FoxRec 非线性运镜 + GPU 定向运动模糊 + 点击波纹 + 按键 OSD + 独立摄像头画中画」
class GpuFrameCompositor {
public:
    GpuFrameCompositor();
    ~GpuFrameCompositor();

    GpuFrameCompositor(const GpuFrameCompositor&) = delete;
    GpuFrameCompositor& operator=(const GpuFrameCompositor&) = delete;

    bool init(int outW, int outH);
    void release();
    bool isReady() const { return ready_; }

    // GPU 视频闭环就绪状态（D3D11 VIDEO_SUPPORT + IMFDXGIDeviceManager + ID3D11VideoProcessor）
    // 老旧显卡/虚拟机不支持时自动为 false，调用方无缝回退到 CPU 上传路径。
    static constexpr int kNv12PoolSize = 3;
    bool isGpuVideoPipeReady() const { return gpuVideoPipeReady_; }
    IMFDXGIDeviceManager* dxgiDeviceManager() const { return dxgiMgr_.Get(); }
    ID3D11Texture2D* nv12PoolTexture(int slot) const {
        return (slot >= 0 && slot < kNv12PoolSize) ? nv12OutPool_[slot].Get() : nullptr;
    }

    // 合成单帧并读回自顶向下紧密 32bpp BGRA 到 outBgra（长度 outW * outH * 4）
    // 传入递增 srcFrameId / camFrameId 时，若同一源帧连续出现则自动跳过重复显存上传
    bool composeFrame(const VideoEditProject& proj,
                      const uint8_t* srcBgra, int srcW, int srcH,
                      int64_t srcMs,
                      const uint8_t* camBgra, int camW, int camH,
                      std::vector<uint8_t>& outBgra,
                      uint64_t srcFrameId = 0,
                      uint64_t camFrameId = 0);

    // 全 GPU 显存合成：接收硬解产出的 NV12 纹理，经硬件 VideoProcessor + D2D 直接输出到 nv12OutPool_[outPoolSlot]。
    // 静态全幅帧（isStaticFullFrame && 尺寸一致）直接显存 CopySubresourceRegion 零转换透传。
    bool composeGpuToNv12Texture(const VideoEditProject& proj,
                                 ID3D11Texture2D* srcNv12Tex, UINT srcSubIdx, int srcW, int srcH,
                                 int64_t srcMs,
                                 ID3D11Texture2D* camNv12Tex, UINT camSubIdx, int camW, int camH,
                                 bool isStaticFullFrame,
                                 int outPoolSlot,
                                 uint64_t srcFrameId = 0,
                                 uint64_t camFrameId = 0);

    // 将 nv12OutPool_[outPoolSlot] 读回为紧凑内存 NV12（仅 outW*outH*3/2 字节，比 BGRA 少 62.5% 带宽）
    bool readbackNv12Pool(int outPoolSlot, uint8_t* dstNv12, size_t dstBytes);

private:
    struct GpuInputPipe {
        int texW = 0;
        int texH = 0;
        int visW = 0;
        int visH = 0;
        uint64_t lastFrameId = 0;
        ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
        ComPtr<ID3D11VideoProcessor> vp;
        ComPtr<ID3D11Texture2D> bgraTex;
        ComPtr<ID3D11VideoProcessorOutputView> ovBgra;
        ComPtr<ID2D1Bitmap1> d2dBmp;
        void reset();
    };
    bool ensureGpuInputPipe(GpuInputPipe& pipe, int texW, int texH, int visW, int visH);

    bool ready_ = false;
    bool gpuVideoPipeReady_ = false;
    bool useBt709_ = false;
    int outW_ = 0;
    int outH_ = 0;

    ComPtr<ID3D11Device> d3dDev_;
    ComPtr<ID3D11DeviceContext> d3dCtx_;
    ComPtr<ID3D11Texture2D> rtTex_;
    ComPtr<ID3D11Texture2D> stagingTex_;

    ComPtr<IMFDXGIDeviceManager> dxgiMgr_;
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext> vctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpOutEnum_;
    ComPtr<ID3D11VideoProcessor> vpOut_;
    ComPtr<ID3D11VideoProcessorInputView> ivRtBgra_;
    ComPtr<ID3D11Texture2D> nv12OutPool_[kNv12PoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> ovNv12Out_[kNv12PoolSize];
    ComPtr<ID3D11Texture2D> nv12StagingTex_;
    GpuInputPipe srcGpuPipe_;
    GpuInputPipe camGpuPipe_;

    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDev_;
    ComPtr<ID2D1DeviceContext> dc_;
    ComPtr<ID2D1Bitmap1> targetBmp_;
    ComPtr<IDWriteFactory> dwFactory_;

    struct OverlayD2dCache {
        ComPtr<ID2D1SolidColorBrush> brush;
        ComPtr<IDWriteTextFormat> osdFmt;
        float osdFmtSize = 0.0f;
        ComPtr<IDWriteTextLayout> osdLayout;
        std::wstring osdText;
        float osdCapW = 0.0f;
        float osdMaxW = 0.0f;
        ComPtr<ID2D1Layer> camLayer;
        ComPtr<ID2D1Geometry> camClipGeo;
        int camClipStyle = -1;
        D2D1_RECT_F camClipRect{};
        float camClipRad = 0.0f;
        void reset();
    };
    OverlayD2dCache overlayCache_;

    ComPtr<ID2D1Bitmap> srcBmp_;
    int srcBmpW_ = 0;
    int srcBmpH_ = 0;
    uint64_t lastSrcId_ = 0;

    ComPtr<ID2D1Bitmap> camBmp_;
    int camBmpW_ = 0;
    int camBmpH_ = 0;
    uint64_t lastCamId_ = 0;
};

// 阶段 0 只读诊断探针：实测本机 D3D11 + IMFDXGIDeviceManager + ID3D11VideoProcessor
// 全 GPU 解码/转换/D2D合成/硬编直喂的耗时、兼容性与色彩误差，不参与任何产品路径。
int runGpuPipeProbeCli(const std::wstring& cmdLine);

} // namespace yg
