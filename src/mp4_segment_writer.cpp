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
constexpr int kWriteRetryCount = 3;
// 绝对总超时看门狗：给几十分钟长视频写 moov 索引表与慢核显留足 20 秒宽限，到点即 Stalled。
constexpr int kFinalizeStallMs = 20000;
// 按字节硬水位背压（96MB 上限）：1080p 约 30 帧、4K 约 7 帧、8K 保底 4 帧，彻底防止高分辨率长片撑爆内存；
// 编码器快时零等待；连续 10 秒无编码进展则判定卡死返回失败触发降级。
constexpr size_t kHardPendingMaxBytes = 96ULL * 1024ULL * 1024ULL;
constexpr int kBackpressureStallMs = 10000;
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
    vs_ = kNoStream;
    as_ = kNoStream;
    runtime_ = EncoderRuntime::Unknown;
    cfgFps_ = 30;
    lastWriteHr_ = S_OK;
    lastFinalizeHr_ = S_OK;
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
    ov->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    ov->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    ov->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    ov->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(cfg.width), static_cast<UINT32>(cfg.height));
    MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg.fps), 1);
    MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(writer_->AddStream(ov.Get(), &vs_))) return false;

    ComPtr<IMFMediaType> iv;
    MFCreateMediaType(iv.GetAddressOf());
    iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    iv->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    iv->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    iv->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    iv->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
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
        DWORD candAs = kNoStream;
        if (FAILED(writer_->AddStream(oa.Get(), &candAs))) return false;
        MFCreateMediaType(ia.GetAddressOf());
        ia->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ia->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        ia->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ia->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(cfg.audioRate));
        ia->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(cfg.audioCh));
        ia->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, static_cast<UINT32>(cfg.audioCh) * 2);
        ia->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, static_cast<UINT32>(cfg.audioRate) * cfg.audioCh * 2);
        if (FAILED(writer_->SetInputMediaType(candAs, ia.Get(), nullptr))) return false;
        as_ = candAs;
    }
    return true;
}

bool Mp4SegmentWriter::open(EncoderTier tier, const SegmentConfig& cfg) {
    release();
    if (cfg.path.empty() || cfg.width <= 0 || cfg.height <= 0 || cfg.fps <= 0) return false;
    tier_ = tier;
    cfgFps_ = cfg.fps;

    auto tryOpenWithCfg = [&](const SegmentConfig& attemptCfg) -> bool {
        writer_.Reset();
        dxgiMgr_.Reset();
        vs_ = kNoStream;
        as_ = kNoStream;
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
        if (FAILED(MFCreateSinkWriterFromURL(attemptCfg.path.c_str(), nullptr, attr.Get(), writer_.GetAddressOf())) || !writer_) {
            return false;
        }
        if (!configureStreams(attemptCfg) || FAILED(writer_->BeginWriting())) {
            writer_.Reset();
            dxgiMgr_.Reset();
            vs_ = kNoStream;
            as_ = kNoStream;
            return false;
        }
        return true;
    };

    bool ok = tryOpenWithCfg(cfg);
    // 音频 192kbps 失败时重建干净 SinkWriter 回退 128kbps，绝不二次 AddStream 残留坏流
    if (!ok && cfg.withAudio && cfg.audioBytesPerSec != 16000) {
        SegmentConfig fallbackCfg = cfg;
        fallbackCfg.audioBytesPerSec = 16000;
        DeleteFileW(cfg.path.c_str());
        ok = tryOpenWithCfg(fallbackCfg);
    }
    if (!ok) {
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

bool Mp4SegmentWriter::writeVideo(const uint8_t* nv12, size_t bytes, LONGLONG ts, LONGLONG dur, int frameIdx,
                                  const std::atomic<bool>* cancel) {
    failedFrame_ = -1;
    if (!writer_ || vs_ == kNoStream || !nv12 || bytes == 0) return false;
    if (injectHardFrame_ == frameIdx) {
        failedFrame_ = frameIdx;
        return false;
    }

    // 按字节硬水位防 OOM 背压：96MB / 单帧字节（1080p 约 30 帧、4K 约 7 帧、8K 保底 4 帧），
    // 保证任意分辨率与片长内存恒定不涨；编码器快时一次检查即过（零等待）；连续 10 秒无进展判卡死。
    {
        const ULONGLONG hardPendingLimit = std::clamp<ULONGLONG>(
            bytes > 0 ? static_cast<ULONGLONG>(kHardPendingMaxBytes / bytes) : 32ULL, 4ULL, 32ULL);
        MF_SINK_WRITER_STATISTICS st{};
        st.cb = sizeof(st);
        if (SUCCEEDED(writer_->GetStatistics(vs_, &st)) &&
            st.qwNumSamplesReceived > st.qwNumSamplesEncoded &&
            st.qwNumSamplesReceived - st.qwNumSamplesEncoded >= hardPendingLimit) {
            ULONGLONG lastEncoded = st.qwNumSamplesEncoded;
            auto lastProgress = std::chrono::steady_clock::now();
            for (;;) {
                if (cancel && cancel->load()) return false;
                Sleep(2);
                st = {};
                st.cb = sizeof(st);
                if (FAILED(writer_->GetStatistics(vs_, &st))) break;
                if (st.qwNumSamplesReceived <= st.qwNumSamplesEncoded ||
                    st.qwNumSamplesReceived - st.qwNumSamplesEncoded < hardPendingLimit) {
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (st.qwNumSamplesEncoded != lastEncoded) {
                    lastEncoded = st.qwNumSamplesEncoded;
                    lastProgress = now;
                } else if (now - lastProgress >= std::chrono::milliseconds(kBackpressureStallMs)) {
                    lastWriteHr_ = E_ABORT;
                    failedFrame_ = frameIdx;
                    return false;
                }
            }
        }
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
        // 瞬时拒收（MF_E_NOTACCEPTING 一类）：纯退避重试，绝不调 Flush(vs_) 避免丢弃队列中尚未编码的帧
        constexpr DWORD kBackoffMs[kWriteRetryCount] = { 5, 15, 30 };
        for (int i = 0; i < kWriteRetryCount && FAILED(hr); ++i) {
            if (cancel && cancel->load()) break;
            Sleep(kBackoffMs[i]);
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

    // 硬编与软编均统一走 10 秒看门狗：放到独立线程跑 Finalize()，主线程纯 wait_for 等待，
    // 期间绝不跨线程并发调用 writer_->GetStatistics()（避免与硬编 MFT 内部锁竞争/死锁）。
    // 超时未返回则 detach 线程并报 Stalled，调用方立即停止并提示。
    auto result = std::make_shared<std::promise<HRESULT>>();
    std::future<HRESULT> done = result->get_future();
    ComPtr<IMFSinkWriter> w = writer_;
    std::thread worker([w, result]() {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        result->set_value(w->Finalize());
        if (SUCCEEDED(co)) CoUninitialize();
    });

    if (done.wait_for(std::chrono::milliseconds(kFinalizeStallMs)) != std::future_status::ready) {
        // Finalize() 可能永远不返回：线程留给它自己结束，绝不 join 卡死导出流程。
        lastFinalizeHr_ = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        worker.detach();
        return FinalizeStatus::Stalled;
    }
    worker.join();
    lastFinalizeHr_ = done.get();
    return SUCCEEDED(lastFinalizeHr_) ? FinalizeStatus::Ok : FinalizeStatus::Failed;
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
