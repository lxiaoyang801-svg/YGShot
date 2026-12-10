#pragma once
#include "common.h"
#include "video_timeline.h"

struct ID2D1Factory;
struct ID2D1Factory1;
struct ID2D1Device;
struct ID2D1DeviceContext;
struct ID2D1Bitmap1;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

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

    // 合成单帧并读回自顶向下紧密 32bpp BGRA 到 outBgra（长度 outW * outH * 4）
    // 传入递增 srcFrameId / camFrameId 时，若同一源帧连续出现则自动跳过重复显存上传
    bool composeFrame(const VideoEditProject& proj,
                      const uint8_t* srcBgra, int srcW, int srcH,
                      int64_t srcMs,
                      const uint8_t* camBgra, int camW, int camH,
                      std::vector<uint8_t>& outBgra,
                      uint64_t srcFrameId = 0,
                      uint64_t camFrameId = 0);

private:
    bool ready_ = false;
    int outW_ = 0;
    int outH_ = 0;

    ComPtr<ID3D11Device> d3dDev_;
    ComPtr<ID3D11DeviceContext> d3dCtx_;
    ComPtr<ID3D11Texture2D> rtTex_;
    ComPtr<ID3D11Texture2D> stagingTex_;

    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDev_;
    ComPtr<ID2D1DeviceContext> dc_;
    ComPtr<ID2D1Bitmap1> targetBmp_;
    ComPtr<IDWriteFactory> dwFactory_;

    ComPtr<ID2D1Bitmap> srcBmp_;
    int srcBmpW_ = 0;
    int srcBmpH_ = 0;
    uint64_t lastSrcId_ = 0;

    ComPtr<ID2D1Bitmap> camBmp_;
    int camBmpW_ = 0;
    int camBmpH_ = 0;
    uint64_t lastCamId_ = 0;
};

} // namespace yg
