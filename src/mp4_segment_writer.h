#pragma once

#include "common.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstdint>
#include <string>

struct ID3D11Texture2D;

namespace yg {

// 导出/录制共用的编码器档位（与 openscreen configureSinkWriterAttempt 的降级链同构）：
//   HardwareFast  = 硬编 + 关闭节流（openscreen 验证过的 WMF 属性组合，不设 MF_LOW_LATENCY）
//   SoftwareFast  = 软编 + 关闭节流
//   SoftwarePlain = 软编 + 关闭节流（保留为降级链第三档）
enum class EncoderTier {
    HardwareFast = 0,
    SoftwareFast = 1,
    SoftwarePlain = 2,
};

// 事后核验结果：BeginWriting() 成功不代表硬编真的生效，失败一律返回 Unknown 不猜。
enum class EncoderRuntime {
    Unknown = 0,
    Hardware = 1,
    Software = 2,
};

enum class FinalizeStatus {
    Ok = 0,
    Failed = 1,
    Stalled = 2, // 硬编 Finalize 看门狗超时：调用方必须立即停止导出并提示，不得重编码或续段
};

struct SegmentConfig {
    std::wstring path;
    int width = 0;
    int height = 0;
    int fps = 30;
    UINT32 bitrate = 4000000;
    // 仅"最终成品段"需要音频流；分段续写的中间段只写视频，音频在 concat 阶段一次性写入。
    bool withAudio = false;
    int audioRate = 48000;
    int audioCh = 2;
    UINT32 audioBytesPerSec = 24000;
    // 可选：外部共享的 IMFDXGIDeviceManager（硬编档复用合成器同一 D3D11 设备以支持 DXGI 纹理零拷贝直喂）
    IMFDXGIDeviceManager* sharedDxgiMgr = nullptr;
};

// 单个 MP4 段 writer：封装档位构造、事后硬编核验、WriteSample 失败重试/Flush、
// 失败帧索引留存、Finalize 硬编看门狗、按序释放。
// 段文件由调用方创建与删除；本类只负责写入与收尾。
class Mp4SegmentWriter {
public:
    ~Mp4SegmentWriter();

    bool open(EncoderTier tier, const SegmentConfig& cfg);
    EncoderRuntime runtimeEncoder() const { return runtime_; }
    bool usingSharedDxgiManager() const { return usingSharedDxgiMgr_; }

    // 写一帧紧凑 NV12。失败时（重试与 Flush 之后）记下 frameIdx 并返回 false，
    // 调用方据此从该帧起续写新段，保证已成功帧一帧不重编码。
    bool writeVideo(const uint8_t* nv12, size_t bytes, LONGLONG ts, LONGLONG dur, int frameIdx);
    // 零拷贝直喂 GPU 显存上的 NV12 ID3D11Texture2D（仅 usingSharedDxgiManager() 且硬编生效时使用）。
    bool writeVideoTexture(ID3D11Texture2D* nv12Tex, LONGLONG ts, LONGLONG dur, int frameIdx);
    int failedFrame() const { return failedFrame_; }
    HRESULT lastWriteHr() const { return lastWriteHr_; }

    FinalizeStatus finalize();
    void release();

    DWORD videoStream() const { return vs_; }
    DWORD audioStream() const { return as_; }
    IMFSinkWriter* rawWriter() const { return writer_.Get(); }

    // 注入式故障开关（仅 CLI 自测使用，产品路径不设置）：让指定帧的 WriteSample 失败一次，
    // 用于证明重试与软编降级链真的有效（openscreen injectDefaultSinkWriterFailureOnce 范式）。
    void injectWriteFailureOnce(int frameIdx) { injectFrame_ = frameIdx; }
    // 让指定帧持续失败（跳过重试），用于验证「失败帧留存 -> 续段」链路，产品路径不设置
    void injectHardFailureAt(int frameIdx) { injectHardFrame_ = frameIdx; }

private:
    EncoderRuntime detectRuntime() const;
    bool configureStreams(const SegmentConfig& cfg);

    ComPtr<IMFSinkWriter> writer_;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr_;
    bool usingSharedDxgiMgr_ = false;
    DWORD vs_ = static_cast<DWORD>(-1);
    DWORD as_ = static_cast<DWORD>(-1);
    EncoderTier tier_ = EncoderTier::HardwareFast;
    EncoderRuntime runtime_ = EncoderRuntime::Unknown;
    int cfgFps_ = 30;
    HRESULT lastWriteHr_ = S_OK;
    int failedFrame_ = -1;
    int injectFrame_ = -1;
    int injectHardFrame_ = -1;
};

// CLI 自测用：让导出首段在指定全局帧注入一次硬失败（产品路径恒为 -1）
void setExportInjectFailFrame(int frame);
int exportInjectFailFrame();

// CLI 自测：YGShot.exe --segment-writer-test
int runSegmentWriterTestCli();

} // namespace yg
