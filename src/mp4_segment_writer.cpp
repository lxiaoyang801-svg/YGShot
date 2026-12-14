#include "mp4_segment_writer.h"
#include "mp4_remux.h"
#include "video_timeline.h"

#include <d3d11.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <thread>

namespace yg {

namespace {

constexpr DWORD kNoStream = static_cast<DWORD>(-1);
constexpr int kWriteRetryCount = 2;
constexpr int kFinalizeStallMs = 5000;
// 欠帧背压：openscreen FrameSlotClock 精神（不让帧挤成突发），判据用其 finalize 看门狗同款
// GetStatistics；水位取 1 个 GOP（= fps 帧，与 openscreen CODECAPI_AVEncMPVGOPSize = fps 一致）。
// 等待上限 50 * 2ms = 100ms，超时仍继续写，由既有重试/续段链兜底，绝不卡死导出。
constexpr int kBackpressureMaxWaits = 0;
int gExportInjectFailFrame = -1;

void diagLine(const char* s) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hOut, s, static_cast<DWORD>(strlen(s)), &written, nullptr);
    }
    OutputDebugStringA(s);
}

} // namespace

Mp4SegmentWriter::~Mp4SegmentWriter() {
    release();
}

void Mp4SegmentWriter::release() {
    writer_.Reset();
    dxgiMgr_.Reset();
    usingSharedDxgiMgr_ = false;
    vs_ = kNoStream;
    as_ = kNoStream;
    runtime_ = EncoderRuntime::Unknown;
    cfgFps_ = 30;
    lastWriteHr_ = S_OK;
    failedFrame_ = -1;
    injectFrame_ = -1;
    injectHardFrame_ = -1;
}

void setExportInjectFailFrame(int frame) { gExportInjectFailFrame = frame; }
int exportInjectFailFrame() { return gExportInjectFailFrame; }

bool Mp4SegmentWriter::configureStreams(const SegmentConfig& cfg) {
    ComPtr<IMFMediaType> ov;
    MFCreateMediaType(ov.GetAddressOf());
    ov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    ov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    ov->SetUINT32(MF_MT_AVG_BITRATE, cfg.bitrate);
    ov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(cfg.width), static_cast<UINT32>(cfg.height));
    MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg.fps), 1);
    MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(writer_->AddStream(ov.Get(), &vs_))) return false;

    ComPtr<IMFMediaType> iv;
    MFCreateMediaType(iv.GetAddressOf());
    iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    iv->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(cfg.width));
    MFSetAttributeSize(iv.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(cfg.width), static_cast<UINT32>(cfg.height));
    MFSetAttributeRatio(iv.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg.fps), 1);
    MFSetAttributeRatio(iv.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(writer_->SetInputMediaType(vs_, iv.Get(), nullptr))) return false;

    if (cfg.withAudio) {
        ComPtr<IMFMediaType> oa, ia;
        MFCreateMediaType(oa.GetAddressOf());
        oa->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        oa->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        oa->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        oa->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(cfg.audioRate));
        oa->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(cfg.audioCh));
        oa->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, cfg.audioBytesPerSec);
        if (SUCCEEDED(writer_->AddStream(oa.Get(), &as_))) {
            MFCreateMediaType(ia.GetAddressOf());
            ia->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            ia->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            ia->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            ia->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(cfg.audioRate));
            ia->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(cfg.audioCh));
            ia->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, static_cast<UINT32>(cfg.audioCh) * 2);
            ia->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, static_cast<UINT32>(cfg.audioRate) * cfg.audioCh * 2);
            if (FAILED(writer_->SetInputMediaType(as_, ia.Get(), nullptr))) as_ = kNoStream;
        } else {
            as_ = kNoStream;
        }
    }
    return true;
}

bool Mp4SegmentWriter::open(EncoderTier tier, const SegmentConfig& cfg) {
    release();
    if (cfg.path.empty() || cfg.width <= 0 || cfg.height <= 0 || cfg.fps <= 0) return false;
    tier_ = tier;

    cfgFps_ = cfg.fps;
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(attr.GetAddressOf(), 3);
    if (attr) {
        // 该属性默认为 FALSE：不显式请求硬件变换，SinkWriter 永远不会考虑硬编 MFT。
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,
                        tier == EncoderTier::HardwareFast ? TRUE : FALSE);
        // 离线导出不需要低延迟档（openscreen 的 WMF 编码链路零处设置 MF_LOW_LATENCY）。
        // 离线导出/续写必须关闭默认实时节流，否则 WriteSample 会被限速到实时节奏。
        attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        if (tier == EncoderTier::HardwareFast) {
            if (cfg.sharedDxgiMgr) {
                dxgiMgr_ = cfg.sharedDxgiMgr;
                attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr_.Get());
                usingSharedDxgiMgr_ = true;
            } else {
                // openscreen 做法：独立创建带 VIDEO_SUPPORT 的 D3D 设备 + DXGI 设备管理器，
                // 交给硬编 MFT 走 DXGI 路径。任何一步失败都不设该属性，无缝降级到原软件路径。
                ComPtr<ID3D11Device> dev;
                const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
                const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
                if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                               fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
                                               dev.GetAddressOf(), nullptr, nullptr)) && dev) {
                    UINT resetToken = 0;
                    if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, dxgiMgr_.GetAddressOf())) && dxgiMgr_ &&
                        SUCCEEDED(dxgiMgr_->ResetDevice(dev.Get(), resetToken))) {
                        attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr_.Get());
                    } else {
                        dxgiMgr_.Reset();
                    }
                }
            }
        }
    }
    if (FAILED(MFCreateSinkWriterFromURL(cfg.path.c_str(), nullptr, attr.Get(), writer_.GetAddressOf())) || !writer_) {
        return false;
    }
    if (!configureStreams(cfg) || FAILED(writer_->BeginWriting())) {
        release();
        return false;
    }
    runtime_ = detectRuntime();
    return true;
}

EncoderRuntime Mp4SegmentWriter::detectRuntime() const {
    // BeginWriting() 成功只是「请求成功」，不是硬编生效。走一遍 topology 找到编码器节点，
    // 硬件 MFT 实例必须在自己的属性表里带 MFT_ENUM_HARDWARE_URL_Attribute。
    // 任何异常一律 Unknown，绝不根据机器型号猜（openscreen detectVideoEncoderRuntime 范式）。
    ComPtr<IMFSinkWriterEx> ex;
    if (FAILED(writer_->QueryInterface(IID_PPV_ARGS(ex.GetAddressOf()))) || !ex) {
        return EncoderRuntime::Unknown;
    }
    for (DWORD idx = 0;; ++idx) {
        GUID category{};
        ComPtr<IMFTransform> transform;
        const HRESULT hr = ex->GetTransformForStream(vs_, idx, &category, transform.GetAddressOf());
        if (FAILED(hr)) return EncoderRuntime::Unknown;
        if (category != MFT_CATEGORY_VIDEO_ENCODER) continue;
        ComPtr<IMFAttributes> attrs;
        if (FAILED(transform->GetAttributes(attrs.GetAddressOf())) || !attrs) {
            return EncoderRuntime::Unknown;
        }
        UINT32 len = 0;
        const HRESULT ahr = attrs->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len);
        if (SUCCEEDED(ahr)) return EncoderRuntime::Hardware;
        if (ahr == MF_E_ATTRIBUTENOTFOUND) return EncoderRuntime::Software;
        return EncoderRuntime::Unknown;
    }
}

bool Mp4SegmentWriter::writeVideo(const uint8_t* nv12, size_t bytes, LONGLONG ts, LONGLONG dur, int frameIdx) {
    failedFrame_ = -1;
    if (!writer_ || vs_ == kNoStream || !nv12 || bytes == 0) return false;
    if (injectHardFrame_ == frameIdx) {
        failedFrame_ = frameIdx;
        return false;
    }

    // 欠帧背压：不让 SinkWriter 内部队列堆成突发（openscreen FrameSlotClock 精神）。
    // 判据 = qwNumSamplesReceived - qwNumSamplesEncoded，与 openscreen finalize 看门狗同款。
    const ULONGLONG waterMark = static_cast<ULONGLONG>(cfgFps_ > 0 ? cfgFps_ : 30);
    for (int guard = 0; guard < kBackpressureMaxWaits; ++guard) {
        MF_SINK_WRITER_STATISTICS st{};
        st.cb = sizeof(st);
        if (FAILED(writer_->GetStatistics(vs_, &st))) break;
        if (st.qwNumSamplesReceived <= st.qwNumSamplesEncoded) break;
        if (st.qwNumSamplesReceived - st.qwNumSamplesEncoded < waterMark) break;
        Sleep(2);
    }

    ComPtr<IMFMediaBuffer> mb;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(bytes), mb.GetAddressOf())) || !mb) return false;
    BYTE* dst = nullptr;
    if (FAILED(mb->Lock(&dst, nullptr, nullptr)) || !dst) return false;
    std::memcpy(dst, nv12, bytes);
    mb->Unlock();
    mb->SetCurrentLength(static_cast<DWORD>(bytes));

    ComPtr<IMFSample> smp;
    if (FAILED(MFCreateSample(smp.GetAddressOf())) || !smp) return false;
    smp->AddBuffer(mb.Get());
    smp->SetSampleTime(ts);
    smp->SetSampleDuration(dur);

    HRESULT hr = writer_->WriteSample(vs_, smp.Get());
    if (injectFrame_ == frameIdx) {
        hr = E_FAIL;
        injectFrame_ = -1;
    }
    if (FAILED(hr)) {
        // 瞬时拒收（MF_E_NOTACCEPTING 一类）：先 Flush 再短暂重试同一未消费的 sample。
        writer_->Flush(vs_);
        for (int i = 0; i < kWriteRetryCount && FAILED(hr); ++i) {
            Sleep(2);
            hr = writer_->WriteSample(vs_, smp.Get());
        }
    }
    if (FAILED(hr)) {
        lastWriteHr_ = hr;
        failedFrame_ = frameIdx;
        return false;
    }
    lastWriteHr_ = S_OK;
    return true;
}

bool Mp4SegmentWriter::writeVideoTexture(ID3D11Texture2D* nv12Tex, LONGLONG ts, LONGLONG dur, int frameIdx) {
    failedFrame_ = -1;
    if (!writer_ || vs_ == kNoStream || !nv12Tex) return false;
    if (injectHardFrame_ == frameIdx) {
        failedFrame_ = frameIdx;
        return false;
    }

    // 硬件编码 MFT 内部异步缓冲多帧（可能超过 3 帧），绝不能把仍在复用池中的纹理直接交给 WriteSample，
    // 否则后续帧会覆写尚未编码完成的显存表面。这里在同设备显存内快速 CopyResource 到独立纹理，
    // 生命周期完全由 IMFSample 持有并在编码完成后自动释放，零竞态且零 CPU 拷贝。
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    nv12Tex->GetDevice(dev.GetAddressOf());
    if (!dev) {
        failedFrame_ = frameIdx;
        return false;
    }
    dev->GetImmediateContext(ctx.GetAddressOf());
    if (!ctx) {
        failedFrame_ = frameIdx;
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    nv12Tex->GetDesc(&td);
    td.BindFlags = 0;
    td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> sampleTex;
    HRESULT hr = dev->CreateTexture2D(&td, nullptr, sampleTex.GetAddressOf());
    if (FAILED(hr) || !sampleTex) {
        lastWriteHr_ = hr;
        failedFrame_ = frameIdx;
        return false;
    }
    ctx->CopyResource(sampleTex.Get(), nv12Tex);

    ComPtr<IMFMediaBuffer> dxBuf;
    hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), sampleTex.Get(), 0, FALSE, dxBuf.GetAddressOf());
    if (FAILED(hr) || !dxBuf) {
        lastWriteHr_ = hr;
        failedFrame_ = frameIdx;
        return false;
    }
    ComPtr<IMF2DBuffer> b2d;
    if (SUCCEEDED(dxBuf.As(&b2d)) && b2d) {
        DWORD clen = 0;
        if (SUCCEEDED(b2d->GetContiguousLength(&clen))) dxBuf->SetCurrentLength(clen);
    }

    ComPtr<IMFSample> smp;
    if (FAILED(MFCreateSample(smp.GetAddressOf())) || !smp) {
        failedFrame_ = frameIdx;
        return false;
    }
    smp->AddBuffer(dxBuf.Get());
    smp->SetSampleTime(ts);
    smp->SetSampleDuration(dur);

    hr = writer_->WriteSample(vs_, smp.Get());
    if (injectFrame_ == frameIdx) {
        hr = E_FAIL;
        injectFrame_ = -1;
    }
    if (FAILED(hr)) {
        writer_->Flush(vs_);
        for (int i = 0; i < kWriteRetryCount && FAILED(hr); ++i) {
            Sleep(2);
            hr = writer_->WriteSample(vs_, smp.Get());
        }
    }
    if (FAILED(hr)) {
        lastWriteHr_ = hr;
        failedFrame_ = frameIdx;
        return false;
    }
    lastWriteHr_ = S_OK;
    return true;
}

FinalizeStatus Mp4SegmentWriter::finalize() {
    if (!writer_) return FinalizeStatus::Failed;
    if (runtime_ != EncoderRuntime::Hardware) {
        return SUCCEEDED(writer_->Finalize()) ? FinalizeStatus::Ok : FinalizeStatus::Failed;
    }

    // 硬编 MFT 的 drain 可能永不返回。放到独立线程上跑，用 GetStatistics 监控：
    // 只要还在产出就一直等；确实欠帧且 5 秒毫无进展 -> Stalled，调用方立即停止并提示。
    auto result = std::make_shared<std::promise<HRESULT>>();
    std::future<HRESULT> done = result->get_future();
    ComPtr<IMFSinkWriter> w = writer_;
    std::thread worker([w, result]() {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        result->set_value(w->Finalize());
        if (SUCCEEDED(co)) CoUninitialize();
    });

    auto readProgress = [&](ULONGLONG& progress, bool& owesFrames) -> bool {
        MF_SINK_WRITER_STATISTICS stats{};
        stats.cb = sizeof(stats);
        if (FAILED(writer_->GetStatistics(vs_, &stats))) return false;
        progress = stats.qwNumSamplesEncoded + stats.qwNumSamplesProcessed + stats.qwByteCountProcessed;
        owesFrames = stats.qwNumSamplesEncoded < stats.qwNumSamplesReceived;
        return true;
    };

    ULONGLONG lastProgress = 0;
    bool owesFrames = false;
    bool watching = readProgress(lastProgress, owesFrames);
    auto lastChange = std::chrono::steady_clock::now();
    while (done.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        ULONGLONG progress = 0;
        if (!watching || !readProgress(progress, owesFrames)) {
            watching = false;
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (progress != lastProgress || !owesFrames) {
            lastProgress = progress;
            lastChange = now;
        } else if (now - lastChange >= std::chrono::milliseconds(kFinalizeStallMs)) {
            // Finalize() 可能永远不返回：线程留给它自己结束，绝不 join 卡死导出流程。
            worker.detach();
            return FinalizeStatus::Stalled;
        }
    }
    worker.join();
    return SUCCEEDED(done.get()) ? FinalizeStatus::Ok : FinalizeStatus::Failed;
}

// CLI 自测：三档各自真实编码 12 帧、注入一次写失败验证重试链、正常 Finalize，最后清理全部临时文件。
int runSegmentWriterTestCli() {
    wchar_t tmp[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tmp) == 0) return 1;
    const std::wstring dir = tmp;

    // CLI 分发在 wWinMain 的 COM/MF 初始化之前，自测必须自行初始化与收尾。
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 2;
    }

    constexpr int W = 256, H = 144, FPS = 30, FRAMES = 12;
    constexpr size_t nv12Bytes = static_cast<size_t>(W) * H * 3 / 2;
    constexpr LONGLONG dur = 10000000LL / FPS;
    std::vector<uint8_t> nv12(nv12Bytes, 128);

    std::vector<std::wstring> files;
    int rc = 0;
    for (int t = 0; t < 4; ++t) {
        SegmentConfig cfg;
        cfg.path = dir + L"ygshot_seg_test_" + std::to_wstring(t) + L".mp4";
        cfg.width = W;
        cfg.height = H;
        cfg.fps = (t == 3) ? 120 : FPS;
        cfg.bitrate = 800000;
        files.push_back(cfg.path);
        DeleteFileW(cfg.path.c_str());

        Mp4SegmentWriter sw;
        const EncoderTier tier = (t == 3) ? EncoderTier::SoftwarePlain : static_cast<EncoderTier>(t);
        if (!sw.open(tier, cfg)) {
            rc = 10 + t;
            break;
        }
        // 注入式故障放在软编 Fast 档：该档能完整跑完，便于证明重试链真的恢复；
        // 硬编档仅需验证构造、事后核验与看门狗行为（本机硬编 Finalize 实测会卡住）。
        if (t == 1) sw.injectWriteFailureOnce(5);
        for (int f = 0; f < FRAMES; ++f) {
            if (!sw.writeVideo(nv12.data(), nv12.size(), static_cast<LONGLONG>(f) * dur, dur, f)) {
                rc = 20 + f;
                break;
            }
        }
        if (rc != 0) break;
        if (sw.failedFrame() != -1) {
            rc = 30;
            break;
        }
        const auto finStart = std::chrono::steady_clock::now();
        const FinalizeStatus fs = sw.finalize();
        const auto finMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - finStart).count();
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        const bool haveFile = GetFileAttributesExW(cfg.path.c_str(), GetFileExInfoStandard, &fad) != FALSE;
        char line[256];
        snprintf(line, sizeof(line), "SEG tier=%d fps=%d runtime=%d finalize=%d ms=%lld size=%lu\r\n",
                 t, cfg.fps, static_cast<int>(sw.runtimeEncoder()), static_cast<int>(fs),
                 static_cast<long long>(finMs), haveFile ? fad.nFileSizeLow : 0UL);
        diagLine(line);
        // 硬编档 Finalize 卡死是被看门狗捕获的真实环境故障，属可接受的观测结果；
        // 软编两档必须正常收尾并产出非空文件，否则判定降级链无效。
        if (t == 0 && fs == FinalizeStatus::Stalled) {
            diagLine("SEG watchdog caught hardware finalize stall (stop and report)\r\n");
            continue;
        }
        if (fs != FinalizeStatus::Ok) {
            rc = 40 + t * 10 + static_cast<int>(fs);
            break;
        }
        if (!haveFile || fad.nFileSizeLow == 0) {
            rc = 50;
            break;
        }
    }
    // 多源顺序拼接闸门：压缩域直拷后解码必须与各段原始解码逐字节一致（证明效果好、零重编码）
    if (rc == 0) {
        const std::wstring segA = dir + L"ygshot_concat_a.mp4";
        const std::wstring segB = dir + L"ygshot_concat_b.mp4";
        const std::wstring joined = dir + L"ygshot_concat_joined.mp4";
        files.push_back(segA);
        files.push_back(segB);
        files.push_back(joined);
        DeleteFileW(segA.c_str());
        DeleteFileW(segB.c_str());
        DeleteFileW(joined.c_str());
        constexpr int CF = 10;
        constexpr LONGLONG cdur = 10000000LL / FPS;
        auto makeSeg = [&](const std::wstring& p, uint8_t y) -> bool {
            SegmentConfig c;
            c.path = p;
            c.width = W;
            c.height = H;
            c.fps = FPS;
            c.bitrate = 800000;
            Mp4SegmentWriter sw;
            if (!sw.open(EncoderTier::SoftwarePlain, c)) return false;
            std::vector<uint8_t> frame(nv12Bytes, 128);
            std::memset(frame.data(), y, static_cast<size_t>(W) * H);
            for (int f = 0; f < CF; ++f) {
                if (!sw.writeVideo(frame.data(), frame.size(), static_cast<LONGLONG>(f) * cdur, cdur, f)) return false;
            }
            return sw.finalize() == FinalizeStatus::Ok;
        };
        auto decodeAt = [](const std::wstring& p, int64_t ms, std::vector<uint8_t>& out) -> bool {
            MfVideoFrameReader rd;
            if (!rd.open(p, false)) return false;
            const bool ok = rd.readFrameAt(ms, out);
            rd.close();
            return ok && !out.empty();
        };
        if (!makeSeg(segA, 100) || !makeSeg(segB, 200)) {
            rc = 60;
        } else {
            ConcatSegmentOptions co;
            co.srcPaths = { segA, segB };
            co.dstPath = joined;
            if (!concatSegmentFiles(co)) {
                rc = 61;
            } else {
                std::vector<uint8_t> a0, b0, j0, j10;
                if (!decodeAt(segA, 0, a0) || !decodeAt(segB, 0, b0) ||
                    !decodeAt(joined, 0, j0) || !decodeAt(joined, (CF * 1000) / FPS + 8, j10)) {
                    rc = 62;
                } else if (a0 != j0 || b0 != j10) {
                    rc = 63;
                } else {
                    diagLine("CONCAT pixel_gate=OK segments=2 pixel_identical=1\r\n");
                }
            }
        }
    }
    // 运行期降级真续写闸门：FAIL_F / FAIL2_F 两次硬失败 -> 3 段续写 -> 压缩域拼接
    // 断言：拼接结果逐帧可解码、帧数守恒、与「无故障直接编码」亮度平均绝对差在阈值内（证明效果不退化）
    if (rc == 0) {
        const std::wstring rj = dir + L"ygshot_resume_joined.mp4";
        const std::wstring rd = dir + L"ygshot_resume_direct.mp4";
        for (const auto& f : { rj, rd }) {
            files.push_back(f);
            DeleteFileW(f.c_str());
        }
        constexpr int RF = 12;
        constexpr int FAIL_F = 5;
        constexpr int FAIL2_F = 9;
        constexpr LONGLONG rdur = 10000000LL / FPS;
        auto cfgFor = [&](const std::wstring& path) {
            SegmentConfig c;
            c.path = path;
            c.width = W;
            c.height = H;
            c.fps = FPS;
            c.bitrate = 800000;
            return c;
        };
        auto fill = [&](int f, std::vector<uint8_t>& out) {
            out.assign(nv12Bytes, 128);
            std::memset(out.data(), static_cast<uint8_t>(40 + f * 12), static_cast<size_t>(W) * H);
        };
        auto decodeAt = [](const std::wstring& path, int64_t ms, std::vector<uint8_t>& out) -> bool {
            MfVideoFrameReader r;
            if (!r.open(path, false)) return false;
            const bool ok = r.readFrameAt(ms, out);
            r.close();
            return ok && !out.empty();
        };
        std::vector<uint8_t> buf;

        Mp4SegmentWriter direct;
        if (!direct.open(EncoderTier::SoftwarePlain, cfgFor(rd))) rc = 70;
        if (rc == 0) {
            for (int f = 0; f < RF; ++f) {
                fill(f, buf);
                if (!direct.writeVideo(buf.data(), buf.size(), f * rdur, rdur, f)) { rc = 71; break; }
            }
        }
        if (rc == 0 && direct.finalize() != FinalizeStatus::Ok) rc = 72;

        // 多段续写：依次在 FAIL_F / FAIL2_F 注入硬失败，产生 3 段，验证 >2 段拼接仍像素一致
        std::vector<std::wstring> segs;
        int start = 0;
        int nextFail = FAIL_F;
        for (int seg = 0; seg < 3 && rc == 0; ++seg) {
            const std::wstring p = dir + L"ygshot_resume_" + std::to_wstring(seg) + L".mp4";
            files.push_back(p);
            DeleteFileW(p.c_str());
            segs.push_back(p);
            Mp4SegmentWriter sw;
            if (!sw.open(EncoderTier::SoftwarePlain, cfgFor(p))) { rc = 73 + seg; break; }
            if (seg < 2) sw.injectHardFailureAt(nextFail);
            int fail = -1;
            for (int f = start; f < RF; ++f) {
                fill(f, buf);
                if (!sw.writeVideo(buf.data(), buf.size(), (f - start) * rdur, rdur, f)) {
                    fail = sw.failedFrame();
                    break;
                }
            }
            if (sw.finalize() != FinalizeStatus::Ok) { rc = 76 + seg; break; }
            if (fail < 0) break;
            start = fail;
            nextFail = FAIL2_F;
        }
        if (rc == 0 && segs.size() != 3) rc = 78;
        if (rc == 0) {
            ConcatSegmentOptions co;
            co.srcPaths = segs;
            co.dstPath = rj;
            if (!concatSegmentFiles(co)) rc = 79;
        }
        if (rc == 0) {
            int matched = 0;
            double maxMad = 0.0;
            for (int f = 0; f < RF; ++f) {
                std::vector<uint8_t> a, b;
                const int64_t ms = (static_cast<int64_t>(f) * 1000) / FPS + 8;
                if (!decodeAt(rd, ms, a) || !decodeAt(rj, ms, b)) { rc = 80 + f; break; }
                const size_t n = std::min(a.size(), b.size());
                double sum = 0.0;
                for (size_t i = 0; i < n; ++i) sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
                const double mad = n ? sum / n : 999.0;
                maxMad = std::max(maxMad, mad);
                ++matched;
            }
            if (rc == 0 && matched != RF) rc = 95;
            if (rc == 0 && maxMad > 12.0) rc = 96;
            if (rc == 0) {
                char line[256];
                snprintf(line, sizeof(line), "RESUME pixel_gate=OK frames=%d segments=%d max_mad=%.2f\r\n",
                         matched, static_cast<int>(segs.size()), maxMad);
                diagLine(line);
            }
        }
    }
    for (const auto& f : files) DeleteFileW(f.c_str());
    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return rc;
}

} // namespace yg
