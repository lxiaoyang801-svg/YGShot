#include "mp4_remux.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>

#include <cstdio>
#include <cstring>

namespace yg {

namespace {

constexpr DWORD kNoStream = 0xFFFFFFFFu;
constexpr int64_t kNsPerMs = 10000LL; // 1ms = 10000 个 100ns 单位

struct KeepRange {
    int64_t srcStartMs = 0;
    int64_t srcEndMs = 0;
};

// 把工程时间轴编译成"保留的源区间"列表；任何需要重编码的编辑（变速 / 画面裁剪 / 运镜 / 摄像头 /
// 点击波纹 / 按键 OSD / GIF）一律判定为不可直拷，交由调用方回退到逐帧重编码。
bool buildKeepRanges(const VideoEditProject& proj, std::vector<KeepRange>& out) {
    if (proj.exportAsGif) return false;
    if (!proj.crop.isFull()) return false;
    if (!proj.zooms.empty()) return false;
    if (!proj.speeds.empty()) return false;
    if (proj.camOverlay.enabled && !proj.camMp4Path.empty()) return false;
    if (proj.showKeyOsd && !proj.keyEvents.empty()) return false;
    if (proj.showClickRipples) {
        for (const auto& s : proj.cursorSamples) {
            if (s.eventType != CursorEventType::Move) return false;
        }
    }

    const auto segs = buildTimelineSegments(proj);
    if (segs.empty()) return false;
    out.clear();
    for (const auto& s : segs) {
        if (s.speed < 0.999f || s.speed > 1.001f) return false; // 变速必须重编码
        if (s.srcEndMs <= s.srcStartMs) continue;
        if (!out.empty() && out.back().srcEndMs == s.srcStartMs) out.back().srcEndMs = s.srcEndMs; // 相邻合并
        else out.push_back(KeepRange{ s.srcStartMs, s.srcEndMs });
    }
    return !out.empty();
}

bool seekToMs(IMFSourceReader* reader, int64_t ms) {
    PROPVARIANT pv{};
    pv.vt = VT_I8;
    pv.hVal.QuadPart = ms * kNsPerMs;
    const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
    return SUCCEEDED(hr);
}

// 定位"该时刻之前最近的关键帧"：MP4 源读取器 seek 后必然落在前一个关键帧上，
// 因此 seek 后读到的第一个视频样本时间戳就是我们要的起点。
bool findKeyframeAtOrBefore(IMFSourceReader* reader, DWORD videoStream, int64_t targetMs, int64_t& outKeyMs) {
    if (!seekToMs(reader, targetMs)) return false;
    for (int guard = 0; guard < 2000; ++guard) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        DWORD got = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = reader->ReadSample(videoStream, 0, &got, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
        if (!sample) continue; // STREAMTICK / 媒体类型变更
        if (got != videoStream) continue;
        if (ts < 0) continue;
        outKeyMs = ts / kNsPerMs;
        return true;
    }
    return false;
}

// 判断一个压缩视频样本是否为 IDR 关键帧：直接看 H.264 NAL 类型，不依赖
// MFSampleExtension_CleanPoint（部分 MP4 源读取器不填该属性）。
// MP4 里是 AVCC 长度前缀格式（4 字节大端长度 + NAL，一串多个 NAL），也兼容 Annex-B 起始码。
bool sampleIsIdr(IMFSample* sample) {
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->GetBufferByIndex(0, buffer.GetAddressOf())) || !buffer) return false;

    const BYTE* p = nullptr;
    DWORD len = 0;
    ComPtr<IMF2DBuffer> buf2d;
    LONG pitch2d = 0;
    bool locked2d = false;
    bool locked1d = false;
    HRESULT hrLock = buffer->Lock(const_cast<BYTE**>(&p), nullptr, &len);
    if (SUCCEEDED(hrLock)) {
        locked1d = true;
    }
    if (!locked1d || !p) {
        if (locked1d) {
            buffer->Unlock();
            locked1d = false;
        }
        p = nullptr;
        if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(buf2d.GetAddressOf()))) && buf2d &&
            SUCCEEDED(buf2d->Lock2D(const_cast<BYTE**>(&p), &pitch2d))) {
            locked2d = true;
            DWORD curLen = 0;
            if (SUCCEEDED(buffer->GetCurrentLength(&curLen))) len = curLen;
        }
    }
    if (!p || len < 5) {
        if (locked2d) buf2d->Unlock2D();
        else if (locked1d) buffer->Unlock();
        return false;
    }

    bool idr = false;
    if (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1))) {
        // Annex-B：扫起始码，找到第一个真正的切片 NAL（跳过 SPS/PPS/SEI/AUD）
        for (DWORD i = 0; i + 4 < len && i < 8192; ++i) {
            if (p[i] != 0 || p[i + 1] != 0) continue;
            if (p[i + 2] != 1 && !(p[i + 2] == 0 && p[i + 3] == 1)) continue;
            const DWORD off = (p[i + 2] == 1) ? i + 3 : i + 4;
            if (off >= len) break;
            const int t = p[off] & 0x1F;
            if (t == 5) { idr = true; break; }
            if (t == 1) break; // 已到非 IDR 切片，说明本样本不是关键帧
        }
    } else {
        // AVCC：顺着长度前缀逐个 NAL 往后看
        size_t off = 0;
        for (int i = 0; i < 12 && off + 5 <= len; ++i) {
            const uint32_t nalLen = (static_cast<uint32_t>(p[off]) << 24) | (static_cast<uint32_t>(p[off + 1]) << 16) |
                                    (static_cast<uint32_t>(p[off + 2]) << 8) | static_cast<uint32_t>(p[off + 3]);
            if (nalLen == 0 || off + 4 + nalLen > len) break;
            const int t = p[off + 4] & 0x1F;
            if (t == 5) { idr = true; break; }
            if (t == 1) break; // 非 IDR 切片
            off += 4 + nalLen;
        }
    }

    if (locked2d) buf2d->Unlock2D();
    else buffer->Unlock();
    return idr;
}

// 顺序前扫，找 targetMs 之后的第一个真正关键帧。
// 优先用源读取器给出的 MFSampleExtension_CleanPoint，缺失时退回解析 H.264 NAL。
bool findNextKeyframeAfter(IMFSourceReader* reader, DWORD videoStream, int64_t targetMs, int64_t& outKeyMs) {
    bool cleanPointSupported = true;
    for (int guard = 0; guard < 600; ++guard) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        DWORD got = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = reader->ReadSample(videoStream, 0, &got, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
        if (!sample || got != videoStream) continue;
        UINT32 cleanPoint = 0;
        if (cleanPointSupported && FAILED(sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint))) {
            cleanPointSupported = false;
        }
        const bool isKey = cleanPointSupported ? (cleanPoint != 0) : sampleIsIdr(sample.Get());
        if (!isKey) continue;
        if (ts / kNsPerMs <= targetMs) continue;
        outKeyMs = ts / kNsPerMs;
        return true;
    }
    return false;
}

// 取"距离目标时刻最近"的关键帧：先拿前一个（必然 ≤ target），再顺序前扫拿后一个，
// 二者取更近者（距离相同时优先取前一个，宁可多留一点画面也不丢用户保留的内容）。
// 这把关键帧对齐误差从 1 个 GOP（实测录制端约 1 秒）压到半个 GOP。
bool findNearestKeyframe(IMFSourceReader* reader, DWORD videoStream, int64_t targetMs, int64_t& outKeyMs) {
    int64_t prev = -1;
    if (!findKeyframeAtOrBefore(reader, videoStream, targetMs, prev)) return false;
    outKeyMs = prev;
    int64_t next = -1;
    if (findNextKeyframeAfter(reader, videoStream, targetMs, next) && next > targetMs) {
        if ((next - targetMs) < (targetMs - prev)) outKeyMs = next;
    }
    return true;
}

} // namespace

bool tryRemuxTrimOnly(const VideoEditProject& proj,
                      const std::wstring& srcPath,
                      const std::wstring& dstPath,
                      std::atomic<bool>& cancel,
                      const std::function<void(int)>& onProgress) {
    std::vector<KeepRange> ranges;
    if (!buildKeepRanges(proj, ranges)) return false;
    if (srcPath.empty() || dstPath.empty()) return false;

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, reader.GetAddressOf())) || !reader) {
        return false;
    }

    // 1) 探测真实流索引与原生压缩类型（后续全部使用真实索引，避免 pseudo-index 混淆）
    DWORD videoStream = kNoStream;
    DWORD audioStream = kNoStream;
    ComPtr<IMFMediaType> videoNative;
    ComPtr<IMFMediaType> audioNative;
    for (DWORD i = 0; i < 16; ++i) {
        ComPtr<IMFMediaType> mt;
        const HRESULT hr = reader->GetNativeMediaType(i, 0, mt.GetAddressOf());
        if (FAILED(hr)) {
            if (hr == MF_E_INVALIDSTREAMNUMBER) break;
            continue;
        }
        if (!mt) continue;
        GUID major{};
        if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
        if (major == MFMediaType_Video && videoStream == kNoStream) {
            videoStream = i;
            videoNative = mt;
        } else if (major == MFMediaType_Audio && audioStream == kNoStream) {
            audioStream = i;
            audioNative = mt;
        }
    }
    if (videoStream == kNoStream || !videoNative) return false;

    // 只支持 H.264 直拷（HEVC/AV1 等本工具录制端不会产出，也没有回退必要）
    GUID vSub{};
    if (FAILED(videoNative->GetGUID(MF_MT_SUBTYPE, &vSub)) || vSub != MFVideoFormat_H264) return false;
    UINT32 vW = 0, vH = 0;
    if (FAILED(MFGetAttributeSize(videoNative.Get(), MF_MT_FRAME_SIZE, &vW, &vH)) || vW == 0 || vH == 0) return false;
    if (static_cast<int>(vW) != proj.sourceWidth || static_cast<int>(vH) != proj.sourceHeight) return false;

    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(videoStream, TRUE);
    // pMediaType 传 nullptr = "只输出原生压缩样本，不做任何解码/转换"
    if (FAILED(reader->SetCurrentMediaType(videoStream, nullptr, nullptr))) {
        if (FAILED(reader->SetCurrentMediaType(videoStream, nullptr, videoNative.Get()))) return false;
    }

    bool useAudio = false;
    if (audioStream != kNoStream && audioNative) {
        GUID aSub{};
        if (SUCCEEDED(audioNative->GetGUID(MF_MT_SUBTYPE, &aSub)) && aSub == MFAudioFormat_AAC) {
            reader->SetStreamSelection(audioStream, TRUE);
            if (FAILED(reader->SetCurrentMediaType(audioStream, nullptr, nullptr))) {
                reader->SetCurrentMediaType(audioStream, nullptr, audioNative.Get());
            }
            ComPtr<IMFMediaType> cur;
            GUID curSub{};
            if (SUCCEEDED(reader->GetCurrentMediaType(audioStream, cur.GetAddressOf())) && cur &&
                SUCCEEDED(cur->GetGUID(MF_MT_SUBTYPE, &curSub)) && curSub == MFAudioFormat_AAC) {
                useAudio = true;
            } else {
                reader->SetStreamSelection(audioStream, FALSE);
            }
        }
    }

    // 2) 逐段定位关键帧（每段起点对齐到最近关键帧，段尾精确不越界）
    std::vector<int64_t> keyMs(ranges.size(), -1);
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (cancel.load()) return false;
        if (!findNearestKeyframe(reader.Get(), videoStream, ranges[i].srcStartMs, keyMs[i])) return false;
        if (keyMs[i] >= ranges[i].srcEndMs) return false; // 该段短于对齐误差，交给重编码保证精度
        // 相邻两段在源时间轴上不得重叠，否则前一段丢弃的样本正是后一段需要的
        if (i > 0 && keyMs[i] <= ranges[i - 1].srcEndMs) return false;
    }

    int64_t totalOutNs = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const int64_t endNs = ranges[i].srcEndMs * kNsPerMs;
        const int64_t startNs = keyMs[i] * kNsPerMs;
        if (endNs > startNs) totalOutNs += endNs - startNs;
    }
    if (totalOutNs <= 0) return false;

    // 3) 建立纯直拷 SinkWriter（输出类型 = 输入类型 = 原生 H.264/AAC）
    ComPtr<IMFAttributes> wattrs;
    MFCreateAttributes(wattrs.GetAddressOf(), 1);
    if (wattrs) wattrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    ComPtr<IMFSinkWriter> writer;
    if (FAILED(MFCreateSinkWriterFromURL(dstPath.c_str(), nullptr, wattrs.Get(), writer.GetAddressOf())) || !writer) {
        return false;
    }

    auto cloneType = [](IMFMediaType* src, ComPtr<IMFMediaType>& dst) -> bool {
        if (!src) return false;
        if (FAILED(MFCreateMediaType(dst.GetAddressOf())) || !dst) return false;
        return SUCCEEDED(src->CopyAllItems(dst.Get()));
    };

    DWORD vOut = kNoStream;
    DWORD aOut = kNoStream;
    ComPtr<IMFMediaType> vOutType;
    ComPtr<IMFMediaType> vInType;
    if (!cloneType(videoNative.Get(), vOutType) || !cloneType(videoNative.Get(), vInType)) return false;
    if (FAILED(writer->AddStream(vOutType.Get(), &vOut))) return false;
    if (FAILED(writer->SetInputMediaType(vOut, vInType.Get(), nullptr))) return false;

    if (useAudio) {
        ComPtr<IMFMediaType> aOutType;
        ComPtr<IMFMediaType> aInType;
        if (!cloneType(audioNative.Get(), aOutType) || !cloneType(audioNative.Get(), aInType)) return false;
        // 声音直拷不支持时必须整体回退，绝不产出无声视频
        if (FAILED(writer->AddStream(aOutType.Get(), &aOut))) return false;
        if (FAILED(writer->SetInputMediaType(aOut, aInType.Get(), nullptr))) return false;
    }
    if (FAILED(writer->BeginWriting())) return false;

    // 4) 回到文件头开始顺序直拷
    if (!seekToMs(reader.Get(), 0)) return false;

    size_t ri = 0;
    int64_t outBaseNs = 0;
    int64_t videoWritten = 0;
    bool failed = false;
    bool hitEos = false;
    int lastPct = -1;

    while (ri < ranges.size() && !cancel.load()) {
        const int64_t startNs = keyMs[ri] * kNsPerMs;
        const int64_t endNs = ranges[ri].srcEndMs * kNsPerMs;
        if (endNs <= startNs) {
            ++ri;
            continue;
        }
        bool rangeDone = false;
        bool eos = false;
        while (!rangeDone && !cancel.load()) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            DWORD got = 0;
            ComPtr<IMFSample> sample;
            const HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM), 0,
                                                 &got, &flags, &ts, sample.GetAddressOf());
            if (FAILED(hr)) {
                failed = true;
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                eos = true;
                break;
            }
            if (!sample) continue; // STREAMTICK / 媒体类型变更
            if (ts < startNs) continue;  // 段起点之前的预滚或被删内容
            if (ts >= endNs) {
                rangeDone = true; // 越过本段末尾，本样本丢弃
                break;
            }

            DWORD target = kNoStream;
            if (got == videoStream) target = vOut;
            else if (useAudio && got == audioStream) target = aOut;
            if (target == kNoStream) continue;

            const LONGLONG outTs = outBaseNs + (ts - startNs);
            sample->SetSampleTime(outTs);
            if (FAILED(writer->WriteSample(target, sample.Get()))) {
                failed = true;
                break;
            }
            if (got == videoStream) ++videoWritten;

            if (onProgress) {
                const int pct = static_cast<int>((outTs * 100LL) / totalOutNs);
                if (pct != lastPct) {
                    lastPct = pct;
                    onProgress(std::clamp(pct, 0, 99));
                }
            }
        }
        if (failed) break;
        if (eos) {
            // 源文件在最后一段自然结束（mp4 实际时长常比元数据少一帧）：属正常结束而非失败
            hitEos = true;
            break;
        }
        outBaseNs += (endNs - startNs);
        ++ri;
    }

    bool ok = false;
    const bool allRangesDone = (ri == ranges.size()) || (hitEos && ri + 1 == ranges.size());
    if (!failed && !cancel.load() && allRangesDone && videoWritten > 0) {
        ok = SUCCEEDED(writer->Finalize());
    }
    writer.Reset();
    reader.Reset();
    if (!ok) DeleteFileW(dstPath.c_str());
    else if (onProgress) onProgress(100);
    return ok;
}

// ==================== 多源顺序拼接（包级流拷贝，零重编码） ====================

namespace {

struct CompressedSource {
    ComPtr<IMFSourceReader> reader;
    DWORD videoStream = kNoStream;
    DWORD audioStream = kNoStream;
    ComPtr<IMFMediaType> videoNative;
    ComPtr<IMFMediaType> audioNative;
    LONGLONG frameDurNs = 0;
};

bool openCompressedSource(const std::wstring& path, CompressedSource& out) {
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, out.reader.GetAddressOf())) || !out.reader) return false;
    for (DWORD i = 0; i < 16; ++i) {
        ComPtr<IMFMediaType> mt;
        const HRESULT hr = out.reader->GetNativeMediaType(i, 0, mt.GetAddressOf());
        if (FAILED(hr)) {
            if (hr == MF_E_INVALIDSTREAMNUMBER) break;
            continue;
        }
        if (!mt) continue;
        GUID major{};
        if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
        if (major == MFMediaType_Video && out.videoStream == kNoStream) {
            out.videoStream = i;
            out.videoNative = mt;
        } else if (major == MFMediaType_Audio && out.audioStream == kNoStream) {
            out.audioStream = i;
            out.audioNative = mt;
        }
    }
    if (out.videoStream == kNoStream || !out.videoNative) return false;
    GUID sub{};
    if (FAILED(out.videoNative->GetGUID(MF_MT_SUBTYPE, &sub)) || sub != MFVideoFormat_H264) return false;
    UINT32 num = 0, den = 0;
    if (SUCCEEDED(MFGetAttributeRatio(out.videoNative.Get(), MF_MT_FRAME_RATE, &num, &den)) && num > 0 && den > 0) {
        out.frameDurNs = static_cast<LONGLONG>(den) * 10000000LL / num;
    }
    out.reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    out.reader->SetStreamSelection(out.videoStream, TRUE);
    // pMediaType = nullptr 表示「只输出原生压缩样本，不做任何解码/转换」
    if (FAILED(out.reader->SetCurrentMediaType(out.videoStream, nullptr, nullptr))) {
        if (FAILED(out.reader->SetCurrentMediaType(out.videoStream, nullptr, out.videoNative.Get()))) return false;
    }
    return true;
}

bool cloneMediaType(IMFMediaType* src, ComPtr<IMFMediaType>& dst) {
    if (!src) return false;
    if (FAILED(MFCreateMediaType(dst.GetAddressOf())) || !dst) return false;
    return SUCCEEDED(src->CopyAllItems(dst.Get()));
}

} // namespace

bool concatSegmentFiles(const ConcatSegmentOptions& opt) {
    if (opt.srcPaths.empty() || opt.dstPath.empty()) return false;
    auto cancelled = [&]() { return opt.cancel && opt.cancel->load(); };

    std::vector<CompressedSource> srcs(opt.srcPaths.size());
    for (size_t i = 0; i < opt.srcPaths.size(); ++i) {
        if (cancelled() || !openCompressedSource(opt.srcPaths[i], srcs[i])) return false;
    }

    ComPtr<IMFAttributes> wa;
    MFCreateAttributes(wa.GetAddressOf(), 1);
    if (wa) wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    ComPtr<IMFSinkWriter> writer;
    if (FAILED(MFCreateSinkWriterFromURL(opt.dstPath.c_str(), nullptr, wa.Get(), writer.GetAddressOf())) || !writer) return false;

    ComPtr<IMFMediaType> vOut, vIn;
    DWORD vO = kNoStream, aO = kNoStream;
    if (!cloneMediaType(srcs[0].videoNative.Get(), vOut) || !cloneMediaType(srcs[0].videoNative.Get(), vIn)) return false;
    if (FAILED(writer->AddStream(vOut.Get(), &vO)) || FAILED(writer->SetInputMediaType(vO, vIn.Get(), nullptr))) return false;

    if (opt.writeAudio) {
        // opt.writeAudio 写入的是 16-bit 48kHz 立体声 PCM：必须构造干净的 AAC 输出类型与 PCM 输入类型，
        // 不能克隆源文件的 audioNative（其自带容器 USER_DATA 会导致 AAC 编码器 MFT 拒收 PCM 输入）。
        UINT32 rate = 48000, ch = 2;
        for (const auto& s : srcs) {
            if (!s.audioNative) continue;
            s.audioNative->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
            s.audioNative->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            break;
        }
        if (rate == 0) rate = 48000;
        if (ch == 0) ch = 2;
        ComPtr<IMFMediaType> aOut, aIn;
        MFCreateMediaType(aOut.GetAddressOf());
        aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);

        MFCreateMediaType(aIn.GetAddressOf());
        aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2);
        aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * 2);
        if (FAILED(writer->AddStream(aOut.Get(), &aO)) || FAILED(writer->SetInputMediaType(aO, aIn.Get(), nullptr))) return false;
    }
    if (FAILED(writer->BeginWriting())) return false;

    int64_t outBaseNs = 0;
    int64_t lastEndNs = 0;
    size_t videoWritten = 0;
    bool failed = false;
    for (size_t i = 0; i < srcs.size() && !cancelled(); ++i) {
        auto& s = srcs[i];
        bool hasFirstTs = false;
        LONGLONG firstTs = 0;
        for (;;) {
            DWORD flags = 0, got = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            const HRESULT hr = s.reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM), 0,
                                                    &got, &flags, &ts, sample.GetAddressOf());
            if (FAILED(hr)) {
                failed = true;
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample || got != s.videoStream) continue; // 音频样本跳过：由 writeAudio 一次性连续写
            if (!hasFirstTs) {
                firstTs = ts;
                hasFirstTs = true;
            }
            LONGLONG dur = 0;
            if (FAILED(sample->GetSampleDuration(&dur)) || dur <= 0) dur = s.frameDurNs;
            const LONGLONG relTs = std::max<LONGLONG>(0, ts - firstTs);
            const LONGLONG outTs = outBaseNs + relTs;
            sample->SetSampleTime(outTs);
            if (FAILED(writer->WriteSample(vO, sample.Get()))) {
                failed = true;
                break;
            }
            ++videoWritten;
            lastEndNs = std::max(lastEndNs, outTs + dur);
        }
        if (failed) break;
        outBaseNs = lastEndNs; // 下一段紧接上一段最后一个样本的结束时刻
        if (opt.onProgress) opt.onProgress(static_cast<int>(((i + 1) * 99) / srcs.size()));
    }

    bool ok = false;
    if (!failed && !cancelled() && videoWritten > 0) {
        if (opt.writeAudio && !opt.writeAudio(writer.Get(), aO)) failed = true;
        if (!failed) ok = SUCCEEDED(writer->Finalize());
    }
    writer.Reset();
    if (!ok) DeleteFileW(opt.dstPath.c_str());
    else if (opt.onProgress) opt.onProgress(100);
    return ok;
}

// ==================== 段拼接兼容性探测 ====================

namespace {

struct H264StreamDesc {
    UINT32 w = 0, h = 0;
    UINT32 fpsNum = 0, fpsDen = 0;
    UINT32 profile = 0, level = 0;
    std::vector<uint8_t> seqHeader; // MF_MT_MPEG_SEQUENCE_HEADER（SPS/PPS）
};

bool describeH264Stream(const std::wstring& path, H264StreamDesc& out) {
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, reader.GetAddressOf())) || !reader) return false;
    for (DWORD i = 0; i < 16; ++i) {
        ComPtr<IMFMediaType> mt;
        const HRESULT hr = reader->GetNativeMediaType(i, 0, mt.GetAddressOf());
        if (FAILED(hr)) {
            if (hr == MF_E_INVALIDSTREAMNUMBER) break;
            continue;
        }
        if (!mt) continue;
        GUID major{}, sub{};
        if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video) continue;
        if (FAILED(mt->GetGUID(MF_MT_SUBTYPE, &sub)) || sub != MFVideoFormat_H264) continue;
        if (FAILED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &out.w, &out.h))) return false;
        (void)MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &out.fpsNum, &out.fpsDen);
        (void)mt->GetUINT32(MF_MT_MPEG2_PROFILE, &out.profile);
        (void)mt->GetUINT32(MF_MT_MPEG2_LEVEL, &out.level);
        UINT32 blobSize = 0;
        if (SUCCEEDED(mt->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobSize)) && blobSize > 0) {
            out.seqHeader.resize(blobSize);
            if (FAILED(mt->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, out.seqHeader.data(), blobSize, nullptr))) {
                out.seqHeader.clear();
            }
        }
        return true;
    }
    return false;
}

} // namespace

bool probeConcatCompatibility(const std::vector<std::wstring>& paths, std::string& outReason) {
    if (paths.size() < 2) { outReason = "need >=2 segments"; return false; }
    std::vector<H264StreamDesc> ds(paths.size());
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!describeH264Stream(paths[i], ds[i])) {
            outReason = "cannot read H264 stream at " + std::to_string(i);
            return false;
        }
    }
    const auto& a = ds[0];
    for (size_t i = 1; i < ds.size(); ++i) {
        const auto& b = ds[i];
        if (a.w != b.w || a.h != b.h) { outReason = "frame size mismatch at " + std::to_string(i); return false; }
        if (a.fpsNum != b.fpsNum || a.fpsDen != b.fpsDen) { outReason = "frame rate mismatch at " + std::to_string(i); return false; }
        if (a.profile != b.profile) { outReason = "profile mismatch at " + std::to_string(i); return false; }
        if (a.level != b.level) { outReason = "level mismatch at " + std::to_string(i); return false; }
        if (a.seqHeader != b.seqHeader) { outReason = "SPS/PPS mismatch at " + std::to_string(i); return false; }
    }
    outReason = "compatible";
    return true;
}

int runConcatCompatTestCli(const std::wstring& args) {
    const std::wstring flag = L"--concat-compat-test=";
    const size_t p = args.find(flag);
    if (p == std::wstring::npos) return 2;
    const std::wstring rest = args.substr(p + flag.size());
    const size_t bar = rest.find(L'|');
    if (bar == std::wstring::npos) return 2;
    std::wstring a = rest.substr(0, bar);
    std::wstring b = rest.substr(bar + 1);
    auto trimQuotes = [](std::wstring& s) {
        while (!s.empty() && (s.front() == L'"' || s.front() == L'\'')) s.erase(s.begin());
        while (!s.empty() && (s.back() == L'"' || s.back() == L'\'')) s.pop_back();
    };
    trimQuotes(a);
    trimQuotes(b);
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::printf("CONCAT-COMPAT mf_init=0\n");
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 3;
    }
    std::vector<H264StreamDesc> ds(2);
    const bool da = describeH264Stream(a, ds[0]);
    const bool db = describeH264Stream(b, ds[1]);
    std::string reason;
    const bool ok = da && db && probeConcatCompatibility({ a, b }, reason);
    std::printf("CONCAT-COMPAT read_a=%d read_b=%d ok=%d a[w=%u h=%u fps=%u/%u prof=%u lvl=%u sps=%zu] "
                "b[w=%u h=%u fps=%u/%u prof=%u lvl=%u sps=%zu] reason=%s\n",
                da ? 1 : 0, db ? 1 : 0, ok ? 1 : 0,
                ds[0].w, ds[0].h, ds[0].fpsNum, ds[0].fpsDen, ds[0].profile, ds[0].level, ds[0].seqHeader.size(),
                ds[1].w, ds[1].h, ds[1].fpsNum, ds[1].fpsDen, ds[1].profile, ds[1].level, ds[1].seqHeader.size(),
                reason.c_str());
    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return (da && db) ? 0 : 4;
}

} // namespace yg
