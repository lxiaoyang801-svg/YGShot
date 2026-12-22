#include "video_editor.h"
#include "gpu_compositor.h"
#include "gif_encoder.h"
#include "lang.h"
#include "mp4_remux.h"
#include "mp4_segment_writer.h"
#include "export_project.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <strmif.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <propvarutil.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>

namespace yg {

namespace {

constexpr wchar_t kEditorClass[] = L"YGShot_VideoEditorWindow";
constexpr UINT_PTR kTimerPlay = 1;
constexpr UINT WM_EDITOR_STRIP_READY = WM_APP + 250;
constexpr UINT WM_EDITOR_EXPORT_DONE = WM_APP + 251;
constexpr UINT WM_EDITOR_EXPORT_PROG = WM_APP + 252;
constexpr UINT WM_EDITOR_FRAME_READY = WM_APP + 253;

constexpr int kExportAudioRate = 48000;
constexpr int kExportAudioCh = 2;

bool ptInF(POINT pt, const D2D1_RECT_F& r) {
    return static_cast<float>(pt.x) >= r.left && static_cast<float>(pt.x) <= r.right &&
           static_cast<float>(pt.y) >= r.top && static_cast<float>(pt.y) <= r.bottom;
}

void configureEditorSingleLineEllipsis(IDWriteTextFormat* fmt) {
    if (!fmt || !gfx().dwrite) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(gfx().dwrite->CreateEllipsisTrimmingSign(fmt, ellipsis.GetAddressOf())) && ellipsis) {
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        fmt->SetTrimming(&trim, ellipsis.Get());
    }
}

// 剪辑窗口底栏与浮层 Direct2D 抗锯齿圆头矢量图标（0 Emoji / 0 锯齿）
void drawEditorVectorIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* stroke,
                          float cx, float cy, int kind, uint32_t rgb, float d) {
    br->SetColor(colorFromRGB(rgb));
    const float sw = 1.65f * d;

    if (kind == 0) { // 播放三角形
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 4.2f * d, cy - 6.0f * d), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx + 6.0f * d, cy));
                sink->AddLine(D2D1::Point2F(cx - 4.2f * d, cy + 6.0f * d));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), br);
            }
        }
        return;
    }
    if (kind == 1) { // 暂停双圆角竖条
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.8f * d, cy - 5.8f * d, cx - 1.6f * d, cy + 5.8f * d), 1.4f * d, 1.4f * d), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.6f * d, cy - 5.8f * d, cx + 4.8f * d, cy + 5.8f * d), 1.4f * d, 1.4f * d), br);
        return;
    }
    if (kind == 2) { // 文件夹
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 7.5f * d, cy - 5.2f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(cx - 1.8f * d, cy - 5.2f * d));
                sink->AddLine(D2D1::Point2F(cx + 0.2f * d, cy - 3.0f * d));
                sink->AddLine(D2D1::Point2F(cx + 7.5f * d, cy - 3.0f * d));
                sink->AddLine(D2D1::Point2F(cx + 7.5f * d, cy + 5.6f * d));
                sink->AddLine(D2D1::Point2F(cx - 7.5f * d, cy + 5.6f * d));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, sw, stroke);
            }
        }
        return;
    }
    if (kind == 3) { // 软盘另存为
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.8f * d, cy - 6.8f * d, cx + 6.8f * d, cy + 6.8f * d), 2.0f * d, 2.0f * d), br, sw, stroke);
        rt->DrawRectangle(D2D1::RectF(cx - 3.8f * d, cy - 6.8f * d, cx + 2.8f * d, cy - 1.6f * d), br, sw, stroke);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.0f * d, cy + 1.2f * d, cx + 4.0f * d, cy + 6.8f * d), 1.0f * d, 1.0f * d), br, sw, stroke);
        return;
    }
    if (kind == 4) { // 快捷保存向下箭头
        rt->DrawLine(D2D1::Point2F(cx, cy - 6.8f * d), D2D1::Point2F(cx, cy + 2.8f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f * d, cy - 1.2f * d), D2D1::Point2F(cx, cy + 3.0f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx + 4.2f * d, cy - 1.2f * d), D2D1::Point2F(cx, cy + 3.0f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 6.8f * d, cy + 6.2f * d), D2D1::Point2F(cx + 6.8f * d, cy + 6.2f * d), br, sw, stroke);
        return;
    }
    if (kind == 5) { // 复制文件双页
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.6f * d, cy - 3.6f * d, cx + 6.6f * d, cy + 6.8f * d), 1.8f * d, 1.8f * d), br, sw, stroke);
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 2.6f * d, cy + 3.6f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(cx - 6.6f * d, cy + 3.6f * d));
                sink->AddLine(D2D1::Point2F(cx - 6.6f * d, cy - 6.8f * d));
                sink->AddLine(D2D1::Point2F(cx + 2.6f * d, cy - 6.8f * d));
                sink->AddLine(D2D1::Point2F(cx + 2.6f * d, cy - 3.6f * d));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, sw, stroke);
            }
        }
        return;
    }
    if (kind == 6) { // 精致 8 齿齿轮（运镜参数浮层按钮）
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                constexpr int kTeeth = 8;
                constexpr double kTwoPi = 6.28318530717958647692;
                const float rIn = 4.5f * d;
                const float rOut = 6.6f * d;
                bool started = false;
                for (int i = 0; i < kTeeth; ++i) {
                    double b = (static_cast<double>(i) / kTeeth) * kTwoPi;
                    double st = kTwoPi / kTeeth;
                    D2D1_POINT_2F p0{ cx + static_cast<float>(std::cos(b + st * 0.14) * rIn),  cy + static_cast<float>(std::sin(b + st * 0.14) * rIn) };
                    D2D1_POINT_2F p1{ cx + static_cast<float>(std::cos(b + st * 0.28) * rOut), cy + static_cast<float>(std::sin(b + st * 0.28) * rOut) };
                    D2D1_POINT_2F p2{ cx + static_cast<float>(std::cos(b + st * 0.54) * rOut), cy + static_cast<float>(std::sin(b + st * 0.54) * rOut) };
                    D2D1_POINT_2F p3{ cx + static_cast<float>(std::cos(b + st * 0.68) * rIn),  cy + static_cast<float>(std::sin(b + st * 0.68) * rIn) };
                    if (!started) { sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW); started = true; }
                    else sink->AddLine(p0);
                    sink->AddLine(p1); sink->AddLine(p2); sink->AddLine(p3);
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, 1.45f * d, stroke);
            }
        }
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.1f * d, 2.1f * d), br, 1.45f * d, stroke);
        return;
    }
    if (kind == 7) { // 鼠标指针箭头（跟随鼠标按钮）
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 3.8f * d, cy - 5.2f * d), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx + 4.6f * d, cy + 0.7f * d));
                sink->AddLine(D2D1::Point2F(cx + 0.6f * d, cy + 1.3f * d));
                sink->AddLine(D2D1::Point2F(cx + 2.6f * d, cy + 5.3f * d));
                sink->AddLine(D2D1::Point2F(cx + 1.0f * d, cy + 6.1f * d));
                sink->AddLine(D2D1::Point2F(cx - 1.0f * d, cy + 2.1f * d));
                sink->AddLine(D2D1::Point2F(cx - 3.8f * d, cy + 4.6f * d));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), br);
            }
        }
        return;
    }
}

std::wstring formatClockMs(int64_t ms) {
    int64_t totalSec = std::max<int64_t>(0, ms / 1000);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02lld:%02lld", totalSec / 60, totalSec % 60);
    return buf;
}

std::wstring buildDefaultExportPath(const std::wstring& saveDir, bool asGif) {
    std::wstring dir = saveDir.empty() ? getDefaultRecordSaveDir() : saveDir;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[96]{};
    swprintf_s(name, L"YGShot_%04u%02u%02u_%02u%02u%02u.%s",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               asGif ? L"gif" : L"mp4");
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    return dir + name;
}

bool copyFilePathToClipboard(HWND owner, const std::wstring& filePath) {
    if (filePath.empty()) return false;
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = sizeof(DROPFILES) + (filePath.size() + 2) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!hMem) { CloseClipboard(); return false; }
    auto* df = static_cast<DROPFILES*>(GlobalLock(hMem));
    if (!df) {
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    std::memcpy(dst, filePath.c_str(), filePath.size() * sizeof(wchar_t));
    GlobalUnlock(hMem);
    bool ok = (SetClipboardData(CF_HDROP, hMem) != nullptr);
    if (!ok) GlobalFree(hMem);
    CloseClipboard();
    return ok;
}

// 轻量流式 Media Foundation 音频解码器（按需逐包解码并连续重采样为 48kHz 立体声 float32 PCM）：
// 1) 无时长上限（彻底移除 900s 硬截断），无论录 30 分钟还是数小时均完整保留全程音轨；
// 2) 恒定极低内存（峰值仅数百 KB~数 MB），静音录制直接探测返回 false 零内存分配；
// 3) 支持精准 Seek 与连续顺序读取，同时服务「剪辑窗实时预览」与「MP4 分块流式导出」。
class MfAudioStreamReader {
public:
    enum class OpenStatus {
        Ok = 0,
        NoAudioStream = 1,
        Error = 2,
    };

    OpenStatus openWithStatus(const std::wstring& path, HRESULT* outHr = nullptr) {
        close();
        if (outHr) *outHr = S_OK;
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, reader_.GetAddressOf());
        if (FAILED(hr) || !reader_) {
            if (outHr) *outHr = FAILED(hr) ? hr : E_FAIL;
            return OpenStatus::Error;
        }
        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        hr = reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
        if (FAILED(hr)) {
            close();
            if (hr == MF_E_INVALIDSTREAMNUMBER) return OpenStatus::NoAudioStream;
            if (outHr) *outHr = hr;
            return OpenStatus::Error;
        }

        HRESULT lastMtHr = S_OK;
        auto trySetAudioMt = [&](const GUID& sub, UINT32 bits, bool forceRateCh) -> bool {
            ComPtr<IMFMediaType> mt;
            MFCreateMediaType(mt.GetAddressOf());
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            mt->SetGUID(MF_MT_SUBTYPE, sub);
            if (bits > 0) mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
            if (forceRateCh) {
                mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kExportAudioRate);
                mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kExportAudioCh);
            }
            lastMtHr = reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, mt.Get());
            return SUCCEEDED(lastMtHr);
        };
        // 优先请求 48kHz/2ch；若源片为 44.1kHz/单声道/5.1 导致协商失败，回退按源片原生采样率/声道解码，
        // 再交由下方 refreshFormat() + 内置重采样器转 48kHz 立体声，杜绝非标准音轨静默无声。
        if (!trySetAudioMt(MFAudioFormat_Float, 32, true) &&
            !trySetAudioMt(MFAudioFormat_PCM, 16, true) &&
            !trySetAudioMt(MFAudioFormat_Float, 32, false) &&
            !trySetAudioMt(MFAudioFormat_PCM, 16, false)) {
            close();
            if (outHr) *outHr = FAILED(lastMtHr) ? lastMtHr : E_FAIL;
            return OpenStatus::Error;
        }
        refreshFormat();
        return OpenStatus::Ok;
    }

    bool open(const std::wstring& path) {
        return openWithStatus(path) == OpenStatus::Ok;
    }

    void close() {
        reader_.Reset();
        srcRate_ = kExportAudioRate;
        srcCh_ = kExportAudioCh;
        srcBits_ = 32;
        isFloat_ = true;
        buf48k_.clear();
        bufReadFrame_ = 0;
        bufStartFrame_ = 0;
        hasStreamPos_ = false;
        eof_ = false;
        resetResampler();
    }

    bool isOpen() const { return reader_ != nullptr; }

    bool seekToFrame(int64_t targetFrame48k) {
        if (!reader_) return false;
        targetFrame48k = std::max<int64_t>(0, targetFrame48k);

        // 若目标帧正好落在当前已解码小缓冲内，零 Seek 直接移动游标
        const size_t totalBufF = buf48k_.size() / 2;
        if (hasStreamPos_ && targetFrame48k >= bufStartFrame_ &&
            targetFrame48k <= bufStartFrame_ + static_cast<int64_t>(totalBufF)) {
            bufReadFrame_ = static_cast<size_t>(targetFrame48k - bufStartFrame_);
            return true;
        }
        // 若目标帧就在紧邻前方一小段（<= 120ms），直接顺序跳过避免频繁 Seek 造成 AAC 预卷抖动
        const int64_t curFrame = hasStreamPos_ ? (bufStartFrame_ + static_cast<int64_t>(bufReadFrame_)) : -1;
        if (hasStreamPos_ && !eof_ && targetFrame48k > curFrame && targetFrame48k - curFrame <= kExportAudioRate / 8) {
            int64_t toSkip = targetFrame48k - curFrame;
            std::vector<float> discard(std::min<size_t>(static_cast<size_t>(toSkip), 4096) * 2);
            while (toSkip > 0) {
                size_t want = static_cast<size_t>(std::min<int64_t>(toSkip, 4096));
                size_t got = readFrames(discard.data(), want);
                if (got == 0) break;
                toSkip -= static_cast<int64_t>(got);
            }
            return true;
        }

        // 提前 40ms Seek 给 AAC 解码器留出 MDCT 预卷暖机帧，随后精准裁齐到 targetFrame48k
        const int64_t targetMs = (targetFrame48k * 1000LL) / kExportAudioRate;
        const int64_t seekMs = (targetMs > 40) ? (targetMs - 40) : 0;
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = seekMs * 10000LL;
        reader_->SetCurrentPosition(GUID_NULL, pos);

        buf48k_.clear();
        bufReadFrame_ = 0;
        bufStartFrame_ = targetFrame48k;
        hasStreamPos_ = false;
        eof_ = false;
        resetResampler();

        // 追帧到精确目标帧（放宽至 512 包覆盖 >10s 关键帧间隔，并用每个包真实时间戳校准无漂移）
        for (int iter = 0; iter < 512 && !eof_; ++iter) {
            if (!pullNextPacket()) break;
            const int64_t availEnd = bufStartFrame_ + static_cast<int64_t>(buf48k_.size() / 2);
            if (availEnd <= targetFrame48k) {
                buf48k_.clear();
                bufReadFrame_ = 0;
                bufStartFrame_ = availEnd;
                hasStreamPos_ = false;
                continue;
            }
            if (bufStartFrame_ < targetFrame48k) {
                bufReadFrame_ = static_cast<size_t>(targetFrame48k - bufStartFrame_);
            } else if (bufStartFrame_ > targetFrame48k) {
                // 目标点早于解码出的首个音频帧（如开头静音/音频起播延迟），前端补静音对齐
                const int64_t gap = std::min<int64_t>(bufStartFrame_ - targetFrame48k, static_cast<int64_t>(kExportAudioRate) * 2);
                if (gap > 0) {
                    std::vector<float> padded(static_cast<size_t>(gap) * 2 + buf48k_.size(), 0.0f);
                    std::memcpy(padded.data() + static_cast<size_t>(gap) * 2, buf48k_.data(), buf48k_.size() * sizeof(float));
                    buf48k_.swap(padded);
                    bufStartFrame_ -= gap;
                    bufReadFrame_ = 0;
                }
            }
            return true;
        }
        return true;
    }

    bool seekToMs(int64_t targetMs) {
        return seekToFrame((std::max<int64_t>(0, targetMs) * kExportAudioRate) / 1000LL);
    }

    size_t readFrames(float* dstInterleaved, size_t maxFrames) {
        if (!reader_ || !dstInterleaved || maxFrames == 0) return 0;
        size_t written = 0;
        while (written < maxFrames) {
            const size_t totalBufF = buf48k_.size() / 2;
            const size_t avail = (totalBufF > bufReadFrame_) ? (totalBufF - bufReadFrame_) : 0;
            if (avail > 0) {
                const size_t take = std::min(avail, maxFrames - written);
                std::memcpy(dstInterleaved + written * 2,
                            buf48k_.data() + bufReadFrame_ * 2,
                            take * 2 * sizeof(float));
                bufReadFrame_ += take;
                written += take;
                if (bufReadFrame_ >= totalBufF) {
                    bufStartFrame_ += static_cast<int64_t>(totalBufF);
                    buf48k_.clear();
                    bufReadFrame_ = 0;
                } else if (bufReadFrame_ >= 16384) {
                    const size_t rem = totalBufF - bufReadFrame_;
                    std::memmove(buf48k_.data(), buf48k_.data() + bufReadFrame_ * 2, rem * 2 * sizeof(float));
                    buf48k_.resize(rem * 2);
                    bufStartFrame_ += static_cast<int64_t>(bufReadFrame_);
                    bufReadFrame_ = 0;
                }
                continue;
            }
            if (eof_ || !pullNextPacket()) break;
        }
        return written;
    }

private:
    void refreshFormat() {
        if (!reader_) return;
        ComPtr<IMFMediaType> curMt;
        if (FAILED(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), curMt.GetAddressOf())) || !curMt) return;
        GUID sub{};
        UINT32 r = kExportAudioRate, c = kExportAudioCh, b = 32;
        curMt->GetGUID(MF_MT_SUBTYPE, &sub);
        curMt->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r);
        curMt->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c);
        curMt->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &b);
        isFloat_ = IsEqualGUID(sub, MFAudioFormat_Float) != FALSE;
        srcRate_ = std::max<UINT32>(8000, r);
        srcCh_ = std::max<UINT32>(1, c);
        srcBits_ = std::max<UINT32>(8, b);
    }

    void resetResampler() {
        hasPrevSample_ = false;
        prevL_ = 0.0f;
        prevR_ = 0.0f;
        resampPos_ = 0.0;
    }

    bool pullNextPacket() {
        if (!reader_ || eof_) return false;
        for (int tries = 0; tries < 32; ++tries) {
            DWORD streamIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                             0, &streamIdx, &flags, &ts, sample.GetAddressOf());
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                eof_ = true;
                return false;
            }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                refreshFormat();
                resetResampler();
            }
            if (!sample) continue;

            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf())) || !buf) continue;
            BYTE* p = nullptr;
            DWORD maxL = 0, curL = 0;
            if (FAILED(buf->Lock(&p, &maxL, &curL)) || !p || curL == 0) {
                if (p) buf->Unlock();
                continue;
            }

            const size_t bytesPerSample = std::max<size_t>(1, srcBits_ / 8);
            const size_t inFrames = curL / (bytesPerSample * srcCh_);
            if (inFrames == 0) {
                buf->Unlock();
                continue;
            }

            const int64_t pktStartFrame = (std::max<LONGLONG>(0, ts) * kExportAudioRate) / 10000000LL;
            if (!hasStreamPos_) {
                bufStartFrame_ = pktStartFrame;
                bufReadFrame_ = 0;
                buf48k_.clear();
                hasStreamPos_ = true;
            } else {
                // 防御性时间戳间隙校准：若源流出现 >10ms（480 帧）的真实丢包/静音断层，补静音对齐防止音画累计漂移
                const int64_t bufEndFrame = bufStartFrame_ + static_cast<int64_t>(buf48k_.size() / 2);
                const int64_t drift = pktStartFrame - bufEndFrame;
                if (drift > 480) {
                    const size_t padF = static_cast<size_t>(std::min<int64_t>(drift, static_cast<int64_t>(kExportAudioRate) * 10));
                    buf48k_.insert(buf48k_.end(), padF * 2, 0.0f);
                }
            }

            auto readSampleCh = [&](size_t f, UINT32 ch) -> float {
                UINT32 ci = std::min(ch, srcCh_ - 1);
                const BYTE* sp = p + (f * srcCh_ + ci) * bytesPerSample;
                if (isFloat_ && srcBits_ == 32) {
                    float v = 0.0f;
                    std::memcpy(&v, sp, 4);
                    return v;
                }
                if (!isFloat_ && srcBits_ == 16) {
                    int16_t v = 0;
                    std::memcpy(&v, sp, 2);
                    return static_cast<float>(v) / 32768.0f;
                }
                if (!isFloat_ && srcBits_ == 24) {
                    int32_t v = static_cast<int32_t>(sp[0]) | (static_cast<int32_t>(sp[1]) << 8) | (static_cast<int32_t>(static_cast<int8_t>(sp[2])) << 16);
                    return static_cast<float>(v) / 8388608.0f;
                }
                if (!isFloat_ && srcBits_ == 32) {
                    int32_t v = 0;
                    std::memcpy(&v, sp, 4);
                    return static_cast<float>(static_cast<double>(v) / 2147483648.0);
                }
                return 0.0f;
            };

            if (srcRate_ == kExportAudioRate) {
                const size_t oldSz = buf48k_.size();
                buf48k_.resize(oldSz + inFrames * 2);
                for (size_t f = 0; f < inFrames; ++f) {
                    float l = readSampleCh(f, 0);
                    float r = (srcCh_ > 1) ? readSampleCh(f, 1) : l;
                    buf48k_[oldSz + f * 2 + 0] = l;
                    buf48k_[oldSz + f * 2 + 1] = r;
                }
            } else {
                // 跨包连续相位线性重采样，杜绝包边界爆音
                const double ratio = static_cast<double>(srcRate_) / static_cast<double>(kExportAudioRate);
                const size_t estOut = static_cast<size_t>(std::ceil(static_cast<double>(inFrames) / ratio)) + 4;
                buf48k_.reserve(buf48k_.size() + estOut * 2);

                double pos = resampPos_;
                const double limit = static_cast<double>(inFrames);
                while (pos < limit) {
                    float l = 0.0f, r = 0.0f;
                    if (pos < 0.0) {
                        float frac = static_cast<float>(pos + 1.0);
                        float l1 = readSampleCh(0, 0);
                        float r1 = (srcCh_ > 1) ? readSampleCh(0, 1) : l1;
                        l = (hasPrevSample_ ? prevL_ : l1) * (1.0f - frac) + l1 * frac;
                        r = (hasPrevSample_ ? prevR_ : r1) * (1.0f - frac) + r1 * frac;
                    } else {
                        size_t i0 = static_cast<size_t>(pos);
                        size_t i1 = std::min(inFrames - 1, i0 + 1);
                        float frac = static_cast<float>(pos - static_cast<double>(i0));
                        float l0 = readSampleCh(i0, 0);
                        float r0 = (srcCh_ > 1) ? readSampleCh(i0, 1) : l0;
                        float l1 = readSampleCh(i1, 0);
                        float r1 = (srcCh_ > 1) ? readSampleCh(i1, 1) : l1;
                        l = l0 * (1.0f - frac) + l1 * frac;
                        r = r0 * (1.0f - frac) + r1 * frac;
                    }
                    buf48k_.push_back(l);
                    buf48k_.push_back(r);
                    pos += ratio;
                }
                prevL_ = readSampleCh(inFrames - 1, 0);
                prevR_ = (srcCh_ > 1) ? readSampleCh(inFrames - 1, 1) : prevL_;
                hasPrevSample_ = true;
                resampPos_ = pos - limit;
            }
            buf->Unlock();
            if (buf48k_.size() / 2 > bufReadFrame_) return true;
        }
        return false;
    }

    ComPtr<IMFSourceReader> reader_;
    UINT32 srcRate_ = kExportAudioRate;
    UINT32 srcCh_ = kExportAudioCh;
    UINT32 srcBits_ = 32;
    bool isFloat_ = true;

    std::vector<float> buf48k_;
    size_t bufReadFrame_ = 0;
    int64_t bufStartFrame_ = 0;
    bool hasStreamPos_ = false;
    bool eof_ = false;

    bool hasPrevSample_ = false;
    float prevL_ = 0.0f;
    float prevR_ = 0.0f;
    double resampPos_ = 0.0;
};

bool testParentDirWritable(const std::wstring& filePath) {
    size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return true;
    std::wstring dir = filePath.substr(0, slash);
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    std::wstring probe = dir + L"\\.ygshot_write_probe_" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

// 计算同轨拖动/缩放时的左右紧邻边界，彻底杜绝任何块重叠或相互穿透
void computeNeighborBounds(const std::vector<TimeRange>& items, int skipIdx,
                           int64_t origStart, int64_t origEnd,
                           int64_t minLim, int64_t maxLim,
                           int64_t& outLeftBound, int64_t& outRightBound) {
    int64_t lb = minLim;
    int64_t rb = maxLim;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        if (i == skipIdx) continue;
        const auto& o = items[static_cast<size_t>(i)];
        if (o.endMs <= origStart) lb = std::max(lb, o.endMs);
        else if (o.startMs >= origEnd) rb = std::min(rb, o.startMs);
    }
    outLeftBound = std::min(lb, origStart);
    outRightBound = std::max(rb, origEnd);
}

// 嵌入式变速滑块常用清晰档位（0.25× ~ 4.0×）
constexpr float kSpeedStops[] = { 0.25f, 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 2.5f, 3.0f, 4.0f };
constexpr int kSpeedStopCount = static_cast<int>(std::size(kSpeedStops));

float speedFromSliderFrac(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    int idx = std::clamp(static_cast<int>(std::lround(t * static_cast<float>(kSpeedStopCount - 1))), 0, kSpeedStopCount - 1);
    return kSpeedStops[idx];
}

float sliderFracFromSpeed(float speed) {
    int best = 0;
    float bestDiff = 1e9f;
    for (int i = 0; i < kSpeedStopCount; ++i) {
        float d = std::fabs(kSpeedStops[i] - speed);
        if (d < bestDiff) { bestDiff = d; best = i; }
    }
    return static_cast<float>(best) / static_cast<float>(kSpeedStopCount - 1);
}

struct ExportDonePayload {
    bool ok = false;
    bool cancelled = false;
    bool copied = false;
    std::wstring dstPath;
    std::wstring error;
    int segments = 1;
};

} // namespace

VideoEditorWindow::VideoEditorWindow() = default;
VideoEditorWindow::~VideoEditorWindow() { close(); }

bool VideoEditorWindow::open(HINSTANCE hInst, HWND ownerMsgHwnd, RecordedSessionResult recorded,
                             const AppSettings& settings, VideoEditorCallbacks cb) {
    close();
    if (!recorded.ok || recorded.tempMp4Path.empty() || !gfx().init()) return false;

    hInst_ = hInst;
    ownerMsgHwnd_ = ownerMsgHwnd;
    settings_ = settings;
    if (settings_.recSaveDir.empty()) settings_.recSaveDir = getDefaultRecordSaveDir();
    cb_ = std::move(cb);

    proj_ = {};
    proj_.sourceMp4Path = recorded.tempMp4Path;
    proj_.camMp4Path = recorded.tempCamMp4Path;
    proj_.sourceWidth = recorded.width;
    proj_.sourceHeight = recorded.height;
    proj_.sourceFps = (recorded.fps > 0) ? recorded.fps : 30;
    proj_.sourceDurationMs = std::max<int64_t>(200, recorded.durationMs);
    proj_.exportAsGif = recorded.exportAsGif;
    proj_.deleteSourceOnClose = true;
    proj_.deleteCamOnClose = true;
    proj_.trimStartMs = 0;
    proj_.trimEndMs = proj_.sourceDurationMs;
    proj_.cursorSamples = std::move(recorded.cursorSamples);
    proj_.keyEvents = std::move(recorded.keyEvents);
    if (!std::is_sorted(proj_.cursorSamples.begin(), proj_.cursorSamples.end(),
                        [](const CursorSample& a, const CursorSample& b) { return a.timeMs < b.timeMs; })) {
        std::sort(proj_.cursorSamples.begin(), proj_.cursorSamples.end(),
                  [](const CursorSample& a, const CursorSample& b) { return a.timeMs < b.timeMs; });
    }
    if (!std::is_sorted(proj_.keyEvents.begin(), proj_.keyEvents.end(),
                        [](const KeystrokeEvent& a, const KeystrokeEvent& b) { return a.timeMs < b.timeMs; })) {
        std::sort(proj_.keyEvents.begin(), proj_.keyEvents.end(),
                  [](const KeystrokeEvent& a, const KeystrokeEvent& b) { return a.timeMs < b.timeMs; });
    }
    proj_.showClickRipples = settings_.editorClickRipples;
    proj_.showKeyOsd = settings_.editorKeyOsd;
    proj_.camOverlay.enabled = !proj_.camMp4Path.empty();
    proj_.camOverlay.style = std::clamp(settings_.recCamStyle, 0, 2);
    proj_.camOverlay.position = std::clamp(settings_.recCamPos, 0, 7);
    proj_.camOverlay.mirror = settings_.recCamMirror;
    proj_.camOverlay.sizeRatio = std::clamp(static_cast<float>(settings_.recCamSizePct) / 100.0f, 0.12f, 0.36f);
    proj_.camOverlay.autoShrinkOnZoom = settings_.recCamAutoAvoid;
    proj_.zoomEasing = static_cast<ZoomEasingMode>(std::clamp(settings_.zoomEasing, 0, 2));
    proj_.zoomSmoothConnect = settings_.zoomSmoothConnect;
    proj_.zoomFollowSmooth = static_cast<float>(std::clamp(settings_.zoomFollowSmooth, 0, 100)) / 100.0f;
    proj_.zoomMotionBlur = static_cast<float>(std::clamp(settings_.zoomMotionBlur, 0, 100)) / 100.0f;

    cropMode_ = false;
    zoomPopoverOpen_ = false;
    overlayPopoverOpen_ = false;
    hasExported_ = false;
    selTrack_ = TrackNone;
    selIdx_ = -1;
    dragOp_ = DragNone;
    hoverBtn_ = -1;
    hoverZoomCtrl_ = -1;
    hoverCurveBtn_ = -1;
    timelineZoom_ = 1.0;
    timelineViewStartMs_ = 0.0;
    dragOrigViewStartMs_ = 0.0;
    hoverTimelineReset_ = false;
    hoverTimelineScroll_ = false;
    playing_ = false;
    playSrcMs_ = 0;
    lastDecodedReqSrcMs_ = 0;
    frameVer_ = 0;
    uploadedFrameVer_ = 0;
    camFrameVer_ = 0;
    uploadedCamVer_ = 0;
    undoStack_.clear();
    redoStack_.clear();
    hasDragSnap_ = false;
    exporting_.store(false);
    exportCancel_.store(false);
    exportPct_.store(0);
    toastText_.clear();
    toastUntil_ = 0;

    if (!initDecoder()) {
        // 打开失败绝不静默删源 MP4，交由调用方抢救保留到 Recordings 并提示用户
        proj_.deleteSourceOnClose = false;
        close();
        return false;
    }

    // 录制期间按快捷打点热键留下的运镜标记点，自动生成非重叠运镜区间
    if (!recorded.zoomMarks.empty()) {
        proj_.zooms = buildZoomRegionsFromMarks(proj_, recorded.zoomMarks);
    }

    // 优先复用录屏期间零开销预采样的胶片缩略图，实现 0ms 秒出（不再等待后台逐帧解码）
    const bool hasPrebuiltThumbs = !recorded.previewThumbs.empty();
    if (hasPrebuiltThumbs) {
        std::lock_guard<std::mutex> lk(stripMu_);
        filmstrip_ = std::move(recorded.previewThumbs);
        stripBmpsDirty_ = true;
    }

    rebuildTimeline();

    POINT pt{};
    GetCursorPos(&pt);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;
    dpi_ = getDpiScaleForPoint(pt);

    const int ww = std::min<int>(rectW(mon) - 40, static_cast<int>(std::lround(1120.0f * dpi_)));
    const int wh = std::min<int>(rectH(mon) - 40, static_cast<int>(std::lround(740.0f * dpi_)));
    const int wx = mon.left + (rectW(mon) - ww) / 2;
    const int wy = mon.top + (rectH(mon) - wh) / 2;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hIcon = loadAppIconShared(hInst_, false);
    wc.hIconSm = loadAppIconShared(hInst_, true);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.style = CS_DBLCLKS;
    wc.lpszClassName = kEditorClass;
    RegisterClassExW(&wc);

    const wchar_t* title = proj_.exportAsGif ? tr(StrId::EditorTitleGif) : tr(StrId::EditorTitleMp4);
    hwnd_ = CreateWindowExW(
        WS_EX_APPWINDOW,
        kEditorClass, title,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        wx, wy, ww, wh,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) {
        proj_.deleteSourceOnClose = false;
        close();
        return false;
    }

    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd_, 20, &darkMode, sizeof(darkMode));
    DwmSetWindowAttribute(hwnd_, 19, &darkMode, sizeof(darkMode));

    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.5f * dpi_, L"zh-CN", fmtUi_.ReleaseAndGetAddressOf());
    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f * dpi_, L"zh-CN", fmtSmall_.ReleaseAndGetAddressOf());
    if (fmtUi_) { fmtUi_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); configureEditorSingleLineEllipsis(fmtUi_.Get()); }
    if (fmtSmall_) { fmtSmall_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); configureEditorSingleLineEllipsis(fmtSmall_.Get()); }
    // 多行正文格式：关闭确认卡片正文含换行与项目符号，必须自动换行且不能带单行省略号
    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * dpi_, L"zh-CN", fmtBody_.ReleaseAndGetAddressOf());
    if (fmtBody_) {
        fmtBody_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        fmtBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmtBody_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, roundStroke_.ReleaseAndGetAddressOf());

    computeLayout();
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd_);

    // 启动后台异步 Scrubbing 解码线程；音频改用按需流式解码（不再全量预解码入内存，彻底消灭长视频 OOM 与 900s 截断）
    scrubStop_ = false;
    scrubHasReq_ = false;
    scrubThread_ = std::thread(&VideoEditorWindow::scrubWorkerLoop, this);
    if (!hasPrebuiltThumbs) {
        buildFilmstripAsync();
    }
    if (recorded.camStreamFailed) {
        showToast(tr(StrId::EditorCamStreamFailed), 5000);
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::EditorCamStreamFailed));
    }
    return true;
}

bool VideoEditorWindow::openProject(const std::wstring& projectPath, HINSTANCE hInst, HWND ownerMsgHwnd,
                                   const AppSettings& settings, VideoEditorCallbacks cb) {
    // 已有未导出的剪辑器时拒绝替换，避免丢失用户当前正在剪的内容
    if (isOpen() && !hasExported_ && (!undoStack_.empty() || !redoStack_.empty())) return false;
    ExportProjectSpec spec;
    if (!readExportProject(projectPath, spec)) return false;
    if (spec.proj.sourceMp4Path.empty() ||
        GetFileAttributesW(spec.proj.sourceMp4Path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    AppSettings s = settings;
    s.recResolution = spec.recResolution;
    s.gifFps = spec.gifFps;
    s.gifResolution = spec.gifResolution;

    RecordedSessionResult rec{};
    rec.ok = true;
    rec.tempMp4Path = spec.proj.sourceMp4Path;
    rec.tempCamMp4Path = spec.proj.camMp4Path;
    rec.width = spec.proj.sourceWidth;
    rec.height = spec.proj.sourceHeight;
    rec.fps = spec.proj.sourceFps;
    rec.durationMs = spec.proj.sourceDurationMs;
    rec.exportAsGif = spec.proj.exportAsGif;
    rec.cursorSamples = spec.proj.cursorSamples;
    rec.keyEvents = spec.proj.keyEvents;
    if (!open(hInst, ownerMsgHwnd, std::move(rec), s, std::move(cb))) return false;

    // open() 已按录制侧默认参数初始化 proj_，这里把项目里保存的剪辑态覆盖回去
    EditSnapshot snap = captureSnapshot();
    snap.trimStartMs = spec.proj.trimStartMs;
    snap.trimEndMs = spec.proj.trimEndMs;
    snap.cutRanges = spec.proj.cutRanges;
    snap.crop = spec.proj.crop;
    snap.zooms = spec.proj.zooms;
    snap.speeds = spec.proj.speeds;
    snap.showClickRipples = spec.proj.showClickRipples;
    snap.showKeyOsd = spec.proj.showKeyOsd;
    snap.camOverlay = spec.proj.camOverlay;
    applySnapshot(snap, false);   // 打开项目只还原剪辑态，不把项目偏好写回全局 settings.ini
    proj_.zoomEasing = spec.proj.zoomEasing;
    proj_.zoomSmoothConnect = spec.proj.zoomSmoothConnect;
    proj_.zoomFollowSmooth = spec.proj.zoomFollowSmooth;
    proj_.zoomMotionBlur = spec.proj.zoomMotionBlur;
    // 项目源片是用户保留的稳定副本，关闭时绝不删除
    proj_.deleteSourceOnClose = false;
    proj_.deleteCamOnClose = false;
    return true;
}

void VideoEditorWindow::close() {
    tooltip_.destroy();
    stopPreviewAudio();
    exportCancel_.store(true);
    stripCancel_.store(true);
    {
        std::lock_guard<std::mutex> lk(scrubMu_);
        scrubStop_ = true;
    }
    scrubCv_.notify_all();
    if (scrubThread_.joinable()) scrubThread_.join();
    if (exportThread_.joinable()) exportThread_.join();
    if (stripThread_.joinable()) stripThread_.join();

    if (hwnd_) {
        KillTimer(hwnd_, kTimerPlay);
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }

    rt_.Reset();
    roundStroke_.Reset();
    srcBmp_.Reset();
    srcBmpW_ = 0;
    srcBmpH_ = 0;
    uploadedFrameVer_ = 0;
    camBmp_.Reset();
    camBmpW_ = 0;
    camBmpH_ = 0;
    uploadedCamVer_ = 0;
    stripBmps_.clear();
    fmtUi_.Reset();
    fmtSmall_.Reset();
    fmtBody_.Reset();
    releaseDecoder();

    {
        std::lock_guard<std::mutex> lk(frameMu_);
        curFrameBgra_.reset();
        frameVer_ = 0;
        curCamBgra_.reset();
        curCamW_ = curCamH_ = 0;
        camFrameVer_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(stripMu_);
        filmstrip_.clear();
    }

    if (proj_.deleteSourceOnClose && !proj_.sourceMp4Path.empty()) {
        DeleteFileW(proj_.sourceMp4Path.c_str());
    }
    if (proj_.deleteCamOnClose && !proj_.camMp4Path.empty()) {
        DeleteFileW(proj_.camMp4Path.c_str());
    }
    proj_ = {};
    undoStack_.clear();
    redoStack_.clear();

    if (cb_.onClosed) {
        auto fn = std::move(cb_.onClosed);
        cb_ = {};
        fn();
    }
}

bool VideoEditorWindow::initDecoder() {
    // 一次性同步校验 MP4 元数据与读取首帧（复用统一 MfVideoFrameReader，确保无歪斜且首屏立显）
    bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mfOk) return false;
    bool ok = false;
    {
        MfVideoFrameReader probe;
        if (probe.open(proj_.sourceMp4Path)) {
            if (probe.width() > 0 && probe.height() > 0) {
                proj_.sourceWidth = probe.width();
                proj_.sourceHeight = probe.height();
            }
            if (probe.durationMs() > 0) {
                proj_.sourceDurationMs = probe.durationMs();
                proj_.trimEndMs = proj_.sourceDurationMs;
            }
            auto firstFrame = std::make_shared<std::vector<uint8_t>>();
            if (probe.readFrameAt(0, *firstFrame)) {
                std::lock_guard<std::mutex> lk(frameMu_);
                curFrameBgra_ = std::move(firstFrame);
                ++frameVer_;
            }
            ok = (proj_.sourceWidth > 0 && proj_.sourceHeight > 0);
        }
        if (ok && !proj_.camMp4Path.empty()) {
            MfVideoFrameReader camProbe;
            if (camProbe.open(proj_.camMp4Path)) {
                auto firstCam = std::make_shared<std::vector<uint8_t>>();
                if (camProbe.readFrameAt(0, *firstCam)) {
                    std::lock_guard<std::mutex> lk(frameMu_);
                    curCamBgra_ = std::move(firstCam);
                    curCamW_ = camProbe.width();
                    curCamH_ = camProbe.height();
                    ++camFrameVer_;
                }
            }
        }
    }
    MFShutdown();
    return ok;
}

void VideoEditorWindow::releaseDecoder() {}

void VideoEditorWindow::requestDecodeAsync(int64_t targetSrcMs) {
    lastDecodedReqSrcMs_ = targetSrcMs;
    {
        std::lock_guard<std::mutex> lk(scrubMu_);
        scrubReqMs_ = targetSrcMs;
        scrubHasReq_ = true;
    }
    scrubCv_.notify_one();
}

void VideoEditorWindow::scrubWorkerLoop() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (mfOk) {
        MfVideoFrameReader reader;
        MfVideoFrameReader camReader;
        const bool hasCam = !proj_.camMp4Path.empty() && camReader.open(proj_.camMp4Path);
        // 预览优先走「硬解原生 NV12 + 本地转 BGRA」：1080p 实测 3.6ms/帧，而 RGB32（视频处理 MFT）
        // 要 46ms/帧，是预览掉帧的唯一瓶颈。不支持 NV12 输出的编码/机型自动回退原 RGB32 路径。
        bool nv12Preview = reader.openNv12(proj_.sourceMp4Path, true);
        bool opened = nv12Preview || reader.open(proj_.sourceMp4Path);
        if (opened) {
            int nv12FailStreak = 0;
            for (;;) {
                int64_t reqMs = 0;
                {
                    std::unique_lock<std::mutex> lk(scrubMu_);
                    scrubCv_.wait(lk, [&]() { return scrubStop_ || scrubHasReq_; });
                    if (scrubStop_) break;
                    reqMs = scrubReqMs_;
                    scrubHasReq_ = false;
                }
                auto decoded = std::make_shared<std::vector<uint8_t>>();
                bool gotMain = reader.readFrameAt(reqMs, *decoded);
                if (nv12Preview && !gotMain) {
                    // 运行期连续失败（奇异步长/无 NV12 输出）：永久回退 RGB32，绝不让预览黑屏
                    if (++nv12FailStreak >= 2) {
                        if (reader.open(proj_.sourceMp4Path)) {
                            nv12Preview = false;
                            gotMain = reader.readFrameAt(reqMs, *decoded);
                        }
                        nv12FailStreak = 0;
                    }
                } else {
                    nv12FailStreak = 0;
                }
                std::shared_ptr<std::vector<uint8_t>> decodedCam;
                int cw = 0, ch = 0;
                if (hasCam) {
                    decodedCam = std::make_shared<std::vector<uint8_t>>();
                    if (camReader.readFrameAt(reqMs, *decodedCam)) {
                        cw = camReader.width();
                        ch = camReader.height();
                    } else {
                        decodedCam.reset();
                    }
                }
                if (gotMain || decodedCam) {
                    {
                        std::lock_guard<std::mutex> lk(frameMu_);
                        if (gotMain) {
                            curFrameBgra_ = std::move(decoded);
                            ++frameVer_;
                        }
                        if (decodedCam) {
                            curCamBgra_ = std::move(decodedCam);
                            curCamW_ = cw;
                            curCamH_ = ch;
                            ++camFrameVer_;
                        }
                    }
                    if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_FRAME_READY, 0, 0);
                }
            }
        }
        MFShutdown();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
}

void VideoEditorWindow::buildFilmstripAsync() {
    stripCancel_.store(false);
    std::wstring path = proj_.sourceMp4Path;
    int64_t totalMs = proj_.sourceDurationMs;
    HWND target = hwnd_;
    stripThread_ = std::thread([this, path, totalMs, target]() {
        HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        if (mfOk) {
            MfVideoFrameReader reader;
            if (reader.open(path)) {
                constexpr int kStripCount = 16;
                const int tw = 96;
                const int th = 54;
                std::vector<ImageBuffer> thumbs;
                thumbs.reserve(kStripCount);
                std::vector<uint8_t> tmpBgra;
                const CameraViewRect fullCam = CameraViewRect::full();

                for (int i = 0; i < kStripCount && !stripCancel_.load(); ++i) {
                    int64_t tMs = (totalMs * i) / kStripCount;
                    if (reader.readFrameAt(tMs, tmpBgra)) {
                        ImageBuffer img;
                        img.width = tw;
                        img.height = th;
                        img.pixels.resize(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4);
                        renderCroppedZoomedFrameBgra(tmpBgra.data(), reader.width(), reader.height(), fullCam, img.pixels.data(), tw, th);
                        thumbs.push_back(std::move(img));
                    }
                }
                if (!stripCancel_.load() && !thumbs.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(stripMu_);
                        filmstrip_ = std::move(thumbs);
                    }
                    PostMessageW(target, WM_EDITOR_STRIP_READY, 0, 0);
                }
            }
            MFShutdown();
        }
        if (SUCCEEDED(coHr)) CoUninitialize();
    });
}

void VideoEditorWindow::rebuildTimeline() {
    segs_ = buildTimelineSegments(proj_);
    outDurationMs_ = std::max<int64_t>(1, computeOutputDurationMs(segs_));
    playSrcMs_ = std::clamp<int64_t>(playSrcMs_, 0, proj_.sourceDurationMs);
}

void VideoEditorWindow::seekSourceMs(int64_t srcMs) {
    playSrcMs_ = std::clamp<int64_t>(srcMs, 0, proj_.sourceDurationMs);
    ensurePlayheadVisible();
    audioSyncSrcMs_.store(playSrcMs_);
    audioSeekDirty_.store(true);
    requestDecodeAsync(playSrcMs_);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::startPreviewAudio() {
    stopPreviewAudio();
    if (proj_.sourceMp4Path.empty()) return;
    audioSyncSrcMs_.store(playSrcMs_);
    float initSpeed = 1.0f;
    for (const auto& s : segs_) {
        if (playSrcMs_ >= s.srcStartMs && playSrcMs_ <= s.srcEndMs) { initSpeed = s.speed; break; }
    }
    audioPlaySpeed_.store(initSpeed);
    audioSeekDirty_.store(true);
    audioPlayStop_.store(false);
    audioPlayThread_ = std::thread(&VideoEditorWindow::audioPlayLoop, this, proj_.sourceMp4Path);
}

void VideoEditorWindow::stopPreviewAudio() {
    audioPlayStop_.store(true);
    if (audioPlayThread_.joinable()) audioPlayThread_.join();
}

void VideoEditorWindow::audioPlayLoop(std::wstring mp4Path) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (mfOk) {
        MfAudioStreamReader audioReader;
        if (audioReader.open(mp4Path)) {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           IID_PPV_ARGS(enumerator.GetAddressOf()))) && enumerator) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf())) && dev) {
                    ComPtr<IAudioClient> client;
                    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                reinterpret_cast<void**>(client.GetAddressOf()))) && client) {
                        WAVEFORMATEX* mixFmt = nullptr;
                        if (SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt) {
                            REFERENCE_TIME dur = 1000000; // 100ms 缓冲避免破音
                            if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, dur, 0, mixFmt, nullptr))) {
                                UINT32 bufFrames = 0;
                                client->GetBufferSize(&bufFrames);
                                ComPtr<IAudioRenderClient> render;
                                if (bufFrames > 0 && SUCCEEDED(client->GetService(IID_PPV_ARGS(render.GetAddressOf()))) && render) {
                                    bool isFloat = (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
                                    if (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                                        auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFmt);
                                        isFloat = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                                    }
                                    const int dstRate = static_cast<int>(mixFmt->nSamplesPerSec);
                                    const int dstCh = std::max<int>(1, mixFmt->nChannels);
                                    const int dstBits = mixFmt->wBitsPerSample;
                                    const int bytesPerSample = std::max(1, dstBits / 8);

                                    // 恒定小容量滑动 FIFO（约 ~85ms 块拉取），彻底摆脱全量 PCM 内存占用与 900s 截断
                                    std::vector<float> fifo;
                                    std::vector<float> pullTmp(4096 * 2);
                                    double fifoPos = 0.0;

                                    audioReader.seekToMs(audioSyncSrcMs_.load());
                                    audioSeekDirty_.store(false);
                                    client->Start();

                                    while (!audioPlayStop_.load()) {
                                        if (audioSeekDirty_.exchange(false)) {
                                            audioReader.seekToMs(audioSyncSrcMs_.load());
                                            fifo.clear();
                                            fifoPos = 0.0;
                                        }
                                        UINT32 padFrames = 0;
                                        if (FAILED(client->GetCurrentPadding(&padFrames))) break;
                                        UINT32 avail = (bufFrames > padFrames) ? (bufFrames - padFrames) : 0;
                                        if (avail < 256) {
                                            Sleep(6);
                                            continue;
                                        }
                                        UINT32 toWrite = std::min<UINT32>(avail, static_cast<UINT32>(dstRate / 40)); // ~25ms 块
                                        const float spd = std::clamp(audioPlaySpeed_.load(), 0.25f, 4.0f);
                                        const double step = (static_cast<double>(kExportAudioRate) / static_cast<double>(std::max(1, dstRate))) * static_cast<double>(spd);
                                        const size_t needSrcF = static_cast<size_t>(std::ceil(static_cast<double>(toWrite) * step)) + 4;

                                        // 定期压缩已消费前缀并按需补充流式音频
                                        size_t consumedF = static_cast<size_t>(std::max(0.0, std::floor(fifoPos)));
                                        if (consumedF >= 2048) {
                                            size_t curF = fifo.size() / 2;
                                            size_t rem = (curF > consumedF) ? (curF - consumedF) : 0;
                                            if (rem > 0) std::memmove(fifo.data(), fifo.data() + consumedF * 2, rem * 2 * sizeof(float));
                                            fifo.resize(rem * 2);
                                            fifoPos -= static_cast<double>(consumedF);
                                        }
                                        while ((fifo.size() / 2) < static_cast<size_t>(std::max(0.0, fifoPos)) + needSrcF) {
                                            size_t got = audioReader.readFrames(pullTmp.data(), 4096);
                                            if (got == 0) break;
                                            const size_t oldSz = fifo.size();
                                            fifo.resize(oldSz + got * 2);
                                            std::memcpy(fifo.data() + oldSz, pullTmp.data(), got * 2 * sizeof(float));
                                        }

                                        BYTE* dst = nullptr;
                                        if (FAILED(render->GetBuffer(toWrite, &dst)) || !dst) {
                                            Sleep(6);
                                            continue;
                                        }

                                        const size_t totalF = fifo.size() / 2;
                                        for (UINT32 f = 0; f < toWrite; ++f) {
                                            float l = 0.0f, r = 0.0f;
                                            if (totalF > 0 && fifoPos >= 0.0 && fifoPos < static_cast<double>(totalF)) {
                                                size_t i0 = std::min(totalF - 1, static_cast<size_t>(fifoPos));
                                                size_t i1 = std::min(totalF - 1, i0 + 1);
                                                float frac = static_cast<float>(fifoPos - static_cast<double>(i0));
                                                l = fifo[i0 * 2 + 0] * (1.0f - frac) + fifo[i1 * 2 + 0] * frac;
                                                r = fifo[i0 * 2 + 1] * (1.0f - frac) + fifo[i1 * 2 + 1] * frac;
                                            }
                                            fifoPos += step;
                                            l = std::clamp(l, -1.0f, 1.0f);
                                            r = std::clamp(r, -1.0f, 1.0f);
                                            for (int c = 0; c < dstCh; ++c) {
                                                float v = (c == 0) ? l : (c == 1 ? r : 0.0f);
                                                BYTE* p = dst + (static_cast<size_t>(f) * static_cast<size_t>(dstCh) + static_cast<size_t>(c)) * static_cast<size_t>(bytesPerSample);
                                                if (isFloat && dstBits == 32) {
                                                    std::memcpy(p, &v, 4);
                                                } else if (dstBits == 16) {
                                                    int16_t s16 = static_cast<int16_t>(std::clamp(std::lround(v * 32767.0f), -32768L, 32767L));
                                                    std::memcpy(p, &s16, 2);
                                                } else if (!isFloat && dstBits == 32) {
                                                    int32_t s32 = static_cast<int32_t>(std::clamp(std::llround(static_cast<double>(v) * 2147483647.0), -2147483648LL, 2147483647LL));
                                                    std::memcpy(p, &s32, 4);
                                                } else if (dstBits == 24) {
                                                    int32_t s24 = static_cast<int32_t>(std::clamp(std::lround(v * 8388607.0f), -8388608L, 8388607L));
                                                    p[0] = static_cast<BYTE>(s24 & 0xFF);
                                                    p[1] = static_cast<BYTE>((s24 >> 8) & 0xFF);
                                                    p[2] = static_cast<BYTE>((s24 >> 16) & 0xFF);
                                                }
                                            }
                                        }
                                        render->ReleaseBuffer(toWrite, 0);
                                    }
                                    client->Stop();
                                }
                            }
                            CoTaskMemFree(mixFmt);
                        }
                    }
                }
            }
            audioReader.close();
        }
        MFShutdown();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
}

void VideoEditorWindow::togglePlay() {
    if (exporting_.load()) return;
    playing_ = !playing_;
    if (playing_) {
        zoomPopoverOpen_ = false;
        overlayPopoverOpen_ = false;
        if (!segs_.empty()) {
            const int64_t lastEnd = segs_.back().srcEndMs;
            if (playSrcMs_ >= lastEnd - 40 || playSrcMs_ < segs_.front().srcStartMs) {
                playSrcMs_ = segs_.front().srcStartMs;
                requestDecodeAsync(playSrcMs_);
            }
        }
        lastPlayTickMs_ = GetTickCount64();
        startPreviewAudio();
        // 16ms (~60Hz) 驱动 GPU 硬件运镜动画，丝滑无卡顿
        SetTimer(hwnd_, kTimerPlay, 16, nullptr);
    } else {
        KillTimer(hwnd_, kTimerPlay);
        stopPreviewAudio();
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::stepPlayback() {
    if (!playing_ || segs_.empty()) {
        playing_ = false;
        stopPreviewAudio();
        if (hwnd_) KillTimer(hwnd_, kTimerPlay);
        return;
    }

    ULONGLONG now = GetTickCount64();
    int64_t dt = static_cast<int64_t>(std::min<ULONGLONG>(80, now - lastPlayTickMs_));
    lastPlayTickMs_ = now;
    if (dt <= 0) return;

    int segIdx = -1;
    bool jumped = false;
    for (int i = 0; i < static_cast<int>(segs_.size()); ++i) {
        if (playSrcMs_ >= segs_[static_cast<size_t>(i)].srcStartMs && playSrcMs_ < segs_[static_cast<size_t>(i)].srcEndMs) {
            segIdx = i;
            break;
        }
        if (playSrcMs_ < segs_[static_cast<size_t>(i)].srcStartMs) {
            playSrcMs_ = segs_[static_cast<size_t>(i)].srcStartMs;
            segIdx = i;
            jumped = true;
            break;
        }
    }

    if (segIdx < 0) {
        playSrcMs_ = segs_.back().srcEndMs;
        playing_ = false;
        KillTimer(hwnd_, kTimerPlay);
        stopPreviewAudio();
        requestDecodeAsync(playSrcMs_);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    const auto& seg = segs_[static_cast<size_t>(segIdx)];
    int64_t advanceSrc = std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(dt) * static_cast<double>(seg.speed))));
    playSrcMs_ += advanceSrc;
    float activeSpd = seg.speed;

    if (playSrcMs_ >= seg.srcEndMs) {
        if (segIdx + 1 < static_cast<int>(segs_.size())) {
            playSrcMs_ = segs_[static_cast<size_t>(segIdx + 1)].srcStartMs;
            activeSpd = segs_[static_cast<size_t>(segIdx + 1)].speed;
            jumped = true;
        } else {
            playSrcMs_ = seg.srcEndMs;
            playing_ = false;
            KillTimer(hwnd_, kTimerPlay);
            stopPreviewAudio();
        }
    }

    audioPlaySpeed_.store(activeSpd);
    ensurePlayheadVisible();
    if (jumped) {
        audioSyncSrcMs_.store(playSrcMs_);
        audioSeekDirty_.store(true);
    }

    // 解码步长按「实时帧率」算 = 源帧率 × 倍速。否则 2 倍速时每 tick 源时间前进 2 帧，
    // 而门槛仍是单帧间隔 → 隔一次才请求一次 → 预览跳帧（变速卡顿的真因）。
    const double effFps = static_cast<double>(std::clamp(proj_.sourceFps, 24, 60)) *
                          std::max(0.1, static_cast<double>(activeSpd));
    const int64_t decodeStepMs = std::max<int64_t>(8, static_cast<int64_t>(1000.0 / effFps));
    if (lastDecodedReqSrcMs_ < 0 || std::llabs(playSrcMs_ - lastDecodedReqSrcMs_) >= decodeStepMs || !playing_) {
        requestDecodeAsync(playSrcMs_);
    }
    // tick 是否必须整窗重绘：有运镜/点击波纹/按键标签/运动模糊时，画面区每 tick 都在变，必须重绘；
    // 纯录制回放时画面区只在帧就绪时变，tick 重绘是重复劳动（播放头随之由帧就绪驱动更新）。
    const bool liveOverlay = !proj_.zooms.empty() || proj_.showClickRipples ||
                             proj_.showKeyOsd || proj_.zoomMotionBlur > 0.001f;
    if (hwnd_ && (liveOverlay || jumped)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::persistZoomPrefs() {
    settings_.zoomEasing = static_cast<int>(proj_.zoomEasing);
    settings_.zoomSmoothConnect = proj_.zoomSmoothConnect;
    settings_.zoomFollowSmooth = std::clamp(static_cast<int>(std::lround(proj_.zoomFollowSmooth * 100.0f)), 0, 100);
    settings_.zoomMotionBlur = std::clamp(static_cast<int>(std::lround(proj_.zoomMotionBlur * 100.0f)), 0, 100);
}

void VideoEditorWindow::persistOverlayPrefs() {
    settings_.editorClickRipples = proj_.showClickRipples;
    settings_.editorKeyOsd = proj_.showKeyOsd;
    settings_.recCamMirror = proj_.camOverlay.mirror;
    settings_.recCamPos = std::clamp(proj_.camOverlay.position, 0, 7);
    settings_.recCamSizePct = std::clamp(static_cast<int>(std::lround(proj_.camOverlay.sizeRatio * 100.0f)), 12, 36);
    settings_.recCamAutoAvoid = proj_.camOverlay.autoShrinkOnZoom;
}

VideoEditorWindow::EditSnapshot VideoEditorWindow::captureSnapshot() const {
    EditSnapshot s;
    s.trimStartMs = proj_.trimStartMs;
    s.trimEndMs = proj_.trimEndMs;
    s.cutRanges = proj_.cutRanges;
    s.crop = proj_.crop;
    s.zooms = proj_.zooms;
    s.speeds = proj_.speeds;
    s.showClickRipples = proj_.showClickRipples;
    s.showKeyOsd = proj_.showKeyOsd;
    s.camOverlay = proj_.camOverlay;
    return s;
}

bool VideoEditorWindow::snapshotsEqual(const EditSnapshot& a, const EditSnapshot& b) const {
    if (a.trimStartMs != b.trimStartMs || a.trimEndMs != b.trimEndMs) return false;
    if (a.showClickRipples != b.showClickRipples || a.showKeyOsd != b.showKeyOsd) return false;
    if (std::fabs(a.crop.left - b.crop.left) > 1e-4f || std::fabs(a.crop.top - b.crop.top) > 1e-4f ||
        std::fabs(a.crop.right - b.crop.right) > 1e-4f || std::fabs(a.crop.bottom - b.crop.bottom) > 1e-4f) return false;
    if (a.camOverlay.enabled != b.camOverlay.enabled || a.camOverlay.position != b.camOverlay.position ||
        a.camOverlay.mirror != b.camOverlay.mirror || a.camOverlay.autoShrinkOnZoom != b.camOverlay.autoShrinkOnZoom ||
        std::fabs(a.camOverlay.sizeRatio - b.camOverlay.sizeRatio) > 1e-3f) return false;
    if (a.cutRanges.size() != b.cutRanges.size() || a.zooms.size() != b.zooms.size() || a.speeds.size() != b.speeds.size()) return false;
    for (size_t i = 0; i < a.cutRanges.size(); ++i) {
        if (a.cutRanges[i].startMs != b.cutRanges[i].startMs || a.cutRanges[i].endMs != b.cutRanges[i].endMs) return false;
    }
    for (size_t i = 0; i < a.zooms.size(); ++i) {
        const auto& x = a.zooms[i]; const auto& y = b.zooms[i];
        if (x.startMs != y.startMs || x.endMs != y.endMs || x.followCursor != y.followCursor ||
            std::fabs(x.scale - y.scale) > 1e-3f || std::fabs(x.focusX - y.focusX) > 1e-3f || std::fabs(x.focusY - y.focusY) > 1e-3f) return false;
    }
    for (size_t i = 0; i < a.speeds.size(); ++i) {
        if (a.speeds[i].startMs != b.speeds[i].startMs || a.speeds[i].endMs != b.speeds[i].endMs ||
            std::fabs(a.speeds[i].speed - b.speeds[i].speed) > 1e-3f) return false;
    }
    return true;
}

void VideoEditorWindow::applySnapshot(const EditSnapshot& s, bool persist) {
    proj_.trimStartMs = s.trimStartMs;
    proj_.trimEndMs = s.trimEndMs;
    proj_.cutRanges = s.cutRanges;
    proj_.crop = s.crop;
    proj_.zooms = s.zooms;
    proj_.speeds = s.speeds;
    proj_.showClickRipples = s.showClickRipples;
    proj_.showKeyOsd = s.showKeyOsd;
    proj_.camOverlay = s.camOverlay;
    selTrack_ = TrackNone;
    selIdx_ = -1;
    zoomPopoverOpen_ = false;
    rebuildTimeline();
    if (persist) persistOverlayPrefs();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::pushUndoSnapshot() {
    auto cur = captureSnapshot();
    if (!undoStack_.empty() && snapshotsEqual(undoStack_.back(), cur)) return;
    undoStack_.push_back(std::move(cur));
    if (undoStack_.size() > 50) undoStack_.erase(undoStack_.begin());
    redoStack_.clear();
}

void VideoEditorWindow::undoEdit() {
    if (exporting_.load() || undoStack_.empty()) return;
    redoStack_.push_back(captureSnapshot());
    if (redoStack_.size() > 50) redoStack_.erase(redoStack_.begin());
    auto prev = std::move(undoStack_.back());
    undoStack_.pop_back();
    applySnapshot(prev);
    showToast(tr(StrId::EditorUndone), 1200);
}

void VideoEditorWindow::redoEdit() {
    if (exporting_.load() || redoStack_.empty()) return;
    undoStack_.push_back(captureSnapshot());
    if (undoStack_.size() > 50) undoStack_.erase(undoStack_.begin());
    auto next = std::move(redoStack_.back());
    redoStack_.pop_back();
    applySnapshot(next);
    showToast(tr(StrId::EditorRedone), 1200);
}

void VideoEditorWindow::showToast(const std::wstring& msg, ULONGLONG durationMs) {
    toastText_ = msg;
    toastUntil_ = GetTickCount64() + durationMs;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::addZoomAtPlayhead() {
    std::vector<TimeRange> existing;
    existing.reserve(proj_.zooms.size());
    for (const auto& ez : proj_.zooms) existing.push_back({ ez.startMs, ez.endMs });

    const int64_t desiredDur = std::min<int64_t>(2200, std::max<int64_t>(800, proj_.sourceDurationMs / 4));
    int64_t s = 0, e = 0;
    if (!computeNonOverlappingInsertRange(existing, playSrcMs_, desiredDur, 300,
                                          proj_.trimStartMs, proj_.trimEndMs, s, e)) {
        showToast(tr(StrId::EditorOverlapHint), 2200);
        return;
    }

    pushUndoSnapshot();
    ZoomRegion z;
    z.startMs = s;
    z.endMs = e;
    z.scale = 1.8f;
    float cx = (proj_.crop.left + proj_.crop.right) * 0.5f;
    float cy = (proj_.crop.top + proj_.crop.bottom) * 0.5f;
    sampleSmoothedCursorAt(proj_, playSrcMs_, cx, cy, proj_.zoomFollowSmooth);
    z.focusX = cx;
    z.focusY = cy;
    z.isSuggestion = false;
    z.followCursor = !proj_.cursorSamples.empty();
    z.motionBlur = proj_.zoomMotionBlur; // 新建运镜默认沿用项目级默认模糊，之后各自独立可调
    z.easing = proj_.zoomEasing;         // 缓动曲线 / 跟随平滑同样沿用项目默认，之后各自独立
    z.followSmooth = proj_.zoomFollowSmooth;
    proj_.zooms.push_back(z);
    std::sort(proj_.zooms.begin(), proj_.zooms.end(), [](const ZoomRegion& a, const ZoomRegion& b) { return a.startMs < b.startMs; });
    int newIdx = -1;
    for (int i = 0; i < static_cast<int>(proj_.zooms.size()); ++i) {
        if (proj_.zooms[static_cast<size_t>(i)].startMs == s && proj_.zooms[static_cast<size_t>(i)].endMs == e) {
            newIdx = i;
            break;
        }
    }
    selTrack_ = TrackZoom;
    selIdx_ = newIdx;
    cropMode_ = false;
    if (playing_) togglePlay(); // 添加运镜后暂停以直接展示可视化紫色放大选区框
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::applyAutoZoomSuggestions() {
    auto sugg = generateAutoZoomSuggestions(proj_);
    if (sugg.empty()) {
        showToast(tr(StrId::EditorNoAutoZoom), 2400);
        return;
    }

    // 严格保证自动运镜也不与用户已有运镜块发生重叠
    std::vector<ZoomRegion> toAdd;
    for (auto& z : sugg) {
        bool overlaps = false;
        for (const auto& ex : proj_.zooms) {
            if (z.startMs < ex.endMs && z.endMs > ex.startMs) {
                overlaps = true;
                break;
            }
        }
        if (!overlaps) toAdd.push_back(z);
    }
    if (toAdd.empty()) {
        showToast(tr(StrId::EditorOverlapHint), 2200);
        return;
    }
    pushUndoSnapshot();
    int lastAddedStart = static_cast<int>(toAdd.back().startMs);
    for (auto& z : toAdd) proj_.zooms.push_back(z);

    std::sort(proj_.zooms.begin(), proj_.zooms.end(), [](const ZoomRegion& a, const ZoomRegion& b) { return a.startMs < b.startMs; });
    selTrack_ = TrackZoom;
    selIdx_ = static_cast<int>(proj_.zooms.size()) - 1;
    for (int i = 0; i < static_cast<int>(proj_.zooms.size()); ++i) {
        if (proj_.zooms[static_cast<size_t>(i)].startMs == lastAddedStart) { selIdx_ = i; break; }
    }
    cropMode_ = false;
    if (playing_) togglePlay();
    if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
        const auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
        if (playSrcMs_ < z.startMs || playSrcMs_ > z.endMs) {
            seekSourceMs((z.startMs + z.endMs) / 2);
        }
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::addSpeedAtPlayhead(float speed) {
    std::vector<TimeRange> existing;
    existing.reserve(proj_.speeds.size());
    for (const auto& es : proj_.speeds) existing.push_back({ es.startMs, es.endMs });

    const int64_t desiredDur = std::min<int64_t>(2500, std::max<int64_t>(800, proj_.sourceDurationMs / 4));
    int64_t s = 0, e = 0;
    if (!computeNonOverlappingInsertRange(existing, playSrcMs_, desiredDur, 300,
                                          proj_.trimStartMs, proj_.trimEndMs, s, e)) {
        showToast(tr(StrId::EditorOverlapHint), 2200);
        return;
    }

    pushUndoSnapshot();
    SpeedRegion sp;
    sp.startMs = s;
    sp.endMs = e;
    sp.speed = speed;
    proj_.speeds.push_back(sp);
    std::sort(proj_.speeds.begin(), proj_.speeds.end(), [](const SpeedRegion& a, const SpeedRegion& b) { return a.startMs < b.startMs; });
    int newIdx = -1;
    for (int i = 0; i < static_cast<int>(proj_.speeds.size()); ++i) {
        if (proj_.speeds[static_cast<size_t>(i)].startMs == s && proj_.speeds[static_cast<size_t>(i)].endMs == e) {
            newIdx = i;
            break;
        }
    }
    selTrack_ = TrackSpeed;
    selIdx_ = newIdx;
    zoomPopoverOpen_ = false;
    rebuildTimeline();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::addCutAtPlayhead() {
    const int64_t span = std::max<int64_t>(0, proj_.trimEndMs - proj_.trimStartMs);
    if (span < 450) return;
    const int64_t margin = std::min<int64_t>(220, span / 8);
    const int64_t desiredDur = std::min<int64_t>(1500, std::max<int64_t>(400, span / 4));

    int64_t s = 0, e = 0;
    if (!computeNonOverlappingInsertRange(proj_.cutRanges, playSrcMs_, desiredDur, 200,
                                          proj_.trimStartMs + margin, proj_.trimEndMs - margin, s, e)) {
        showToast(tr(StrId::EditorOverlapHint), 2200);
        return;
    }

    pushUndoSnapshot();
    proj_.cutRanges.push_back({ s, e });
    std::sort(proj_.cutRanges.begin(), proj_.cutRanges.end(), [](const TimeRange& a, const TimeRange& b) { return a.startMs < b.startMs; });
    int newIdx = -1;
    for (int i = 0; i < static_cast<int>(proj_.cutRanges.size()); ++i) {
        if (proj_.cutRanges[static_cast<size_t>(i)].startMs == s && proj_.cutRanges[static_cast<size_t>(i)].endMs == e) {
            newIdx = i;
            break;
        }
    }
    selTrack_ = TrackCut;
    selIdx_ = newIdx;
    zoomPopoverOpen_ = false;
    rebuildTimeline();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::deleteSelectedItem() {
    if (selIdx_ < 0) return;
    pushUndoSnapshot();
    if (selTrack_ == TrackCut && selIdx_ < static_cast<int>(proj_.cutRanges.size())) {
        proj_.cutRanges.erase(proj_.cutRanges.begin() + selIdx_);
        rebuildTimeline();
    } else if (selTrack_ == TrackZoom && selIdx_ < static_cast<int>(proj_.zooms.size())) {
        proj_.zooms.erase(proj_.zooms.begin() + selIdx_);
        zoomPopoverOpen_ = false;
    } else if (selTrack_ == TrackSpeed && selIdx_ < static_cast<int>(proj_.speeds.size())) {
        proj_.speeds.erase(proj_.speeds.begin() + selIdx_);
        rebuildTimeline();
    }
    selTrack_ = TrackNone;
    selIdx_ = -1;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// ==================== 极速后台导出引擎（无剪辑零重编码秒保存 + 有剪辑快路径） ====================

void VideoEditorWindow::startExport(bool pickSavePath, bool copyToClipboard) {
    if (exporting_.load()) return;
    if (playing_) togglePlay();
    tooltip_.hide();

    const bool asGif = proj_.exportAsGif;
    std::wstring dstPath = buildDefaultExportPath(settings_.recSaveDir, asGif);
    if (pickSavePath) {
        wchar_t buf[MAX_PATH * 2]{};
        lstrcpynW(buf, dstPath.c_str(), ARRAYSIZE(buf));
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = asGif ? L"GIF Image (*.gif)\0*.gif\0" : L"MP4 Video (*.mp4)\0*.mp4\0";
        ofn.lpstrDefExt = asGif ? L"gif" : L"mp4";
        ofn.lpstrFile = buf;
        ofn.nMaxFile = ARRAYSIZE(buf);
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (!GetSaveFileNameW(&ofn)) return;
        dstPath = buf;
    }

    exporting_.store(true);
    exportCancel_.store(false);
    exportPct_.store(0);
    exportIsGif_ = asGif;
    hoverExportCancel_ = false;
    if (exportThread_.joinable()) exportThread_.join();
    // 在 UI 线程先完成项目与设置深拷贝快照，按值传给导出线程，彻底消除数据竞争
    VideoEditProject snap = proj_;
    AppSettings settingsSnap = settings_;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    exportThread_ = std::thread(&VideoEditorWindow::exportWorker, this, std::move(snap), std::move(settingsSnap), dstPath, asGif, copyToClipboard);
}

void VideoEditorWindow::exportWorker(VideoEditProject snap, AppSettings settingsSnap, std::wstring dstPath, bool asGif, bool copyToClipboard) {
    auto* payload = new ExportDonePayload();
    payload->dstPath = dstPath;

    // 0) 目标目录写权限前置探测（安装到 Program Files 等只读目录时立刻给出明确诊断）
    if (!testParentDirWritable(dstPath)) {
        wchar_t msg[1024]{};
        swprintf_s(msg, tr(StrId::EditorErrDirReadOnlyFmt), dstPath.c_str());
        payload->error = msg;
        payload->copied = copyToClipboard;
        exporting_.store(false);
        if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
        if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) delete payload;
        return;
    }

    // 快路径 1（复刻 SnowAir / Snow Shot 秒保存）：无剪辑修改且 MP4 原尺寸时，直接零重编码秒复制落盘（<20ms）！
    if (!asGif && isProjectUnmodifiedForFastCopy(snap, settingsSnap.recResolution)) {
        if (CopyFileW(snap.sourceMp4Path.c_str(), dstPath.c_str(), FALSE)) {
            payload->ok = true;
            exportPct_.store(100);
            payload->copied = copyToClipboard;
            exporting_.store(false);
            if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
            if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
            return;
        }
        wchar_t msg[512]{};
        swprintf_s(msg, tr(StrId::EditorErrCopyFailFmt), static_cast<unsigned long>(GetLastError()));
        payload->error = msg;
        payload->copied = copyToClipboard;
        exporting_.store(false);
        if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
        if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) delete payload;
        return;
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mfOk) {
        payload->error = tr(StrId::EditorErrMfInit);
    } else {
        auto segs = buildTimelineSegments(snap);
        const int64_t totalOutMs = computeOutputDurationMs(segs);

        snap.crop.clampValid();
        int cropW = std::max(32, static_cast<int>(std::lround((snap.crop.right - snap.crop.left) * snap.sourceWidth)));
        int cropH = std::max(32, static_cast<int>(std::lround((snap.crop.bottom - snap.crop.top) * snap.sourceHeight)));
        int outW = cropW, outH = cropH;
        int maxH = 0;
        if (asGif) {
            if (settingsSnap.gifResolution == 1) maxH = 720;
            else if (settingsSnap.gifResolution == 2) maxH = 480;
        } else {
            if (settingsSnap.recResolution == 1) maxH = 1080;
            else if (settingsSnap.recResolution == 2) maxH = 720;
        }
        if (maxH > 0 && outH > maxH) {
            double sc = static_cast<double>(maxH) / static_cast<double>(outH);
            outW = static_cast<int>(std::lround(outW * sc));
            outH = maxH;
        }
        outW = std::max(64, outW & ~1);
        outH = std::max(64, outH & ~1);

        const int outFps = asGif ? std::clamp(settingsSnap.gifFps, 10, 20) : std::clamp(snap.sourceFps, 24, 120);
        const int totalFrames = std::max(1, static_cast<int>((totalOutMs * outFps) / 1000LL));

        const std::wstring partPath = [&]() {
            size_t dot = dstPath.find_last_of(L'.');
            std::wstring ext = (dot != std::wstring::npos) ? dstPath.substr(dot) : (asGif ? L".gif" : L".mp4");
            std::wstring stem = (dot != std::wstring::npos) ? dstPath.substr(0, dot) : dstPath;
            return stem + L".ygpart" + ext;
        }();
        DeleteFileW(partPath.c_str());

        // C1 秒出快路径：仅"裁剪头尾 / 删除中间段"（无画面裁剪、无运镜、无变速、无摄像头画中画、
        // 无点击波纹/按键 OSD、输出尺寸 == 源尺寸）时，直接把源文件的 H.264 + AAC 压缩样本
        // 重封装到新 MP4，一次解码/编码都不做。段起点对齐到最近关键帧（实测录制端 GOP 约 0.5~1 秒），
        // 段尾精确不越界；任何不满足条件或中途失败都会自动回退到下面的逐帧重编码路径。
        if (!asGif && outW == snap.sourceWidth && outH == snap.sourceHeight) {
            int lastRemuxPct = -1;
            const bool remuxOk = tryRemuxTrimOnly(
                snap, snap.sourceMp4Path, partPath, exportCancel_,
                [&](int pct) {
                    if (pct == lastRemuxPct) return;
                    lastRemuxPct = pct;
                    exportPct_.store(pct);
                    if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_EXPORT_PROG, static_cast<WPARAM>(pct), 0);
                });
            if (remuxOk) {
                if (MoveFileExW(partPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                    payload->ok = true;
                    exportPct_.store(100);
                } else {
                    payload->error = tr(StrId::EditorErrMp4Save);
                    DeleteFileW(partPath.c_str());
                }
                payload->copied = copyToClipboard;
                exporting_.store(false);
                if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
                if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
                return;
            }
            DeleteFileW(partPath.c_str()); // 直拷不可用：清掉半成品，继续逐帧重编码
            // 若用户此时已点「取消」，就别再往重编码路径里钻了，立刻回报取消（保证点取消即回剪辑界面）
            if (exportCancel_.load()) {
                payload->cancelled = true;
                payload->copied = copyToClipboard;
                exporting_.store(false);
                if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
                if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
                return;
            }
        }

        // 先用项目元数据判定"整片是否完全无需像素合成"，再决定解码器输出格式：
        // 纯透传导出（无裁切 / 无运镜 / 无摄像头 / 无点击波纹 / 无按键 OSD / 输出尺寸 == 源尺寸）
        // 直接让解码器吐原生 NV12，省掉每帧 NV12->RGB32 再 RGB32->NV12 两次全画面转换。
        // 实测：读帧 35ms/帧 -> 3ms/帧，整体导出 0.9x 实时 -> 5x 实时。
        const bool hasCamStream = snap.camOverlay.enabled && !snap.camMp4Path.empty();
        const bool nv12Candidate =
            !asGif && snap.crop.isFull() && snap.zooms.empty() && !hasCamStream &&
            !snap.showClickRipples && !snap.showKeyOsd &&
            snap.sourceWidth == outW && snap.sourceHeight == outH;

        // gpuComp 声明在 reader / camReader 之前，确保析构时先释放共享 IMFDXGIDeviceManager 的解码器再释放 D3D 设备
        GpuFrameCompositor gpuComp;
        bool useGpuComp = false;
        bool gpuCompInitTried = false;
        bool useGpuVideoPipe = false;
        if (!asGif && !nv12Candidate) {
            gpuCompInitTried = true;
            useGpuComp = gpuComp.init(outW, outH);
        }

        MfVideoFrameReader reader;
        bool nv12Input = nv12Candidate && reader.openNv12(snap.sourceMp4Path, true);
        if (nv12Input && (reader.width() != outW || reader.height() != outH)) {
            nv12Input = false; // 原生尺寸与输出尺寸不一致（极少见）：整体回退 BGRA 路径
            reader.close();
        }
        if (!reader.isOpen() && useGpuComp && gpuComp.isGpuVideoPipeReady()) {
            if (reader.openGpuNv12(snap.sourceMp4Path, gpuComp.dxgiDeviceManager())) {
                useGpuVideoPipe = true;
            }
        }
        if (!reader.isOpen()) {
            nv12Input = false;
            useGpuVideoPipe = false;
            if (!reader.open(snap.sourceMp4Path, true)) {
                payload->error = tr(StrId::EditorErrOpenSrc);
            }
        }
        bool anyFinalizeStalled = false;
        if (payload->error.empty()) {
            MfVideoFrameReader camReader;
            bool hasCamOverlay = false;
            if (snap.camOverlay.enabled && !snap.camMp4Path.empty()) {
                if (useGpuVideoPipe) {
                    if (camReader.openGpuNv12(snap.camMp4Path, gpuComp.dxgiDeviceManager())) {
                        hasCamOverlay = true;
                    } else {
                        // 摄像头流不支持 GPU NV12 时整体平滑回退 BGRA 路径，保证双路一致
                        useGpuVideoPipe = false;
                        reader.close();
                        if (!reader.open(snap.sourceMp4Path, true)) {
                            payload->error = tr(StrId::EditorErrOpenSrc);
                        } else {
                            hasCamOverlay = camReader.open(snap.camMp4Path, true);
                        }
                    }
                } else {
                    hasCamOverlay = camReader.open(snap.camMp4Path, true);
                }
            }
            if (payload->error.empty()) {

            const int srcW = reader.width();
            const int srcH = reader.height();
            std::vector<uint8_t> fallbackBlack(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4, 0);
            std::vector<uint8_t> outFrame(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4, 0);

            const bool sameSizeFullCrop = (srcW == outW && srcH == outH && snap.crop.isFull());
            const bool hasOverlayEffects = hasCamOverlay || snap.showClickRipples || snap.showKeyOsd;
            const bool canAlwaysBypass = (sameSizeFullCrop && snap.zooms.empty() && !hasOverlayEffects);

            // 只有"整片都不需要任何像素合成"时才允许 NV12 直读，保证全片色彩路径一致
            bool useNv12Input = nv12Input && canAlwaysBypass;

            // 预提取有序点击与按键时间戳小数组（导出循环前一次性提取，每帧 O(log K) 二分判定，杜绝长录屏 60000 条全量线性扫描！）
            std::vector<int64_t> clickTimesMs;
            if (snap.showClickRipples) {
                for (const auto& c : snap.cursorSamples) {
                    if (c.eventType != CursorEventType::Move) clickTimesMs.push_back(c.timeMs);
                }
                std::sort(clickTimesMs.begin(), clickTimesMs.end());
            }
            std::vector<int64_t> keyTimesMs;
            if (snap.showKeyOsd) {
                keyTimesMs.reserve(snap.keyEvents.size());
                for (const auto& k : snap.keyEvents) keyTimesMs.push_back(k.timeMs);
                std::sort(keyTimesMs.begin(), keyTimesMs.end());
            }

            // 检查当前源时刻是否确实存在正在绘制的点击波纹或按键 OSD（仅动态叠加有效期间才需要渲染）
            auto hasActiveDynamicOverlayAt = [&](int64_t ms) -> bool {
                if (!clickTimesMs.empty()) {
                    auto it = std::lower_bound(clickTimesMs.begin(), clickTimesMs.end(), ms - 650);
                    if (it != clickTimesMs.end() && *it <= ms) return true;
                }
                if (!keyTimesMs.empty()) {
                    auto it = std::lower_bound(keyTimesMs.begin(), keyTimesMs.end(), ms - 1650);
                    if (it != keyTimesMs.end() && *it <= ms) return true;
                }
                return false;
            };

            auto isSameCamView = [](const CameraViewRect& a, const CameraViewRect& b) -> bool {
                return std::fabs(a.scale - b.scale) < 0.0005f &&
                       std::fabs(a.srcLeft - b.srcLeft) < 0.0005f &&
                       std::fabs(a.srcTop - b.srcTop) < 0.0005f &&
                       std::fabs(a.srcRight - b.srcRight) < 0.0005f &&
                       std::fabs(a.srcBottom - b.srcBottom) < 0.0005f;
            };

            // 导出管线：D3D11 + Direct2D GPU 离屏合成（支持源纹理帧 ID 去重，无可用硬件设备自动透明回退 CPU 渲染）
            if (!useGpuComp && !gpuCompInitTried && !canAlwaysBypass) {
                gpuCompInitTried = true;
                useGpuComp = gpuComp.init(outW, outH);
            }

            struct ProducedFrameMeta {
                const uint8_t* bgra = nullptr;
                uint64_t srcId = 0;
                uint64_t camId = 0;
                CameraViewRect cam{};
                bool hasDynamicOverlay = false;
                bool hasMotionTrail = false;
            };

            auto produceExportFrame = [&](int64_t srcMs) -> ProducedFrameMeta {
                ProducedFrameMeta meta{};
                const uint8_t* srcPtr = reader.readFrameSequential(srcMs, &meta.srcId);
                if (!srcPtr) srcPtr = fallbackBlack.data();

                meta.cam = evaluateCameraAtSourceMs(snap, srcMs);
                meta.hasDynamicOverlay = hasActiveDynamicOverlayAt(srcMs);

                // 判断是否处于运镜移动尾迹（用于防丢运动模糊，也用于静止帧 NV12 复用判据）
                bool prevZoomActive = false;
                if (!snap.zooms.empty()) {
                    const CameraViewRect prevCam = evaluateCameraAtSourceMs(snap, std::max<int64_t>(0, srcMs - 20));
                    if (!isSameCamView(meta.cam, prevCam)) {
                        prevZoomActive = true;
                        meta.hasMotionTrail = true;
                    } else if (prevCam.scale > 1.001f) {
                        prevZoomActive = true;
                    }
                }

                // 关键提速：即使视频加了多个运镜点，在 1.0x 未放大且无叠加元素的普通时间段直接零拷贝透传原帧，跳过 GPU 上传与 Staging 回读！
                const bool isStaticFullFrame =
                    sameSizeFullCrop && !hasCamOverlay && !meta.hasDynamicOverlay &&
                    meta.cam.scale <= 1.001f &&
                    meta.cam.srcLeft <= 0.001f && meta.cam.srcTop <= 0.001f &&
                    meta.cam.srcRight >= 0.999f && meta.cam.srcBottom >= 0.999f &&
                    !prevZoomActive;
                if (canAlwaysBypass || isStaticFullFrame) {
                    meta.bgra = srcPtr;
                    return meta;
                }

                const uint8_t* camPtr = nullptr;
                int cw = 0, ch = 0;
                if (hasCamOverlay) {
                    camPtr = camReader.readFrameSequential(srcMs, &meta.camId);
                    if (camPtr) {
                        cw = camReader.width();
                        ch = camReader.height();
                    }
                }
                if (useGpuComp && gpuComp.composeFrame(snap, srcPtr, srcW, srcH, srcMs, camPtr, cw, ch, outFrame, meta.srcId, meta.camId)) {
                    meta.bgra = outFrame.data();
                    return meta;
                }
                renderProjectFrameBgra(snap, srcPtr, srcW, srcH, srcMs, outFrame.data(), outW, outH);
                meta.bgra = outFrame.data();
                return meta;
            };

            if (asGif) {
                GifEncoder gif;
                if (gif.begin(partPath, outW, outH, true)) {
                    const int delayCs = std::max(2, static_cast<int>(std::lround(100.0 / outFps)));
                    bool ok = true;
                    for (int f = 0; f < totalFrames && !exportCancel_.load(); ++f) {
                        int64_t outMs = (static_cast<int64_t>(f) * 1000LL) / outFps;
                        int64_t srcMs = snap.trimStartMs;
                        mapOutputMsToSourceMs(segs, outMs, srcMs);
                        const ProducedFrameMeta fm = produceExportFrame(srcMs);
                        if (!gif.addFrameBgra(fm.bgra, delayCs)) { ok = false; break; }
                        int pct = ((f + 1) * 100) / totalFrames;
                        if (pct != exportPct_.load()) {
                            exportPct_.store(pct);
                            if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_EXPORT_PROG, static_cast<WPARAM>(pct), 0);
                        }
                    }
                    if (ok && !exportCancel_.load() && gif.finish()) {
                        if (MoveFileExW(partPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                            payload->ok = true;
                        } else {
                            payload->error = tr(StrId::EditorErrGifWrite);
                            DeleteFileW(partPath.c_str());
                        }
                    } else {
                        gif.close();
                        DeleteFileW(partPath.c_str());
                        if (exportCancel_.load()) payload->cancelled = true;
                        else payload->error = tr(StrId::EditorErrGifEncode);
                    }
                } else {
                    payload->error = tr(StrId::EditorErrGifCreate);
                }
            } else {
                // 流式探测原片是否含音频流（区分“真无音轨”与“有音轨但读取/格式协商失败”，后者明确报错绝不静默丢声）
                MfAudioStreamReader audioReader;
                HRESULT audioOpenHr = S_OK;
                const auto audioStatus = audioReader.openWithStatus(snap.sourceMp4Path, &audioOpenHr);
                if (audioStatus == MfAudioStreamReader::OpenStatus::Error) {
                    wchar_t hrBuf[32]{};
                    swprintf_s(hrBuf, L" (audio 0x%08lX)", static_cast<unsigned long>(audioOpenHr));
                    payload->error = std::wstring(tr(StrId::EditorErrOpenSrc)) + hrBuf;
                } else {
                const bool hasAnyAudio = (audioStatus == MfAudioStreamReader::OpenStatus::Ok);
                const int64_t totalOutAudioFrames = (totalOutMs * kExportAudioRate) / 1000LL;

                const LONGLONG fDur = 10000000LL / outFps;
                const size_t nv12Bytes = static_cast<size_t>(outW) * static_cast<size_t>(outH) * 3 / 2;
                const DWORD fBytes = static_cast<DWORD>(nv12Bytes);
                const double baseMbps = (static_cast<double>(outW) * outH * outFps) / (1920.0 * 1080.0 * 30.0) * 10.0;
                const UINT32 bitrate = static_cast<UINT32>(std::clamp(baseMbps * (0.25 + 0.0095 * settingsSnap.recQuality) * 1000000.0, 800000.0, 28000000.0));
                const bool willWriteAudio = (hasAnyAudio && totalOutAudioFrames > 0);
                const int videoMaxPct = willWriteAudio ? 90 : 98;

                // 分段续写：段0 就是 partPath，正常路径零额外文件、零额外开销。仅当运行期
                // WriteSample 失败才产生后续段（最稳软编），最后用压缩域拼接合成成品，前段一帧不重编码。
                const size_t partDot = dstPath.find_last_of(L'.');
                const std::wstring partExt = (partDot != std::wstring::npos) ? dstPath.substr(partDot) : L".mp4";
                const std::wstring partStem = (partDot != std::wstring::npos) ? dstPath.substr(0, partDot) : dstPath;
                auto segPath = [&](int idx) -> std::wstring {
                    return idx == 0 ? partPath : (partStem + L".ygpart.seg" + std::to_wstring(idx) + partExt);
                };
                const std::wstring joinedPath = partStem + L".ygpart.joined" + partExt;
                std::vector<std::wstring> segFiles;
                Mp4SegmentWriter segWriter;

                // 三档构造降级链（与 Mp4SegmentWriter 的档位一一对应）：硬编快档 -> 软编快档 -> 最纯净软编。
                auto openSegment = [&](int idx, EncoderTier tier) -> bool {
                    const std::wstring p = segPath(idx);
                    DeleteFileW(p.c_str());
                    SegmentConfig c;
                    c.path = p;
                    c.width = outW;
                    c.height = outH;
                    c.fps = outFps;
                    c.bitrate = bitrate;
                    c.withAudio = willWriteAudio && idx == 0;
                    c.audioRate = kExportAudioRate;
                    c.audioCh = kExportAudioCh;
                    c.audioBytesPerSec = 24000;
                    if (!segWriter.open(tier, c)) {
                        DeleteFileW(p.c_str());
                        return false;
                    }
                    return true;
                };

                bool opened = openSegment(0, settingsSnap.recEncoder == 0
                    ? EncoderTier::HardwareFast : EncoderTier::SoftwareFast);
                if (!opened) opened = openSegment(0, EncoderTier::SoftwareFast);
                if (!opened) opened = openSegment(0, EncoderTier::SoftwarePlain);

                if (exportInjectFailFrame() >= 0) segWriter.injectHardFailureAt(exportInjectFailFrame());

                if (!opened) {
                    payload->error = tr(StrId::EditorErrMp4Create);
                } else {

                    // 增量交错音频推进器：
                    // 单段导出时由编码线程每推进 500ms 视频同步写入对应 500ms 音频，让 MPEG-4 Sink 边编码边交错刷盘，
                    // 彻底消除长视频内存囤积、Finalize 失败与偶发无声；触发多段续写时 reset() 后交由 concat 一次性写入。
                    constexpr size_t kAudioWriteChunkF = 1024;
                    constexpr size_t kAudioStreamSrcChunkF = static_cast<size_t>(kExportAudioRate) * 4;
                    struct InterleavedAudioPump {
                        std::vector<float> srcChunkBuf = std::vector<float>(kAudioStreamSrcChunkF * kExportAudioCh);
                        std::vector<int16_t> pcm16 = std::vector<int16_t>(kAudioWriteChunkF * kExportAudioCh);
                        size_t segIdx = 0;
                        bool segInited = false;
                        int64_t segOutEnd = 0;
                        int64_t remainSrcF = 0;
                        bool isFirstChunkOfSeg = true;
                        bool isUnitySpeed = true;
                        size_t overlapOutTarget = 0;
                        size_t overlapSrcTarget = 0;
                        std::vector<float> prevTailSrc;
                        std::vector<float> prevTailOut;
                        std::vector<float> stretchInputBuf;
                        int64_t outWrittenFrames = 0;
                        bool audioError = false;

                        void reset() {
                            segIdx = 0;
                            segInited = false;
                            segOutEnd = 0;
                            remainSrcF = 0;
                            isFirstChunkOfSeg = true;
                            isUnitySpeed = true;
                            overlapOutTarget = 0;
                            overlapSrcTarget = 0;
                            prevTailSrc.clear();
                            prevTailOut.clear();
                            outWrittenFrames = 0;
                            audioError = false;
                        }
                    };
                    InterleavedAudioPump audioPump;
                    auto pumpAudioUpTo = [&](IMFSinkWriter* sink, DWORD as, int64_t targetOutMs, bool flushAll, bool reportPct) -> bool {
                        if (!sink || as == static_cast<DWORD>(-1) || !hasAnyAudio || totalOutAudioFrames <= 0) return true;
                        if (audioPump.audioError) return false;

                        auto writeFloatAudioFrames = [&](const float* data, size_t nFrames) -> bool {
                            for (size_t off = 0; off < nFrames && !exportCancel_.load(); off += kAudioWriteChunkF) {
                                const size_t nf = std::min(kAudioWriteChunkF, nFrames - off);
                                if (data) {
                                    for (size_t i = 0; i < nf * 2; ++i) {
                                        float v = data[off * 2 + i];
                                        audioPump.pcm16[i] = static_cast<int16_t>(std::clamp(std::lround(v * 32767.0f), -32768L, 32767L));
                                    }
                                } else {
                                    std::memset(audioPump.pcm16.data(), 0, nf * kExportAudioCh * sizeof(int16_t));
                                }
                                const DWORD bytes = static_cast<DWORD>(nf * kExportAudioCh * sizeof(int16_t));
                                ComPtr<IMFMediaBuffer> ab;
                                if (FAILED(MFCreateMemoryBuffer(bytes, ab.GetAddressOf())) || !ab) return false;
                                BYTE* dst = nullptr;
                                if (FAILED(ab->Lock(&dst, nullptr, nullptr)) || !dst) return false;
                                std::memcpy(dst, audioPump.pcm16.data(), bytes);
                                ab->Unlock();
                                ab->SetCurrentLength(bytes);
                                ComPtr<IMFSample> smp;
                                if (FAILED(MFCreateSample(smp.GetAddressOf())) || !smp) return false;
                                smp->AddBuffer(ab.Get());
                                smp->SetSampleTime((audioPump.outWrittenFrames * 10000000LL) / kExportAudioRate);
                                smp->SetSampleDuration((static_cast<LONGLONG>(nf) * 10000000LL) / kExportAudioRate);
                                if (FAILED(sink->WriteSample(as, smp.Get()))) return false;
                                audioPump.outWrittenFrames += static_cast<int64_t>(nf);

                                if (reportPct) {
                                    int pct = 90 + static_cast<int>((std::min(audioPump.outWrittenFrames, totalOutAudioFrames) * 9) / std::max<int64_t>(1, totalOutAudioFrames));
                                    if (pct != exportPct_.load()) {
                                        exportPct_.store(pct);
                                        if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_EXPORT_PROG, static_cast<WPARAM>(pct), 0);
                                    }
                                }
                            }
                            return true;
                        };

                        const int64_t targetFrames = flushAll
                            ? totalOutAudioFrames
                            : std::min(totalOutAudioFrames, (targetOutMs * kExportAudioRate) / 1000LL);

                        while (audioPump.segIdx < segs.size() && !exportCancel_.load() && !audioPump.audioError &&
                               (flushAll || audioPump.outWrittenFrames < targetFrames)) {
                            const auto& seg = segs[audioPump.segIdx];
                            if (!audioPump.segInited) {
                                const int64_t segSrc0 = (seg.srcStartMs * kExportAudioRate) / 1000LL;
                                const int64_t segSrc1 = (seg.srcEndMs * kExportAudioRate) / 1000LL;
                                if (segSrc1 <= segSrc0) {
                                    ++audioPump.segIdx;
                                    continue;
                                }
                                const int64_t segOut0 = (seg.outStartMs * kExportAudioRate) / 1000LL;
                                audioPump.segOutEnd = std::min(totalOutAudioFrames, (seg.outEndMs * kExportAudioRate) / 1000LL);
                                if (segOut0 > audioPump.outWrittenFrames) {
                                    if (!writeFloatAudioFrames(nullptr, static_cast<size_t>(segOut0 - audioPump.outWrittenFrames))) {
                                        audioPump.audioError = true;
                                        break;
                                    }
                                }
                                audioReader.seekToFrame(segSrc0);
                                audioPump.remainSrcF = segSrc1 - segSrc0;
                                audioPump.isFirstChunkOfSeg = true;
                                audioPump.isUnitySpeed = (std::fabs(seg.speed - 1.0f) < 0.01f);
                                audioPump.overlapOutTarget = audioPump.isUnitySpeed ? 0u : static_cast<size_t>((kExportAudioRate * 40) / 1000);
                                audioPump.overlapSrcTarget = audioPump.isUnitySpeed ? 0u : std::clamp<size_t>(
                                    static_cast<size_t>(std::llround(static_cast<double>(audioPump.overlapOutTarget) * static_cast<double>(seg.speed))),
                                    128u, kAudioStreamSrcChunkF / 4);
                                audioPump.prevTailSrc.clear();
                                audioPump.prevTailOut.clear();
                                audioPump.segInited = true;
                            }

                            if (audioPump.remainSrcF > 0 && audioPump.outWrittenFrames < audioPump.segOutEnd) {
                                int64_t maxWant = static_cast<int64_t>(kAudioStreamSrcChunkF);
                                if (!flushAll && audioPump.isUnitySpeed) {
                                    maxWant = std::min<int64_t>(maxWant, std::max<int64_t>(
                                        static_cast<int64_t>(kAudioWriteChunkF),
                                        targetFrames - audioPump.outWrittenFrames));
                                }
                                const size_t wantSrc = static_cast<size_t>(std::min<int64_t>(audioPump.remainSrcF, maxWant));
                                const size_t gotSrc = audioReader.readFrames(audioPump.srcChunkBuf.data(), wantSrc);
                                if (gotSrc == 0) {
                                    audioPump.remainSrcF = 0;
                                } else {
                                    audioPump.remainSrcF -= static_cast<int64_t>(gotSrc);
                                    const bool isLastChunkOfSeg = (audioPump.remainSrcF <= 0);
                                    const float* emitPtr = audioPump.srcChunkBuf.data();
                                    float* mutPtr = audioPump.srcChunkBuf.data();
                                    size_t emitFrames = gotSrc;
                                    std::vector<float> stretchedChunk;
                                    if (!audioPump.isUnitySpeed) {
                                        const size_t leadSrcF = audioPump.prevTailSrc.size() / 2;
                                        const float* inPtr = audioPump.srcChunkBuf.data();
                                        size_t inTotalF = gotSrc;
                                        if (leadSrcF > 0) {
                                            audioPump.stretchInputBuf.resize((leadSrcF + gotSrc) * 2);
                                            std::memcpy(audioPump.stretchInputBuf.data(), audioPump.prevTailSrc.data(), leadSrcF * 2 * sizeof(float));
                                            std::memcpy(audioPump.stretchInputBuf.data() + leadSrcF * 2, audioPump.srcChunkBuf.data(), gotSrc * 2 * sizeof(float));
                                            inPtr = audioPump.stretchInputBuf.data();
                                            inTotalF = leadSrcF + gotSrc;
                                        }
                                        stretchedChunk = timeStretchStereoPcm(inPtr, inTotalF, kExportAudioRate, seg.speed);
                                        size_t totalOutF = stretchedChunk.size() / 2;
                                        const size_t xfadeF = std::min(audioPump.prevTailOut.size() / 2, totalOutF);
                                        if (xfadeF > 0) {
                                            constexpr double kPi = 3.14159265358979323846;
                                            const double denom = static_cast<double>(std::max<size_t>(1, xfadeF));
                                            for (size_t i = 0; i < xfadeF; ++i) {
                                                const float w = static_cast<float>(0.5 * (1.0 - std::cos(kPi * static_cast<double>(i) / denom)));
                                                const float iw = 1.0f - w;
                                                stretchedChunk[i * 2 + 0] = audioPump.prevTailOut[i * 2 + 0] * iw + stretchedChunk[i * 2 + 0] * w;
                                                stretchedChunk[i * 2 + 1] = audioPump.prevTailOut[i * 2 + 1] * iw + stretchedChunk[i * 2 + 1] * w;
                                            }
                                        }
                                        audioPump.prevTailOut.clear();
                                        audioPump.prevTailSrc.clear();
                                        if (!isLastChunkOfSeg && totalOutF > audioPump.overlapOutTarget * 2 && gotSrc > audioPump.overlapSrcTarget) {
                                            const size_t holdOutF = audioPump.overlapOutTarget;
                                            const size_t holdSrcF = audioPump.overlapSrcTarget;
                                            audioPump.prevTailOut.assign(stretchedChunk.begin() + static_cast<ptrdiff_t>((totalOutF - holdOutF) * 2),
                                                                         stretchedChunk.end());
                                            audioPump.prevTailSrc.assign(audioPump.srcChunkBuf.begin() + static_cast<ptrdiff_t>((gotSrc - holdSrcF) * 2),
                                                                         audioPump.srcChunkBuf.begin() + static_cast<ptrdiff_t>(gotSrc * 2));
                                            totalOutF -= holdOutF;
                                        }
                                        emitPtr = stretchedChunk.data();
                                        mutPtr = stretchedChunk.data();
                                        emitFrames = totalOutF;
                                    }

                                    const int64_t maxAllow = std::max<int64_t>(0, audioPump.segOutEnd - audioPump.outWrittenFrames);
                                    emitFrames = std::min<size_t>(emitFrames, static_cast<size_t>(maxAllow));
                                    if (emitFrames == 0) {
                                        audioPump.remainSrcF = 0;
                                    } else {
                                        constexpr size_t kEdgeFade = 48;
                                        if (audioPump.isFirstChunkOfSeg && emitFrames >= kEdgeFade) {
                                            for (size_t i = 0; i < kEdgeFade; ++i) {
                                                float g = static_cast<float>(i) / static_cast<float>(kEdgeFade);
                                                mutPtr[i * 2 + 0] *= g;
                                                mutPtr[i * 2 + 1] *= g;
                                            }
                                        }
                                        if (isLastChunkOfSeg && emitFrames >= kEdgeFade) {
                                            for (size_t i = 0; i < kEdgeFade; ++i) {
                                                float g = static_cast<float>(kEdgeFade - 1 - i) / static_cast<float>(kEdgeFade);
                                                size_t idx = emitFrames - kEdgeFade + i;
                                                mutPtr[idx * 2 + 0] *= g;
                                                mutPtr[idx * 2 + 1] *= g;
                                            }
                                        }
                                        audioPump.isFirstChunkOfSeg = false;
                                        if (!writeFloatAudioFrames(emitPtr, emitFrames)) {
                                            audioPump.audioError = true;
                                            break;
                                        }
                                    }
                                }
                            }

                            if (audioPump.remainSrcF <= 0 || audioPump.outWrittenFrames >= audioPump.segOutEnd) {
                                if (!audioPump.audioError && !exportCancel_.load() && !audioPump.prevTailOut.empty() && audioPump.outWrittenFrames < audioPump.segOutEnd) {
                                    size_t remF = std::min<size_t>(audioPump.prevTailOut.size() / 2, static_cast<size_t>(audioPump.segOutEnd - audioPump.outWrittenFrames));
                                    if (remF > 0 && !writeFloatAudioFrames(audioPump.prevTailOut.data(), remF)) {
                                        audioPump.audioError = true;
                                    }
                                }
                                audioPump.prevTailSrc.clear();
                                audioPump.prevTailOut.clear();
                                ++audioPump.segIdx;
                                audioPump.segInited = false;
                            }
                        }
                        return !audioPump.audioError && !exportCancel_.load();
                    };

                    bool interleaveAudioActive = willWriteAudio && (segWriter.audioStream() != static_cast<DWORD>(-1));
                    int64_t lastAudioPumpMs = 0;
                    bool interleaveAudioError = false;

                    // 写帧统一走段 writer：内含 32 帧硬水位背压 + WriteSample 重试 + Flush + 失败帧留存；
                    // 单段导出期间每推进 500ms 视频同步交错写入音频，保证长片内存恒定且音画完整。
                    auto writeFrame = [&](const uint8_t* nv12Data, LONGLONG ts, int frameIdx) -> bool {
                        if (!segWriter.writeVideo(nv12Data, fBytes, ts, fDur, frameIdx, &exportCancel_)) return false;
                        if (interleaveAudioActive && !interleaveAudioError) {
                            const int64_t curOutMs = (static_cast<int64_t>(frameIdx + 1) * 1000LL) / outFps;
                            if (curOutMs - lastAudioPumpMs >= 500) {
                                lastAudioPumpMs = curOutMs;
                                if (!pumpAudioUpTo(segWriter.rawWriter(), segWriter.audioStream(), curOutMs, false, false)) {
                                    interleaveAudioError = true;
                                }
                            }
                        }
                        int pct = ((frameIdx + 1) * videoMaxPct) / totalFrames;
                        if (pct != exportPct_.load()) {
                            exportPct_.store(pct);
                            if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_EXPORT_PROG, static_cast<WPARAM>(pct), 0);
                        }
                        return true;
                    };


                    // 可重入的视频帧流水线：一次调用写完一段（segStartFrame..totalFrames）。
                    // 失败时返回失败帧及其后残留帧，供下一段从该帧续写，前段一帧都不重编码。
                    struct PendingFrame {
                        int frameIdx = 0;
                        std::vector<uint8_t> nv12;
                    };
                    struct RangeResult {
                        bool ok = false;
                        int failFrame = -1;
                        std::vector<PendingFrame> pending;
                    };
                    auto runVideoRange = [&](int segStartFrame, const std::vector<PendingFrame>& inPending) -> RangeResult {
                        RangeResult res;
                        const int nextProduceFrame = segStartFrame + static_cast<int>(inPending.size());

                        // 有界 3 帧预分配环形双线程解编流水线：
                        // 生产者（解码+GPU/直通+SSE2 NV12）与消费者（H.264 编码+写盘）并行重叠；
                        // 内存严格受限于 3 帧固定槽（1080p 仅 ~9MB / 4K ~36MB），杜绝低配机 OOM 与堆抖动。
                        constexpr int kPipeSlots = 3;
                        struct EncodeSlot {
                            std::vector<uint8_t> nv12;
                            LONGLONG sampleTime = 0;
                            int frameIdx = 0;
                        };
                        EncodeSlot slots[kPipeSlots];
                        for (int i = 0; i < kPipeSlots; ++i) slots[i].nv12.resize(nv12Bytes);

                        std::mutex pipeMtx;
                        std::condition_variable cvNotFull, cvNotEmpty;
                        int pipeHead = 0, pipeTail = 0, pipeCount = 0;

                        // 失败帧及其后残留帧已在内存（最多 3 帧），优先喂给新段，绝不重新解码
                        for (size_t i = 0; i < inPending.size() && pipeCount < kPipeSlots; ++i) {
                            std::memcpy(slots[pipeTail].nv12.data(), inPending[i].nv12.data(), nv12Bytes);
                            slots[pipeTail].frameIdx = inPending[i].frameIdx;
                            slots[pipeTail].sampleTime = static_cast<LONGLONG>(inPending[i].frameIdx - segStartFrame) * fDur;
                            pipeTail = (pipeTail + 1) % kPipeSlots;
                            ++pipeCount;
                        }
                        bool prodDone = false;
                        bool pipeError = false;

                        const bool useAsyncEncode = (totalFrames >= 12);
                        std::thread encThread;
                        if (useAsyncEncode) {
                            encThread = std::thread([&]() {
                                HRESULT tCoHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                                for (;;) {
                                    int slotIdx = -1;
                                    LONGLONG ts = 0;
                                    int fIdx = 0;
                                    {
                                        std::unique_lock<std::mutex> lk(pipeMtx);
                                        cvNotEmpty.wait_for(lk, std::chrono::milliseconds(40), [&]() {
                                            return pipeCount > 0 || prodDone || exportCancel_.load();
                                        });
                                        if (exportCancel_.load()) break;
                                        if (pipeCount == 0) {
                                            if (prodDone) break;
                                            continue;
                                        }
                                        slotIdx = pipeHead;
                                        ts = slots[slotIdx].sampleTime;
                                        fIdx = slots[slotIdx].frameIdx;
                                    }

                                    if (!writeFrame(slots[slotIdx].nv12.data(), ts, fIdx)) {
                                        std::lock_guard<std::mutex> lk(pipeMtx);
                                        pipeError = true;
                                        cvNotFull.notify_all();
                                        break;
                                    }

                                    {
                                        std::lock_guard<std::mutex> lk(pipeMtx);
                                        pipeHead = (pipeHead + 1) % kPipeSlots;
                                        --pipeCount;
                                        cvNotFull.notify_one();
                                    }
                                }
                                {
                                    std::lock_guard<std::mutex> lk(pipeMtx);
                                    cvNotFull.notify_all();
                                }
                                if (SUCCEEDED(tCoHr)) CoUninitialize();
                            });
                        }

                        uint64_t lastNv12SrcId = 0, lastNv12CamId = 0;
                        CameraViewRect lastNv12Cam{};
                        bool lastNv12Valid = false;
                        int prevSlotIdx = -1;

                        for (int f = nextProduceFrame; f < totalFrames && !exportCancel_.load(); ++f) {
                            int targetSlot = 0;
                            if (useAsyncEncode) {
                                std::unique_lock<std::mutex> lk(pipeMtx);
                                cvNotFull.wait_for(lk, std::chrono::milliseconds(40), [&]() {
                                    return pipeCount < kPipeSlots || pipeError || exportCancel_.load();
                                });
                                while (pipeCount >= kPipeSlots && !pipeError && !exportCancel_.load()) {
                                    cvNotFull.wait_for(lk, std::chrono::milliseconds(40), [&]() {
                                        return pipeCount < kPipeSlots || pipeError || exportCancel_.load();
                                    });
                                }
                                if (pipeError || exportCancel_.load()) break;
                                targetSlot = pipeTail;
                            }

                            int64_t outMs = (static_cast<int64_t>(f) * 1000LL) / outFps;
                            int64_t srcMs = snap.trimStartMs;
                            mapOutputMsToSourceMs(segs, outMs, srcMs);

                            // 零代价静止帧快速判定：先取源帧与摄像头帧 ID，若与上一帧完全静止且无运镜/动态叠加变化，连 GPU 合成与 SSE2 NV12 都直接跳过！
                            uint64_t peekSrcId = 0, peekCamId = 0;
                            const uint8_t* peekNv12 = nullptr;
                            const uint8_t* peekSrc = nullptr;
                            GpuNv12Frame gpuSrc{};
                            GpuNv12Frame gpuCam{};
                            auto fallbackGpuPipeToBgra = [&]() -> bool {
                                useGpuVideoPipe = false;
                                reader.close();
                                if (!reader.open(snap.sourceMp4Path, true)) return false;
                                if (hasCamOverlay) {
                                    camReader.close();
                                    hasCamOverlay = camReader.open(snap.camMp4Path, true);
                                }
                                peekSrc = reader.readFrameSequential(srcMs, &peekSrcId);
                                if (hasCamOverlay) (void)camReader.readFrameSequential(srcMs, &peekCamId);
                                return true;
                            };
                            if (useGpuVideoPipe) {
                                bool gpuReadOk = reader.readFrameSequentialGpuNv12(srcMs, gpuSrc);
                                if (gpuReadOk) {
                                    peekSrcId = gpuSrc.frameId;
                                    if (hasCamOverlay) {
                                        if (camReader.readFrameSequentialGpuNv12(srcMs, gpuCam)) {
                                            peekCamId = gpuCam.frameId;
                                        } else {
                                            gpuReadOk = false;
                                        }
                                    }
                                }
                                if (!gpuReadOk) {
                                    if (!fallbackGpuPipeToBgra()) {
                                        pipeError = true;
                                        break;
                                    }
                                }
                            } else if (useNv12Input) {
                                peekNv12 = reader.readFrameSequentialNv12(srcMs, &peekSrcId);
                                if (!peekNv12) {
                                    // NV12 布局中途失效（如码流参数变化）：切回 BGRA 路径续跑，输出格式仍是 NV12，无接缝
                                    useNv12Input = false;
                                    if (!reader.open(snap.sourceMp4Path, true)) {
                                        pipeError = true;
                                        break;
                                    }
                                    peekSrc = reader.readFrameSequential(srcMs, &peekSrcId);
                                }
                            } else {
                                peekSrc = reader.readFrameSequential(srcMs, &peekSrcId);
                            }
                            if (!useGpuVideoPipe && !peekSrc && !peekNv12) peekSrc = fallbackBlack.data();
                            if (!useGpuVideoPipe && hasCamOverlay) {
                                (void)camReader.readFrameSequential(srcMs, &peekCamId);
                            }
                            const CameraViewRect curCam = evaluateCameraAtSourceMs(snap, srcMs);
                            const bool curDynOverlay = hasActiveDynamicOverlayAt(srcMs);

                            bool reusedPrevNv12 = false;
                            if (lastNv12Valid && prevSlotIdx >= 0 && prevSlotIdx != targetSlot &&
                                peekSrcId != 0 && peekSrcId == lastNv12SrcId &&
                                (!hasCamOverlay || (peekCamId != 0 && peekCamId == lastNv12CamId)) &&
                                !curDynOverlay &&
                                isSameCamView(curCam, lastNv12Cam)) {
                                bool prevHasTrail = false;
                                if (!snap.zooms.empty()) {
                                    const CameraViewRect pCam = evaluateCameraAtSourceMs(snap, std::max<int64_t>(0, srcMs - 20));
                                    if (!isSameCamView(curCam, pCam)) {
                                        prevHasTrail = true;
                                    }
                                }
                                if (!prevHasTrail) {
                                    // prevSlotIdx != targetSlot 且消费者只读不写 prevSlotIdx，100% 无数据竞争
                                    std::memcpy(slots[targetSlot].nv12.data(), slots[prevSlotIdx].nv12.data(), nv12Bytes);
                                    reusedPrevNv12 = true;
                                }
                            }

                            if (!reusedPrevNv12) {
                                if (useGpuVideoPipe && gpuSrc.tex) {
                                    bool prevZoomActive = false;
                                    bool hasMotionTrail = false;
                                    if (!snap.zooms.empty()) {
                                        const CameraViewRect prevCam = evaluateCameraAtSourceMs(snap, std::max<int64_t>(0, srcMs - 20));
                                        if (!isSameCamView(curCam, prevCam)) {
                                            prevZoomActive = true;
                                            hasMotionTrail = true;
                                        } else if (prevCam.scale > 1.001f) {
                                            prevZoomActive = true;
                                        }
                                    }
                                    const bool isStaticFullFrame =
                                        sameSizeFullCrop && !hasCamOverlay && !curDynOverlay &&
                                        curCam.scale <= 1.001f &&
                                        curCam.srcLeft <= 0.001f && curCam.srcTop <= 0.001f &&
                                        curCam.srcRight >= 0.999f && curCam.srcBottom >= 0.999f &&
                                        !prevZoomActive;
                                    const int cw = hasCamOverlay ? camReader.width() : 0;
                                    const int ch = hasCamOverlay ? camReader.height() : 0;
                                    if (gpuComp.composeGpuToNv12Texture(snap, gpuSrc.tex, gpuSrc.subresource, srcW, srcH, srcMs,
                                                                        hasCamOverlay ? gpuCam.tex : nullptr, gpuCam.subresource, cw, ch,
                                                                        isStaticFullFrame, 0, gpuSrc.frameId, gpuCam.frameId) &&
                                        gpuComp.readbackNv12Pool(0, slots[targetSlot].nv12.data(), nv12Bytes)) {
                                        lastNv12SrcId = gpuSrc.frameId;
                                        lastNv12CamId = gpuCam.frameId;
                                        lastNv12Cam = curCam;
                                        lastNv12Valid = (!curDynOverlay && !hasMotionTrail);
                                    } else {
                                        // GPU 闭环中途失败：透明回退 BGRA 路径处理当前帧及后续帧
                                        if (!fallbackGpuPipeToBgra()) {
                                            pipeError = true;
                                            break;
                                        }
                                        const ProducedFrameMeta fm = produceExportFrame(srcMs);
                                        convertBgraTopDownToNv12(fm.bgra, outW, outH, slots[targetSlot].nv12.data());
                                        lastNv12SrcId = fm.srcId;
                                        lastNv12CamId = fm.camId;
                                        lastNv12Cam = fm.cam;
                                        lastNv12Valid = (!fm.hasDynamicOverlay && !fm.hasMotionTrail);
                                    }
                                } else if (peekNv12) {
                                    // NV12 直通：解码器原生输出直接进编码槽，零色彩转换
                                    std::memcpy(slots[targetSlot].nv12.data(), peekNv12, nv12Bytes);
                                    lastNv12SrcId = peekSrcId;
                                    lastNv12CamId = 0;
                                    lastNv12Cam = CameraViewRect::full();
                                    lastNv12Valid = true;
                                } else {
                                    const ProducedFrameMeta fm = produceExportFrame(srcMs);
                                    convertBgraTopDownToNv12(fm.bgra, outW, outH, slots[targetSlot].nv12.data());
                                    lastNv12SrcId = fm.srcId;
                                    lastNv12CamId = fm.camId;
                                    lastNv12Cam = fm.cam;
                                    lastNv12Valid = (!fm.hasDynamicOverlay && !fm.hasMotionTrail);
                                }
                            }

                            slots[targetSlot].sampleTime = static_cast<LONGLONG>(f - segStartFrame) * fDur;
                            slots[targetSlot].frameIdx = f;
                            prevSlotIdx = targetSlot;

                            if (useAsyncEncode) {
                                std::lock_guard<std::mutex> lk(pipeMtx);
                                pipeTail = (pipeTail + 1) % kPipeSlots;
                                ++pipeCount;
                                cvNotEmpty.notify_one();
                            } else {
                                if (!writeFrame(slots[targetSlot].nv12.data(), slots[targetSlot].sampleTime, f)) {
                                    pipeError = true;
                                    break;
                                }
                            }
                        }

                        if (useAsyncEncode) {
                            {
                                std::lock_guard<std::mutex> lk(pipeMtx);
                                prodDone = true;
                                cvNotEmpty.notify_all();
                            }
                            if (encThread.joinable()) encThread.join();
                        }

                        if (!pipeError && !exportCancel_.load()) {
                            res.ok = true;
                            return res;
                        }
                        // 失败帧由段 writer 记下；环形槽里尚未消费的帧原样交给下一段
                        res.failFrame = segWriter.failedFrame();
                        if (res.failFrame >= 0) {
                            for (int i = 0; i < pipeCount; ++i) {
                                const int idx = (pipeHead + i) % kPipeSlots;
                                if (slots[idx].frameIdx >= res.failFrame) {
                                    res.pending.push_back({ slots[idx].frameIdx, slots[idx].nv12 });
                                }
                            }
                            std::sort(res.pending.begin(), res.pending.end(),
                                      [](const PendingFrame& a, const PendingFrame& b) {
                                          return a.frameIdx < b.frameIdx;
                                      });
                        }
                        return res;
                    };

                    // 运行期降级控制器：正常路径只有段0（零额外开销）；WriteSample 失败才切最稳软编续段。
                    constexpr int kMaxSegments = 8;
                    std::vector<PendingFrame> pending;
                    int segStartFrame = 0;
                    int lastFailFrame = -1;
                    int sameFailCount = 0;
                    bool videoOk = false;
                    bool stalled = false;
                    bool finalizeFailed = false;
                    bool openFailed = false;

                    for (int segIdx = 0; segIdx < kMaxSegments && !exportCancel_.load(); ++segIdx) {
                        segFiles.push_back(segPath(segIdx));
                        RangeResult r = runVideoRange(segStartFrame, pending);
                        if (r.ok) { videoOk = true; break; }
                        if (exportCancel_.load()) break;
                        // 收尾失败段：前 f-1 帧的编码成果完整落盘，绝不丢弃重来
                        const FinalizeStatus fs = segWriter.finalize();
                        if (fs == FinalizeStatus::Stalled) { anyFinalizeStalled = true; stalled = true; break; }
                        if (fs != FinalizeStatus::Ok) { finalizeFailed = true; break; }
                        pending = std::move(r.pending);
                        if (r.failFrame < 0 || pending.empty()) { finalizeFailed = true; break; }
                        // 同一帧反复失败说明不是间歇性拒收：立即终止，避免无效续段打转
                        if (r.failFrame == lastFailFrame) {
                            if (++sameFailCount >= 2) { finalizeFailed = true; break; }
                        } else {
                            lastFailFrame = r.failFrame;
                            sameFailCount = 1;
                        }
                        segStartFrame = r.failFrame;
                        if (segIdx + 1 >= kMaxSegments) break;
                        interleaveAudioActive = false;
                        if (!openSegment(segIdx + 1, EncoderTier::SoftwarePlain)) { openFailed = true; break; }
                    }

                    // 音频写入器：供多段续写 concat 阶段一次性连续写入 AAC 轨（复用同一套 InterleavedAudioPump 逻辑）
                    auto writeProjectAudio = [&](IMFSinkWriter* sink, DWORD as) -> bool {
                        audioPump.reset();
                        return pumpAudioUpTo(sink, as, totalOutMs, true, true);
                    };

                    auto appendHrSuffix = [](std::wstring msg, HRESULT hr) -> std::wstring {
                        if (FAILED(hr)) {
                            wchar_t buf[32]{};
                            swprintf_s(buf, L" (0x%08lX)", static_cast<unsigned long>(hr));
                            msg += buf;
                        }
                        return msg;
                    };
                    if (!videoOk) {
                        if (exportCancel_.load()) payload->cancelled = true;
                        else if (stalled) payload->error = tr(StrId::EditorErrMp4Stalled);
                        else if (finalizeFailed || openFailed) payload->error = appendHrSuffix(tr(StrId::EditorErrMp4Finalize), segWriter.lastFinalizeHr());
                        else payload->error = appendHrSuffix(tr(StrId::EditorErrMp4Write), segWriter.lastWriteHr());
                    } else {
                        bool audioOk = true;
                        if (segFiles.size() == 1 && willWriteAudio) {
                            if (segWriter.audioStream() == static_cast<DWORD>(-1)) {
                                audioOk = false;
                            } else {
                                audioOk = !interleaveAudioError &&
                                    pumpAudioUpTo(segWriter.rawWriter(), segWriter.audioStream(), totalOutMs, true, true);
                            }
                        }
                        const FinalizeStatus fs = segWriter.finalize();
                        if (fs == FinalizeStatus::Stalled) {
                            anyFinalizeStalled = true;
                            payload->error = tr(StrId::EditorErrMp4Stalled);
                        } else if (fs != FinalizeStatus::Ok || !audioOk) {
                            payload->error = appendHrSuffix(
                                tr(audioOk ? StrId::EditorErrMp4Finalize : StrId::EditorErrMp4Write),
                                audioOk ? segWriter.lastFinalizeHr() : segWriter.lastWriteHr());
                        } else {
                            exportPct_.store(99);
                            if (hwnd_) PostMessageW(hwnd_, WM_EDITOR_EXPORT_PROG, static_cast<WPARAM>(99), 0);
                            if (segFiles.size() == 1) {
                                if (MoveFileExW(partPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                                    payload->ok = true;
                                    exportPct_.store(100);
                                } else {
                                    payload->error = tr(StrId::EditorErrMp4Save);
                                }
                            } else {
                                ConcatSegmentOptions co;
                                co.srcPaths = segFiles;
                                co.dstPath = joinedPath;
                                co.cancel = &exportCancel_;
                                if (willWriteAudio) co.writeAudio = writeProjectAudio;
                                DeleteFileW(joinedPath.c_str());
                                if (concatSegmentFiles(co) &&
                                    MoveFileExW(joinedPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                                    payload->ok = true;
                                    exportPct_.store(100);
                                } else {
                                    payload->error = tr(StrId::EditorErrMp4Write);
                                }
                            }
                        }
                    }
                    payload->segments = static_cast<int>(segFiles.size());
                    // Stalled 时 detached Finalize 线程仍持有最后一段文件句柄，跳过删除避免竞争
                    if (!anyFinalizeStalled) {
                        for (const auto& sp : segFiles) DeleteFileW(sp.c_str());
                    }
                    DeleteFileW(joinedPath.c_str());
                    audioReader.close();
                }
                }
            }
            }
            camReader.close();
        }
        reader.close();
        gpuComp.release();
        // 若有 detached Finalize 线程仍在运行，跳过本次 MFShutdown 防止抽离 MF 全局状态导致崩溃
        if (!anyFinalizeStalled) MFShutdown();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
    payload->copied = copyToClipboard;
    exporting_.store(false);
    if (!hwnd_ && headlessSink_) headlessSink_(payload->ok, payload->cancelled, payload->error, payload->segments);
    if (!hwnd_ || !PostMessageW(hwnd_, WM_EDITOR_EXPORT_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
        delete payload;
    }
}

VideoEditorWindow::HeadlessExportResult VideoEditorWindow::exportHeadless(
        VideoEditProject snap, AppSettings settingsSnap, std::wstring dstPath, bool asGif) {
    HeadlessExportResult out;
    headlessSink_ = [&out](bool ok, bool cancelled, const std::wstring& error, int segments) {
        out.ok = ok;
        out.cancelled = cancelled;
        out.error = error;
        out.segments = segments;
    };
    exporting_.store(true);
    exportCancel_.store(false);
    exportPct_.store(0);
    exportWorker(std::move(snap), std::move(settingsSnap), std::move(dstPath), asGif, false);
    headlessSink_ = {};
    return out;
}

// ==================== 布局、坐标映射与光标解析 ====================

void VideoEditorWindow::computeLayout() {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const float W = static_cast<float>(rectW(rc));
    const float H = static_cast<float>(rectH(rc));
    const float d = dpi_;

    const float pad = 14.0f * d;
    const float botH = 54.0f * d;
    const float thumbH = 44.0f * d;
    const float laneH = 30.0f * d;
    const float laneGap = 6.0f * d;
    const float navH = 20.0f * d;
    // 3 轨 + 底部视口导航行总高：缩略图 44 + 运镜 30 + 变速 30 + 间距 18 + 导航行 20 + 上下内边距 14 = 156dp
    const float totalTimelineH = thumbH + laneGap + laneH * 2.0f + laneGap * 2.0f + navH + 14.0f * d;

    rcBottomBar_   = D2D1::RectF(0.0f, H - botH, W, H);
    rcTrackArea_   = D2D1::RectF(pad, H - botH - totalTimelineH, W - pad, H - botH - 4.0f * d);
    rcPreviewArea_ = D2D1::RectF(pad, 10.0f * d, W - pad, rcTrackArea_.top - 10.0f * d);

    float ty = rcTrackArea_.top + 8.0f * d;
    rcThumbLane_ = D2D1::RectF(rcTrackArea_.left, ty, rcTrackArea_.right, ty + thumbH);
    ty = rcThumbLane_.bottom + laneGap;
    rcZoomLane_  = D2D1::RectF(rcTrackArea_.left, ty, rcTrackArea_.right, ty + laneH);
    ty = rcZoomLane_.bottom + laneGap;
    rcSpeedLane_ = D2D1::RectF(rcTrackArea_.left, ty, rcTrackArea_.right, ty + laneH);
    ty = rcSpeedLane_.bottom + laneGap;
    rcTimelineNav_ = D2D1::RectF(rcTrackArea_.left, ty, rcTrackArea_.right, ty + navH);
    const float resetBtnW = 108.0f * d;
    rcTimelineResetBtn_ = D2D1::RectF(rcTimelineNav_.right - resetBtnW, rcTimelineNav_.top,
                                      rcTimelineNav_.right, rcTimelineNav_.bottom);
    const float scrollH = 7.0f * d;
    const float scrollCy = (rcTimelineNav_.top + rcTimelineNav_.bottom) * 0.5f;
    rcTimelineScrollTrack_ = D2D1::RectF(rcTimelineNav_.left, scrollCy - scrollH * 0.5f,
                                         std::max(rcTimelineNav_.left + 40.0f * d, rcTimelineResetBtn_.left - 10.0f * d),
                                         scrollCy + scrollH * 0.5f);

    // 底栏按钮整齐排布（移除「音频」按钮，保留 1 播放 + 5 功能键 + 4 导出图标）
    const float by0 = rcBottomBar_.top + 10.0f * d;
    const float by1 = rcBottomBar_.bottom - 10.0f * d;
    rcBotBtns_[BbPlay] = D2D1::RectF(pad, by0, pad + 34.0f * d, by1);

    const float icoW = 32.0f * d;
    const float icoGap = 6.0f * d;
    float rx = W - pad;
    for (int id : { BbCopyFile, BbExport, BbSaveAs, BbOpenDir }) {
        rcBotBtns_[id] = D2D1::RectF(rx - icoW, by0, rx, by1);
        rx -= (icoW + icoGap);
    }
    rx -= 8.0f * d;

    auto placeLeftBtn = [&](int id, float wDp) {
        float w = wDp * d;
        rcBotBtns_[id] = D2D1::RectF(rx - w, by0, rx, by1);
        rx -= (w + 6.0f * d);
    };
    placeLeftBtn(BbAddZoom, 68.0f);
    placeLeftBtn(BbAutoZoom, 68.0f);
    placeLeftBtn(BbSpeed, 46.0f);
    placeLeftBtn(BbCrop, 64.0f);
    placeLeftBtn(BbCut, 52.0f);
    placeLeftBtn(BbOverlay, 48.0f);

    // 选中运镜块时，控制胶囊直接嵌入底栏中段（1:1 复刻图 2，绝不遮挡上方预览画面！）
    const float stripW = 306.0f * d;
    const float sx1 = rcBotBtns_[BbOverlay].left - 10.0f * d;
    const float sx0 = sx1 - stripW;
    rcZoomStrip_      = D2D1::RectF(sx0, by0, sx1, by1);
    rcZoomScaleTrack_ = D2D1::RectF(sx0 + 40.0f * d, by0 + 4.0f * d, sx0 + 118.0f * d, by1 - 4.0f * d);
    rcZoomFollowBtn_  = D2D1::RectF(sx0 + 164.0f * d, by0 + 3.0f * d, sx0 + 260.0f * d, by1 - 3.0f * d);
    rcZoomGearBtn_    = D2D1::RectF(sx0 + 266.0f * d, by0 + 3.0f * d, sx0 + 298.0f * d, by1 - 3.0f * d);

    // 选中变速块时，在底栏同一中段展示嵌入式变速拉动条（216dp，风格与运镜倍率条统一）
    const float spW = 216.0f * d;
    const float spx1 = rcBotBtns_[BbOverlay].left - 10.0f * d;
    const float spx0 = spx1 - spW;
    rcSpeedStrip_       = D2D1::RectF(spx0, by0, spx1, by1);
    rcSpeedSliderTrack_ = D2D1::RectF(spx0 + 44.0f * d, by0 + 4.0f * d, spx0 + 162.0f * d, by1 - 4.0f * d);

    // 点击 ⚙（或双击运镜块）在底栏正上方弹出的 4 行深色圆角参数卡片（324 x 190dp，末行底边 162dp，底部留白 28dp >= 20dp）
    const float popW = 324.0f * d;
    const float popH = 190.0f * d;
    float px0 = std::clamp(rcZoomGearBtn_.right - popW, pad, W - pad - popW);
    float py1 = rcBottomBar_.top - 10.0f * d;
    float py0 = std::max(14.0f * d, py1 - popH);
    rcZoomPopover_ = D2D1::RectF(px0, py0, px0 + popW, py0 + popH);

    // 行 1 (py0 + 14..42): FoxRec 非线性缓动曲线三选一胶囊 [三次平滑] [五次电影] [弹簧]
    const float cw = 66.0f * d;
    const float cg = 5.0f * d;
    float cx2 = px0 + popW - 16.0f * d;
    for (int k = 2; k >= 0; --k) {
        rcPopCurveBtns_[k] = D2D1::RectF(cx2 - cw, py0 + 15.0f * d, cx2, py0 + 41.0f * d);
        cx2 -= (cw + cg);
    }
    // 行 2 (py0 + 56..82): 平滑衔接 + Toggle
    rcPopSmoothToggle_ = D2D1::RectF(px0 + popW - 56.0f * d, py0 + 58.0f * d, px0 + popW - 16.0f * d, py0 + 80.0f * d);
    // 行 3 (py0 + 96..122): 跟随平滑 + 滑块 + 百分比
    rcPopFollowTrack_  = D2D1::RectF(px0 + 96.0f * d, py0 + 98.0f * d, px0 + popW - 58.0f * d, py0 + 120.0f * d);
    // 行 4 (py0 + 136..162): 运动模糊 + 滑块 + 百分比（底边 162 < 190，底部留白 28dp）
    rcPopBlurTrack_    = D2D1::RectF(px0 + 96.0f * d, py0 + 138.0f * d, px0 + popW - 58.0f * d, py0 + 160.0f * d);

    // 点击底栏「叠加」弹出的深色圆角卡片（无摄像头时 304x102dp 底部留白 22dp；有独立摄像头流时 304x326dp 底部留白 24dp）
    const bool hasCamStream = !proj_.camMp4Path.empty();
    const float ovW = 304.0f * d;
    const float ovH = (hasCamStream ? 326.0f : 102.0f) * d;
    float ox0 = std::clamp((rcBotBtns_[BbOverlay].left + rcBotBtns_[BbOverlay].right - ovW) * 0.5f, pad, W - pad - ovW);
    float oy1 = rcBottomBar_.top - 10.0f * d;
    float oy0 = std::max(14.0f * d, oy1 - ovH);
    rcOverlayPopover_    = D2D1::RectF(ox0, oy0, ox0 + ovW, oy0 + ovH);
    rcOvRippleToggle_    = D2D1::RectF(ox0 + ovW - 56.0f * d, oy0 + 17.0f * d, ox0 + ovW - 16.0f * d, oy0 + 39.0f * d);
    rcOvKeyOsdToggle_    = D2D1::RectF(ox0 + ovW - 56.0f * d, oy0 + 55.0f * d, ox0 + ovW - 16.0f * d, oy0 + 77.0f * d);
    rcOvCamShowToggle_   = D2D1::RectF(ox0 + ovW - 56.0f * d, oy0 + 96.0f * d, ox0 + ovW - 16.0f * d, oy0 + 118.0f * d);
    rcOvCamMirrorToggle_ = D2D1::RectF(ox0 + ovW - 56.0f * d, oy0 + 130.0f * d, ox0 + ovW - 16.0f * d, oy0 + 152.0f * d);
    rcOvCamAvoidToggle_  = D2D1::RectF(ox0 + ovW - 56.0f * d, oy0 + 164.0f * d, ox0 + ovW - 16.0f * d, oy0 + 186.0f * d);
    // 8 方位吸附 3x3 外圈网格（y = 198..266, x 右对齐）
    const float gw = 36.0f * d, gh = 20.0f * d, gg = 4.0f * d;
    const float gx0 = ox0 + ovW - 16.0f * d - (gw * 3.0f + gg * 2.0f);
    const float gy0 = oy0 + 198.0f * d;
    auto cellRc = [&](int col, int row) -> D2D1_RECT_F {
        float x = gx0 + col * (gw + gg);
        float y = gy0 + row * (gh + gg);
        return D2D1::RectF(x, y, x + gw, y + gh);
    };
    rcOvCamPosBtns_[0] = cellRc(0, 0); // 左上
    rcOvCamPosBtns_[1] = cellRc(1, 0); // 上中
    rcOvCamPosBtns_[2] = cellRc(2, 0); // 右上
    rcOvCamPosBtns_[3] = cellRc(2, 1); // 右中
    rcOvCamPosBtns_[4] = cellRc(2, 2); // 右下
    rcOvCamPosBtns_[5] = cellRc(1, 2); // 下中
    rcOvCamPosBtns_[6] = cellRc(0, 2); // 左下
    rcOvCamPosBtns_[7] = cellRc(0, 1); // 左中
    // 末行画面大小滑块（y = 278..300，底边 300 < 326，底部留白 26dp）
    rcOvCamSizeTrack_ = D2D1::RectF(ox0 + 92.0f * d, oy0 + 278.0f * d, ox0 + ovW - 56.0f * d, oy0 + 300.0f * d);
}

D2D1_RECT_F VideoEditorWindow::currentVideoFitRect() const {
    float aw = std::max(1.0f, rcPreviewArea_.right - rcPreviewArea_.left);
    float ah = std::max(1.0f, rcPreviewArea_.bottom - rcPreviewArea_.top);
    float vw = static_cast<float>(std::max(1, proj_.sourceWidth));
    float vh = static_cast<float>(std::max(1, proj_.sourceHeight));
    if (!cropMode_) {
        vw *= std::max(0.05f, proj_.crop.right - proj_.crop.left);
        vh *= std::max(0.05f, proj_.crop.bottom - proj_.crop.top);
    }
    float s = std::min(aw / vw, ah / vh);
    float dw = vw * s;
    float dh = vh * s;
    float x0 = rcPreviewArea_.left + (aw - dw) * 0.5f;
    float y0 = rcPreviewArea_.top + (ah - dh) * 0.5f;
    return D2D1::RectF(x0, y0, x0 + dw, y0 + dh);
}

bool VideoEditorWindow::isZoomBoxEditVisible() const {
    return !playing_ && !cropMode_ && selTrack_ == TrackZoom &&
           selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size());
}

D2D1_RECT_F VideoEditorWindow::currentZoomBoxScreenRect(const D2D1_RECT_F& fit) const {
    if (!isZoomBoxEditVisible()) return fit;
    const auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
    CameraViewRect box = evaluateZoomSelectionRectAt(proj_, z, playSrcMs_);
    CropRectNorm crop = proj_.crop;
    crop.clampValid();
    const float cw = std::max(0.05f, crop.right - crop.left);
    const float ch = std::max(0.05f, crop.bottom - crop.top);
    const float fw = fit.right - fit.left;
    const float fh = fit.bottom - fit.top;
    return D2D1::RectF(
        fit.left + std::clamp((box.srcLeft - crop.left) / cw, 0.0f, 1.0f) * fw,
        fit.top  + std::clamp((box.srcTop  - crop.top)  / ch, 0.0f, 1.0f) * fh,
        fit.left + std::clamp((box.srcRight - crop.left) / cw, 0.0f, 1.0f) * fw,
        fit.top  + std::clamp((box.srcBottom - crop.top) / ch, 0.0f, 1.0f) * fh
    );
}

double VideoEditorWindow::maxTimelineZoom() const {
    const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
    return std::clamp(dur / 3000.0, 4.0, 2000.0);
}

double VideoEditorWindow::visibleTimelineDurationMs() const {
    const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
    const double z = std::clamp(timelineZoom_, 1.0, maxTimelineZoom());
    return dur / z;
}

void VideoEditorWindow::clampTimelineView() {
    const double maxZ = maxTimelineZoom();
    timelineZoom_ = std::clamp(timelineZoom_, 1.0, maxZ);
    if (timelineZoom_ <= 1.001) {
        timelineZoom_ = 1.0;
        timelineViewStartMs_ = 0.0;
        return;
    }
    const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
    const double vis = visibleTimelineDurationMs();
    timelineViewStartMs_ = std::clamp(timelineViewStartMs_, 0.0, std::max(0.0, dur - vis));
}

void VideoEditorWindow::zoomTimelineAt(float clientX, double factor) {
    if (proj_.sourceDurationMs <= 0) return;
    const double laneW = std::max(1.0, static_cast<double>(rcThumbLane_.right - rcThumbLane_.left));
    const double frac = std::clamp((static_cast<double>(clientX) - rcThumbLane_.left) / laneW, 0.0, 1.0);
    const double oldVis = visibleTimelineDurationMs();
    const double anchorMs = timelineViewStartMs_ + frac * oldVis;

    const double prevZoom = timelineZoom_;
    const double prevStart = timelineViewStartMs_;
    timelineZoom_ = std::clamp(timelineZoom_ * factor, 1.0, maxTimelineZoom());
    if (timelineZoom_ <= 1.001) {
        timelineZoom_ = 1.0;
        timelineViewStartMs_ = 0.0;
        hoverTimelineReset_ = false;
        hoverTimelineScroll_ = false;
    } else {
        const double newVis = visibleTimelineDurationMs();
        timelineViewStartMs_ = anchorMs - frac * newVis;
        clampTimelineView();
    }
    if (std::fabs(timelineZoom_ - prevZoom) > 1e-6 || std::fabs(timelineViewStartMs_ - prevStart) > 0.1) {
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void VideoEditorWindow::panTimelineByMs(double deltaMs) {
    if (timelineZoom_ <= 1.001 || proj_.sourceDurationMs <= 0) return;
    const double prev = timelineViewStartMs_;
    timelineViewStartMs_ += deltaMs;
    clampTimelineView();
    if (std::fabs(timelineViewStartMs_ - prev) > 0.1 && hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void VideoEditorWindow::resetTimelineView() {
    const bool hadHover = hoverTimelineReset_ || hoverTimelineScroll_;
    hoverTimelineReset_ = false;
    hoverTimelineScroll_ = false;
    if (timelineZoom_ <= 1.001 && timelineViewStartMs_ <= 0.1) {
        if (hadHover && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    timelineZoom_ = 1.0;
    timelineViewStartMs_ = 0.0;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void VideoEditorWindow::finishActiveDrag(bool releaseCapture) {
    if (dragOp_ == DragNone) return;
    if (dragOp_ == DragFollowSmoothSlider || dragOp_ == DragMotionBlurSlider) {
        persistZoomPrefs();
    } else if (dragOp_ == DragCamSizeSlider) {
        persistOverlayPrefs();
    }
    if (hasDragSnap_) {
        auto after = captureSnapshot();
        if (!snapshotsEqual(dragBeforeSnap_, after)) {
            undoStack_.push_back(std::move(dragBeforeSnap_));
            if (undoStack_.size() > 50) undoStack_.erase(undoStack_.begin());
            redoStack_.clear();
        }
        hasDragSnap_ = false;
    }
    dragOp_ = DragNone;
    if (releaseCapture) ReleaseCapture();
}

void VideoEditorWindow::ensurePlayheadVisible() {
    if (timelineZoom_ <= 1.001 || proj_.sourceDurationMs <= 0) return;
    const double vis = visibleTimelineDurationMs();
    const double cur = static_cast<double>(playSrcMs_);
    if (cur < timelineViewStartMs_ || cur > timelineViewStartMs_ + vis) {
        timelineViewStartMs_ = cur - vis * 0.15;
        clampTimelineView();
    }
}

D2D1_RECT_F VideoEditorWindow::currentTimelineScrollThumbRect() const {
    const float trackL = rcTimelineScrollTrack_.left;
    const float trackR = rcTimelineScrollTrack_.right;
    const float trackW = std::max(1.0f, trackR - trackL);
    const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
    const double vis = visibleTimelineDurationMs();
    const float minThumbW = std::min(trackW, 28.0f * dpi_);
    const float thumbW = std::clamp(static_cast<float>((vis / dur) * trackW), minThumbW, trackW);
    const double maxStart = std::max(1.0, dur - vis);
    const float posFrac = static_cast<float>(std::clamp(timelineViewStartMs_ / maxStart, 0.0, 1.0));
    const float x0 = trackL + posFrac * (trackW - thumbW);
    return D2D1::RectF(x0, rcTimelineScrollTrack_.top, x0 + thumbW, rcTimelineScrollTrack_.bottom);
}

int64_t VideoEditorWindow::xToSourceMs(float x) const {
    const double laneW = std::max(1.0, static_cast<double>(rcThumbLane_.right - rcThumbLane_.left));
    const double t = std::clamp((static_cast<double>(x) - rcThumbLane_.left) / laneW, 0.0, 1.0);
    const double ms = timelineViewStartMs_ + t * visibleTimelineDurationMs();
    return std::clamp<int64_t>(static_cast<int64_t>(std::llround(ms)), 0, proj_.sourceDurationMs);
}

float VideoEditorWindow::sourceMsToX(int64_t ms) const {
    if (proj_.sourceDurationMs <= 0) return rcThumbLane_.left;
    const double vis = visibleTimelineDurationMs();
    const double t = (static_cast<double>(ms) - timelineViewStartMs_) / std::max(1.0, vis);
    return static_cast<float>(rcThumbLane_.left + t * (rcThumbLane_.right - rcThumbLane_.left));
}

int VideoEditorWindow::hitCropHandle(POINT pt, const D2D1_RECT_F& fit) const {
    float cx0 = fit.left + proj_.crop.left * (fit.right - fit.left);
    float cy0 = fit.top + proj_.crop.top * (fit.bottom - fit.top);
    float cx1 = fit.left + proj_.crop.right * (fit.right - fit.left);
    float cy1 = fit.top + proj_.crop.bottom * (fit.bottom - fit.top);
    float xm = (cx0 + cx1) * 0.5f, ym = (cy0 + cy1) * 0.5f;
    const D2D1_POINT_2F pts[8] = {
        { cx0, cy0 }, { xm, cy0 }, { cx1, cy0 },
        { cx1, ym }, { cx1, cy1 }, { xm, cy1 },
        { cx0, cy1 }, { cx0, ym }
    };
    float r = 10.0f * dpi_;
    for (int i = 0; i < 8; ++i) {
        if (std::fabs(pt.x - pts[i].x) <= r && std::fabs(pt.y - pts[i].y) <= r) return i;
    }
    if (std::fabs(pt.y - cy0) <= 6.0f * dpi_ && pt.x > cx0 && pt.x < cx1) return 1;
    if (std::fabs(pt.y - cy1) <= 6.0f * dpi_ && pt.x > cx0 && pt.x < cx1) return 5;
    if (std::fabs(pt.x - cx0) <= 6.0f * dpi_ && pt.y > cy0 && pt.y < cy1) return 7;
    if (std::fabs(pt.x - cx1) <= 6.0f * dpi_ && pt.y > cy0 && pt.y < cy1) return 3;
    if (pt.x >= cx0 && pt.x <= cx1 && pt.y >= cy0 && pt.y <= cy1) return 8;
    return -1;
}

int VideoEditorWindow::hitZoomBoxHandle(POINT pt, const D2D1_RECT_F& fit) const {
    if (!isZoomBoxEditVisible()) return -1;
    D2D1_RECT_F b = currentZoomBoxScreenRect(fit);
    const D2D1_POINT_2F corners[4] = {
        { b.left, b.top }, { b.right, b.top }, { b.right, b.bottom }, { b.left, b.bottom }
    };
    const float r = 10.0f * dpi_;
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(pt.x - corners[i].x) <= r && std::fabs(pt.y - corners[i].y) <= r) return i;
    }
    if (ptInF(pt, b)) return 4;
    return -1;
}

LPCWSTR VideoEditorWindow::resolveCursorAt(POINT pt) const {
    const float edge = 8.0f * dpi_;
    // 导出进度浮层优先：取消按钮手型，卡片其余区域普通箭头
    if (exporting_.load()) {
        return ptInF(pt, rcExportCancel_) ? IDC_HAND : IDC_ARROW;
    }
    const bool hasZoomSel = (!cropMode_ && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size()));
    const bool hasSpeedSel = (!cropMode_ && selTrack_ == TrackSpeed && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.speeds.size()));

    if (overlayPopoverOpen_ && ptInF(pt, rcOverlayPopover_)) {
        if (ptInF(pt, rcOvRippleToggle_) || ptInF(pt, rcOvKeyOsdToggle_)) return IDC_HAND;
        if (!proj_.camMp4Path.empty()) {
            if (ptInF(pt, rcOvCamShowToggle_) || ptInF(pt, rcOvCamMirrorToggle_) ||
                ptInF(pt, rcOvCamAvoidToggle_) || ptInF(pt, rcOvCamSizeTrack_)) return IDC_HAND;
            for (int k = 0; k < 8; ++k) if (ptInF(pt, rcOvCamPosBtns_[k])) return IDC_HAND;
        }
        return IDC_ARROW;
    }
    if (hasZoomSel && zoomPopoverOpen_ && ptInF(pt, rcZoomPopover_)) {
        for (int k = 0; k < 3; ++k) if (ptInF(pt, rcPopCurveBtns_[k])) return IDC_HAND;
        if (ptInF(pt, rcPopSmoothToggle_) || ptInF(pt, rcPopFollowTrack_) || ptInF(pt, rcPopBlurTrack_)) return IDC_HAND;
        return IDC_ARROW;
    }
    if (hasZoomSel && ptInF(pt, rcZoomStrip_)) {
        if (ptInF(pt, rcZoomScaleTrack_) || ptInF(pt, rcZoomFollowBtn_) || ptInF(pt, rcZoomGearBtn_)) return IDC_HAND;
        return IDC_ARROW;
    }
    if (hasSpeedSel && ptInF(pt, rcSpeedStrip_)) {
        if (ptInF(pt, rcSpeedSliderTrack_)) return IDC_HAND;
        return IDC_ARROW;
    }
    for (int i = 0; i < BbCount; ++i) {
        if (ptInF(pt, rcBotBtns_[i])) return IDC_HAND;
    }
    if (cropMode_) {
        int h = hitCropHandle(pt, currentVideoFitRect());
        if (h == 0 || h == 4) return IDC_SIZENWSE;
        if (h == 2 || h == 6) return IDC_SIZENESW;
        if (h == 1 || h == 5) return IDC_SIZENS;
        if (h == 3 || h == 7) return IDC_SIZEWE;
        if (h == 8) return IDC_SIZEALL;
    }
    if (isZoomBoxEditVisible()) {
        int zh = hitZoomBoxHandle(pt, currentVideoFitRect());
        if (zh == 0 || zh == 2) return IDC_SIZENWSE;
        if (zh == 1 || zh == 3) return IDC_SIZENESW;
        if (zh == 4) return IDC_SIZEALL;
    }
    // 仅视频预览轨允许点击/拖动移动时间轴播放头（空白区显示手型）
    if (ptInF(pt, rcThumbLane_)) {
        const float laneL = rcThumbLane_.left, laneR = rcThumbLane_.right;
        for (int i = static_cast<int>(proj_.cutRanges.size()) - 1; i >= 0; --i) {
            float x0 = sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].startMs);
            float x1 = std::max(x0 + 12.0f * dpi_, sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].endMs));
            if (x1 < laneL || x0 > laneR) continue;
            float hitL = std::max(laneL, x0 - edge);
            float hitR = std::min(laneR, x1 + edge);
            if (pt.x >= hitL && pt.x <= hitR) {
                if ((x0 >= laneL - 1.0f && std::fabs(pt.x - x0) <= edge) ||
                    (x1 <= laneR + 1.0f && std::fabs(pt.x - x1) <= edge)) return IDC_SIZEWE;
                return IDC_SIZEALL;
            }
        }
        float lx = sourceMsToX(proj_.trimStartMs);
        float rx = sourceMsToX(proj_.trimEndMs);
        if ((lx >= laneL - 9.0f * dpi_ && lx <= laneR + 9.0f * dpi_ && std::fabs(pt.x - lx) <= 9.0f * dpi_) ||
            (rx >= laneL - 9.0f * dpi_ && rx <= laneR + 9.0f * dpi_ && std::fabs(pt.x - rx) <= 9.0f * dpi_)) return IDC_SIZEWE;
        return IDC_HAND;
    }
    // 运镜轨 / 变速轨空白处保持普通箭头，仅在可视区内的已有块上切换拖动/改时长光标
    if (ptInF(pt, rcZoomLane_)) {
        const float laneL = rcZoomLane_.left, laneR = rcZoomLane_.right;
        for (int i = static_cast<int>(proj_.zooms.size()) - 1; i >= 0; --i) {
            float x0 = sourceMsToX(proj_.zooms[static_cast<size_t>(i)].startMs);
            float x1 = std::max(x0 + 14.0f * dpi_, sourceMsToX(proj_.zooms[static_cast<size_t>(i)].endMs));
            if (x1 < laneL || x0 > laneR) continue;
            float hitL = std::max(laneL, x0 - edge);
            float hitR = std::min(laneR, x1 + edge);
            if (pt.x >= hitL && pt.x <= hitR) {
                float visW = std::min(x1, laneR) - std::max(x0, laneL);
                if (x1 <= laneR + 1.0f && visW >= 48.0f * dpi_ && pt.x >= x1 - 22.0f * dpi_ && pt.x <= x1 - 4.0f * dpi_) return IDC_HAND;
                if ((x0 >= laneL - 1.0f && std::fabs(pt.x - x0) <= edge) ||
                    (x1 <= laneR + 1.0f && std::fabs(pt.x - x1) <= edge)) return IDC_SIZEWE;
                return IDC_SIZEALL;
            }
        }
        return IDC_ARROW;
    }
    if (ptInF(pt, rcSpeedLane_)) {
        const float laneL = rcSpeedLane_.left, laneR = rcSpeedLane_.right;
        for (int i = static_cast<int>(proj_.speeds.size()) - 1; i >= 0; --i) {
            float x0 = sourceMsToX(proj_.speeds[static_cast<size_t>(i)].startMs);
            float x1 = std::max(x0 + 14.0f * dpi_, sourceMsToX(proj_.speeds[static_cast<size_t>(i)].endMs));
            if (x1 < laneL || x0 > laneR) continue;
            float hitL = std::max(laneL, x0 - edge);
            float hitR = std::min(laneR, x1 + edge);
            if (pt.x >= hitL && pt.x <= hitR) {
                float visW = std::min(x1, laneR) - std::max(x0, laneL);
                if (x1 <= laneR + 1.0f && visW >= 48.0f * dpi_ && pt.x >= x1 - 22.0f * dpi_ && pt.x <= x1 - 4.0f * dpi_) return IDC_HAND;
                if ((x0 >= laneL - 1.0f && std::fabs(pt.x - x0) <= edge) ||
                    (x1 <= laneR + 1.0f && std::fabs(pt.x - x1) <= edge)) return IDC_SIZEWE;
                return IDC_SIZEALL;
            }
        }
        return IDC_ARROW;
    }
    if (timelineZoom_ > 1.001 && ptInF(pt, rcTimelineNav_)) {
        if (ptInF(pt, rcTimelineResetBtn_)) return IDC_HAND;
        if (pt.x >= rcTimelineScrollTrack_.left && pt.x <= rcTimelineScrollTrack_.right) return IDC_HAND;
    }
    return IDC_ARROW;
}

void VideoEditorWindow::updateHoverTooltip(POINT clientPt) {
    if (!hwnd_ || dragOp_ != DragNone) { tooltip_.hide(); return; }
    const wchar_t* tip = nullptr;
    D2D1_RECT_F anchor{};

    const bool hasZoomSel = (!cropMode_ && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size()));
    if (hasZoomSel && ptInF(clientPt, rcZoomFollowBtn_)) {
        tip = tr(StrId::EditorFollowCursor);
        anchor = rcZoomFollowBtn_;
    } else if (hasZoomSel && ptInF(clientPt, rcZoomGearBtn_)) {
        tip = tr(StrId::EditorZoomSettingsTip);
        anchor = rcZoomGearBtn_;
    } else {
        for (int i = 0; i < BbCount; ++i) {
            if (!ptInF(clientPt, rcBotBtns_[i])) continue;
            anchor = rcBotBtns_[i];
            switch (i) {
            case BbPlay:     tip = tr(playing_ ? StrId::TipEdPause : StrId::TipEdPlay); break;
            case BbOverlay:  tip = tr(StrId::TipEdOverlay); break;
            case BbCut:      tip = tr(StrId::TipEdCut); break;
            case BbCrop:     tip = tr(StrId::TipEdCrop); break;
            case BbSpeed:    tip = tr(StrId::TipEdSpeed); break;
            case BbAutoZoom: tip = tr(StrId::TipEdAutoZoom); break;
            case BbAddZoom:  tip = tr(StrId::TipEdAddZoom); break;
            case BbOpenDir:  tip = tr(StrId::TipEdOpenDir); break;
            case BbSaveAs:   tip = tr(StrId::TipEdSaveAs); break;
            case BbExport:   tip = tr(StrId::TipEdExport); break;
            case BbCopyFile: tip = tr(StrId::TipEdCopyFile); break;
            default: break;
            }
            break;
        }
    }

    if (tip && tip[0]) {
        POINT sp{ static_cast<LONG>((anchor.left + anchor.right) * 0.5f), static_cast<LONG>(anchor.top) };
        ClientToScreen(hwnd_, &sp);
        tooltip_.show(hInst_, sp, tip, dpi_, true);
    } else {
        tooltip_.hide();
    }
}

// ==================== Direct2D GPU 硬件 60fps 渲染 ====================

void VideoEditorWindow::drawPreview(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    const float d = dpi_;
    const D2D1_RECT_F fit = currentVideoFitRect();

    // 1) 仅当后台解码出新源帧/摄像头帧时才上传一次 GPU 纹理（播放运镜 60fps 全程 0 CPU 重采样！）
    std::shared_ptr<const std::vector<uint8_t>> frameCopy;
    uint64_t curVer = 0;
    std::shared_ptr<const std::vector<uint8_t>> camCopy;
    int ccw = 0, cch = 0;
    uint64_t curCamVer = 0;
    {
        std::lock_guard<std::mutex> lk(frameMu_);
        frameCopy = curFrameBgra_;
        curVer = frameVer_;
        camCopy = curCamBgra_;
        ccw = curCamW_;
        cch = curCamH_;
        curCamVer = camFrameVer_;
    }

    const int sw = proj_.sourceWidth;
    const int sh = proj_.sourceHeight;
    if (frameCopy && sw > 0 && sh > 0 &&
        frameCopy->size() >= static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4) {
        if (!srcBmp_ || srcBmpW_ != sw || srcBmpH_ != sh) {
            srcBmp_.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(sw), static_cast<UINT32>(sh)),
                                           frameCopy->data(), static_cast<UINT32>(sw * 4), bp, srcBmp_.ReleaseAndGetAddressOf()))) {
                srcBmpW_ = sw;
                srcBmpH_ = sh;
                uploadedFrameVer_ = curVer;
            }
        } else if (uploadedFrameVer_ != curVer) {
            D2D1_RECT_U dstU{ 0, 0, static_cast<UINT32>(sw), static_cast<UINT32>(sh) };
            srcBmp_->CopyFromMemory(&dstU, frameCopy->data(), static_cast<UINT32>(sw * 4));
            uploadedFrameVer_ = curVer;
        }
    }

    if (camCopy && ccw > 0 && cch > 0 &&
        camCopy->size() >= static_cast<size_t>(ccw) * static_cast<size_t>(cch) * 4) {
        if (!camBmp_ || camBmpW_ != ccw || camBmpH_ != cch) {
            camBmp_.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(ccw), static_cast<UINT32>(cch)),
                                           camCopy->data(), static_cast<UINT32>(ccw * 4), bp, camBmp_.ReleaseAndGetAddressOf()))) {
                camBmpW_ = ccw;
                camBmpH_ = cch;
                uploadedCamVer_ = curCamVer;
            }
        } else if (uploadedCamVer_ != curCamVer) {
            D2D1_RECT_U dstU{ 0, 0, static_cast<UINT32>(ccw), static_cast<UINT32>(cch) };
            camBmp_->CopyFromMemory(&dstU, camCopy->data(), static_cast<UINT32>(ccw * 4));
            uploadedCamVer_ = curCamVer;
        }
    }

    if (srcBmp_) {
        D2D1_RECT_F srcRectPx{};
        CameraViewRect activeCam = CameraViewRect::full();
        bool didPreviewBlur = false;
        if (cropMode_) {
            srcRectPx = D2D1::RectF(0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh));
        } else if (isZoomBoxEditVisible()) {
            CropRectNorm c = proj_.crop;
            c.clampValid();
            activeCam.srcLeft = c.left; activeCam.srcTop = c.top;
            activeCam.srcRight = c.right; activeCam.srcBottom = c.bottom;
            srcRectPx = D2D1::RectF(c.left * sw, c.top * sh, c.right * sw, c.bottom * sh);
        } else {
            activeCam = evaluateCameraAtSourceMs(proj_, playSrcMs_);
            srcRectPx = D2D1::RectF(activeCam.srcLeft * sw, activeCam.srcTop * sh, activeCam.srcRight * sw, activeCam.srcBottom * sh);

            // 与导出管线（GpuFrameCompositor）100% 同步的 5-tap GPU 硬件定向运动模糊，保证预览所见即所得
            const float blurAmt = zoomMotionBlurAt(proj_, playSrcMs_);
            if (blurAmt > 0.02f && !proj_.zooms.empty()) {
                const int64_t stepMs = std::max<int64_t>(12, 1000 / std::clamp(proj_.sourceFps, 24, 60));
                const CameraViewRect prevCam = evaluateCameraAtSourceMs(proj_, std::max<int64_t>(0, playSrcMs_ - stepMs));
                const float dCenter = std::hypot((activeCam.srcLeft + activeCam.srcRight - prevCam.srcLeft - prevCam.srcRight) * 0.5f,
                                                 (activeCam.srcTop + activeCam.srcBottom - prevCam.srcTop - prevCam.srcBottom) * 0.5f);
                const float dScale = std::fabs(activeCam.scale - prevCam.scale);
                if (dCenter > 0.0025f || dScale > 0.012f) {
                    didPreviewBlur = true;
                    constexpr int kTaps = 5;
                    for (int k = 0; k < kTaps; ++k) {
                        const float frac = (static_cast<float>(k) / static_cast<float>(kTaps - 1) - 0.5f) * (0.9f * blurAmt);
                        const int64_t tMs = std::clamp<int64_t>(
                            playSrcMs_ + static_cast<int64_t>(std::llround(frac * static_cast<float>(stepMs) * 2.2f)),
                            0, proj_.sourceDurationMs);
                        const CameraViewRect subCam = evaluateCameraAtSourceMs(proj_, tMs);
                        D2D1_RECT_F sr = D2D1::RectF(subCam.srcLeft * sw, subCam.srcTop * sh,
                                                     subCam.srcRight * sw, subCam.srcBottom * sh);
                        const float alpha = (k == 0) ? 1.0f : (1.0f / static_cast<float>(k + 1));
                        rt->DrawBitmap(srcBmp_.Get(), fit, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &sr);
                    }
                }
            }
        }
        if (!didPreviewBlur) {
            rt->DrawBitmap(srcBmp_.Get(), fit, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &srcRectPx);
        }

        // 非裁剪态且非放大选区编辑态下，直接调用与导出 100% 共享的叠加绘制（点击波纹 + 按键 OSD + 独立摄像头画中画）
        if (!cropMode_ && !isZoomBoxEditVisible()) {
            drawEditorOverlaysD2D(rt, gfx().d2d.Get(), gfx().dwrite.Get(),
                                  proj_, activeCam, playSrcMs_, fit,
                                  camBmp_.Get(), static_cast<float>(camBmpW_), static_cast<float>(camBmpH_));
        }

        br->SetColor(colorFromRGB(0x2A2D38));
        rt->DrawRectangle(fit, br, 1.0f * d);
    }

    // 2) 裁剪画面 8 向交互框
    if (cropMode_) {
        float fw = fit.right - fit.left;
        float fh = fit.bottom - fit.top;
        float cx0 = fit.left + proj_.crop.left * fw;
        float cy0 = fit.top + proj_.crop.top * fh;
        float cx1 = fit.left + proj_.crop.right * fw;
        float cy1 = fit.top + proj_.crop.bottom * fh;
        br->SetColor(colorFromRGB(0x000000, 0.55f));
        rt->FillRectangle(D2D1::RectF(fit.left, fit.top, fit.right, cy0), br);
        rt->FillRectangle(D2D1::RectF(fit.left, cy1, fit.right, fit.bottom), br);
        rt->FillRectangle(D2D1::RectF(fit.left, cy0, cx0, cy1), br);
        rt->FillRectangle(D2D1::RectF(cx1, cy0, fit.right, cy1), br);

        br->SetColor(colorFromRGB(0x38BDF8));
        rt->DrawRectangle(D2D1::RectF(cx0, cy0, cx1, cy1), br, 2.0f * d);
        float xm = (cx0 + cx1) * 0.5f, ym = (cy0 + cy1) * 0.5f;
        const D2D1_POINT_2F pts[8] = {
            { cx0, cy0 }, { xm, cy0 }, { cx1, cy0 },
            { cx1, ym }, { cx1, cy1 }, { xm, cy1 },
            { cx0, cy1 }, { cx0, ym }
        };
        for (const auto& p : pts) {
            br->SetColor(colorFromRGB(0xFFFFFF));
            rt->FillEllipse(D2D1::Ellipse(p, 5.0f * d, 5.0f * d), br);
            br->SetColor(colorFromRGB(0x38BDF8));
            rt->DrawEllipse(D2D1::Ellipse(p, 5.0f * d, 5.0f * d), br, 1.8f * d);
        }
    }

    // 3) 暂停且选中运镜块时：1:1 复刻老大上传图 2 的可视化紫色 4 角可拖「放大选区框」
    if (isZoomBoxEditVisible()) {
        const auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
        D2D1_RECT_F b = currentZoomBoxScreenRect(fit);

        // 选区外四周半透明暗遮罩，清晰高亮待放大区域
        br->SetColor(colorFromRGB(0x000000, 0.48f));
        if (b.top > fit.top)       rt->FillRectangle(D2D1::RectF(fit.left, fit.top, fit.right, b.top), br);
        if (b.bottom < fit.bottom) rt->FillRectangle(D2D1::RectF(fit.left, b.bottom, fit.right, fit.bottom), br);
        if (b.left > fit.left)     rt->FillRectangle(D2D1::RectF(fit.left, b.top, b.left, b.bottom), br);
        if (b.right < fit.right)   rt->FillRectangle(D2D1::RectF(b.right, b.top, fit.right, b.bottom), br);

        // 紫色外框
        br->SetColor(colorFromRGB(0x8B7CFF));
        rt->DrawRectangle(b, br, 2.2f * d);

        // 4 个角点亮紫色圆柄 + 白边（拖动直接等比缩放选区并双向联动倍率滑块）
        const D2D1_POINT_2F corners[4] = {
            { b.left, b.top }, { b.right, b.top }, { b.right, b.bottom }, { b.left, b.bottom }
        };
        for (const auto& p : corners) {
            br->SetColor(colorFromRGB(0x8B7CFF));
            rt->FillEllipse(D2D1::Ellipse(p, 5.5f * d, 5.5f * d), br);
            br->SetColor(colorFromRGB(0xFFFFFF));
            rt->DrawEllipse(D2D1::Ellipse(p, 5.5f * d, 5.5f * d), br, 1.6f * d);
        }

        // 左上角深色圆角标签胶囊：「放大选区 · 跟随鼠标」或「放大选区」
        const wchar_t* tag = tr(z.followCursor ? StrId::EditorZoomBoxFollowTag : StrId::EditorZoomBoxTag);
        ComPtr<IDWriteTextLayout> tl;
        float tagW = 128.0f * d;
        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(tag, static_cast<UINT32>(wcslen(tag)), fmtSmall_.Get(),
                                                     400.0f * d, 24.0f * d, tl.GetAddressOf())) && tl) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) tagW = tm.widthIncludingTrailingWhitespace + 18.0f * d;
        }
        const float tagH = 24.0f * d;
        float tx0 = std::clamp(b.left, fit.left + 4.0f * d, std::max(fit.left + 4.0f * d, fit.right - tagW - 4.0f * d));
        float ty0 = b.top - tagH - 6.0f * d;
        if (ty0 < fit.top + 4.0f * d) ty0 = b.top + 8.0f * d;
        D2D1_RECT_F tagRc = D2D1::RectF(tx0, ty0, tx0 + tagW, ty0 + tagH);
        br->SetColor(colorFromRGB(0x181A20, 0.88f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(tagRc, 6.0f * d, 6.0f * d), br);
        br->SetColor(colorFromRGB(0x3B3F52, 0.9f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(tagRc, 6.0f * d, 6.0f * d), br, 1.0f * d);
        br->SetColor(colorFromRGB(0xF1F5F9));
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        rt->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), fmtSmall_.Get(), tagRc, br);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // 4) 顶部居中深色半透明 Toast 提示胶囊（避免与底栏嵌入式运镜控制条冲突）
    if (!toastText_.empty() && GetTickCount64() < toastUntil_) {
        ComPtr<IDWriteTextLayout> tl;
        float tw = 240.0f * d;
        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(toastText_.c_str(), static_cast<UINT32>(toastText_.size()), fmtUi_.Get(),
                                                     520.0f * d, 30.0f * d, tl.GetAddressOf())) && tl) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) tw = std::min(520.0f * d, tm.widthIncludingTrailingWhitespace + 28.0f * d);
        }
        float th = 32.0f * d;
        float x0 = (rcPreviewArea_.left + rcPreviewArea_.right - tw) * 0.5f;
        float y0 = rcPreviewArea_.top + 10.0f * d;
        D2D1_RECT_F trc = D2D1::RectF(x0, y0, x0 + tw, y0 + th);
        br->SetColor(colorFromRGB(0x181A20, 0.94f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(trc, 8.0f * d, 8.0f * d), br);
        br->SetColor(colorFromRGB(0x475569));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(trc, 8.0f * d, 8.0f * d), br, 1.0f * d);
        br->SetColor(colorFromRGB(0xFBBF24));
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        rt->DrawTextW(toastText_.c_str(), static_cast<UINT32>(toastText_.size()), fmtUi_.Get(), trc, br);
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void VideoEditorWindow::drawZoomControlStrip(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    if (cropMode_ || selTrack_ != TrackZoom || selIdx_ < 0 || selIdx_ >= static_cast<int>(proj_.zooms.size())) return;
    const auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
    const float d = dpi_;

    // 直接嵌入底栏的深色控制胶囊（1:1 复刻图 2 底栏样式）
    br->SetColor(colorFromRGB(0x181A20));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcZoomStrip_, 8.0f * d, 8.0f * d), br);
    br->SetColor(colorFromRGB(0x2F3545));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcZoomStrip_, 8.0f * d, 8.0f * d), br, 1.0f * d);

    // 1) 「倍率」+ 紫色滑块 + 「1.8×」
    br->SetColor(colorFromRGB(0x94A3B8));
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    rt->DrawTextW(tr(StrId::EditorScaleLbl), static_cast<UINT32>(wcslen(tr(StrId::EditorScaleLbl))), fmtSmall_.Get(),
                  D2D1::RectF(rcZoomStrip_.left + 10.0f * d, rcZoomStrip_.top, rcZoomScaleTrack_.left - 2.0f * d, rcZoomStrip_.bottom), br);

    float cy = (rcZoomScaleTrack_.top + rcZoomScaleTrack_.bottom) * 0.5f;
    float frac = std::clamp((z.scale - 1.1f) / (3.0f - 1.1f), 0.0f, 1.0f);
    float knobX = rcZoomScaleTrack_.left + frac * (rcZoomScaleTrack_.right - rcZoomScaleTrack_.left);
    br->SetColor(colorFromRGB(0x2A2F3D));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcZoomScaleTrack_.left, cy - 2.3f * d, rcZoomScaleTrack_.right, cy + 2.3f * d), 2.3f * d, 2.3f * d), br);
    br->SetColor(colorFromRGB(0x7C6FF6));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcZoomScaleTrack_.left, cy - 2.3f * d, knobX, cy + 2.3f * d), 2.3f * d, 2.3f * d), br);
    br->SetColor(colorFromRGB(0xF8FAFC));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 5.6f * d, 5.6f * d), br);
    br->SetColor(colorFromRGB(0x7C6FF6));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 5.6f * d, 5.6f * d), br, 1.7f * d);

    wchar_t sBuf[16]{};
    swprintf_s(sBuf, L"%.1f×", z.scale);
    br->SetColor(colorFromRGB(0xE2E8F0));
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    rt->DrawTextW(sBuf, static_cast<UINT32>(wcslen(sBuf)), fmtSmall_.Get(),
                  D2D1::RectF(rcZoomScaleTrack_.right + 2.0f * d, rcZoomStrip_.top, rcZoomFollowBtn_.left - 8.0f * d, rcZoomStrip_.bottom), br);

    // 竖向分隔线
    br->SetColor(colorFromRGB(0x2E3342));
    rt->DrawLine(D2D1::Point2F(rcZoomFollowBtn_.left - 5.0f * d, rcZoomStrip_.top + 7.0f * d),
                 D2D1::Point2F(rcZoomFollowBtn_.left - 5.0f * d, rcZoomStrip_.bottom - 7.0f * d), br, 1.0f * d);

    // 2) 「▸ 跟随鼠标」切换按钮
    br->SetColor(colorFromRGB(z.followCursor ? 0x2B2852 : (hoverZoomCtrl_ == 0 ? 0x2A2F3D : 0x20232D)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcZoomFollowBtn_, 6.0f * d, 6.0f * d), br);
    br->SetColor(colorFromRGB(z.followCursor ? 0x7C6FF6 : 0x334155));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcZoomFollowBtn_, 6.0f * d, 6.0f * d), br, 1.0f * d);
    drawEditorVectorIcon(rt, br, roundStroke_.Get(), rcZoomFollowBtn_.left + 13.0f * d,
                         (rcZoomFollowBtn_.top + rcZoomFollowBtn_.bottom) * 0.5f, 7, z.followCursor ? 0xC4B5FD : 0x94A3B8, d);
    br->SetColor(colorFromRGB(z.followCursor ? 0xF8FAFC : 0xCBD5E1));
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    rt->DrawTextW(tr(StrId::EditorFollowCursor), static_cast<UINT32>(wcslen(tr(StrId::EditorFollowCursor))), fmtSmall_.Get(),
                  D2D1::RectF(rcZoomFollowBtn_.left + 23.0f * d, rcZoomFollowBtn_.top, rcZoomFollowBtn_.right - 4.0f * d, rcZoomFollowBtn_.bottom), br);

    // 3) ⚙ 参数设置齿轮按钮
    br->SetColor(colorFromRGB(zoomPopoverOpen_ ? 0x2B2852 : (hoverZoomCtrl_ == 1 ? 0x2A2F3D : 0x20232D)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcZoomGearBtn_, 6.0f * d, 6.0f * d), br);
    br->SetColor(colorFromRGB(zoomPopoverOpen_ ? 0x7C6FF6 : 0x334155));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcZoomGearBtn_, 6.0f * d, 6.0f * d), br, 1.0f * d);
    drawEditorVectorIcon(rt, br, roundStroke_.Get(), (rcZoomGearBtn_.left + rcZoomGearBtn_.right) * 0.5f,
                         (rcZoomGearBtn_.top + rcZoomGearBtn_.bottom) * 0.5f, 6, zoomPopoverOpen_ ? 0xC4B5FD : 0xE2E8F0, d);
}

void VideoEditorWindow::drawSpeedControlStrip(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    if (cropMode_ || selTrack_ != TrackSpeed || selIdx_ < 0 || selIdx_ >= static_cast<int>(proj_.speeds.size())) return;
    const auto& sp = proj_.speeds[static_cast<size_t>(selIdx_)];
    const float d = dpi_;

    br->SetColor(colorFromRGB(0x181A20));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcSpeedStrip_, 8.0f * d, 8.0f * d), br);
    br->SetColor(colorFromRGB(0x2F3545));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcSpeedStrip_, 8.0f * d, 8.0f * d), br, 1.0f * d);

    br->SetColor(colorFromRGB(0x94A3B8));
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    rt->DrawTextW(tr(StrId::EditorSpeedLbl), static_cast<UINT32>(wcslen(tr(StrId::EditorSpeedLbl))), fmtSmall_.Get(),
                  D2D1::RectF(rcSpeedStrip_.left + 10.0f * d, rcSpeedStrip_.top, rcSpeedSliderTrack_.left - 2.0f * d, rcSpeedStrip_.bottom), br);

    float cy = (rcSpeedSliderTrack_.top + rcSpeedSliderTrack_.bottom) * 0.5f;
    float frac = sliderFracFromSpeed(sp.speed);
    float knobX = rcSpeedSliderTrack_.left + frac * (rcSpeedSliderTrack_.right - rcSpeedSliderTrack_.left);
    uint32_t accent = (sp.speed >= 1.0f) ? 0xF59E0B : 0x38BDF8;
    br->SetColor(colorFromRGB(0x2A2F3D));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcSpeedSliderTrack_.left, cy - 2.3f * d, rcSpeedSliderTrack_.right, cy + 2.3f * d), 2.3f * d, 2.3f * d), br);
    br->SetColor(colorFromRGB(accent));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcSpeedSliderTrack_.left, cy - 2.3f * d, knobX, cy + 2.3f * d), 2.3f * d, 2.3f * d), br);
    br->SetColor(colorFromRGB(0xF8FAFC));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 5.6f * d, 5.6f * d), br);
    br->SetColor(colorFromRGB(accent));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 5.6f * d, 5.6f * d), br, 1.7f * d);

    wchar_t sBuf[16]{};
    swprintf_s(sBuf, L"%.2g×", sp.speed);
    br->SetColor(colorFromRGB(0xFDE68A));
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    rt->DrawTextW(sBuf, static_cast<UINT32>(wcslen(sBuf)), fmtSmall_.Get(),
                  D2D1::RectF(rcSpeedSliderTrack_.right + 4.0f * d, rcSpeedStrip_.top, rcSpeedStrip_.right - 6.0f * d, rcSpeedStrip_.bottom), br);
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

void VideoEditorWindow::drawZoomSettingsPopover(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    if (!zoomPopoverOpen_ || cropMode_ || selTrack_ != TrackZoom || selIdx_ < 0) return;
    const float d = dpi_;
    // 缓动曲线 / 跟随平滑 / 运动模糊 都是"每个运镜自己的参数"，这里始终显示当前选中运镜的值
    const ZoomRegion* sz = (selIdx_ < static_cast<int>(proj_.zooms.size()))
                               ? &proj_.zooms[static_cast<size_t>(selIdx_)]
                               : nullptr;

    // 深色圆角参数卡片（4 行：缓动曲线 / 平滑衔接 / 跟随平滑 / 运动模糊）
    br->SetColor(colorFromRGB(0x1E2028, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcZoomPopover_, 10.0f * d, 10.0f * d), br);
    br->SetColor(colorFromRGB(0x363B4C));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcZoomPopover_, 10.0f * d, 10.0f * d), br, 1.0f * d);

    const float lx = rcZoomPopover_.left + 16.0f * d;

    // 行 1：FoxRec 非线性缓动曲线三选一（三次平滑 / 五次电影 / 弹簧）
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    br->SetColor(colorFromRGB(0xF1F5F9));
    rt->DrawTextW(tr(StrId::EditorCurveLbl), static_cast<UINT32>(wcslen(tr(StrId::EditorCurveLbl))), fmtUi_.Get(),
                  D2D1::RectF(lx, rcPopCurveBtns_[0].top, rcPopCurveBtns_[0].left - 6.0f * d, rcPopCurveBtns_[0].bottom), br);
    const StrId curveIds[3] = { StrId::EditorCurveCubic, StrId::EditorCurveQuintic, StrId::EditorCurveSpring };
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    for (int k = 0; k < 3; ++k) {
        bool active = (static_cast<int>(sz ? sz->easing : ZoomEasingMode::Cubic) == k);
        bool hov = (hoverCurveBtn_ == k);
        br->SetColor(colorFromRGB(active ? 0x7C6FF6 : (hov ? 0x2F3545 : 0x252834)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcPopCurveBtns_[k], 6.0f * d, 6.0f * d), br);
        br->SetColor(colorFromRGB(active ? 0xA78BFA : 0x363B4C));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcPopCurveBtns_[k], 6.0f * d, 6.0f * d), br, 1.0f * d);
        br->SetColor(colorFromRGB(active ? 0xFFFFFF : 0xCBD5E1));
        const wchar_t* lbl = tr(curveIds[k]);
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fmtSmall_.Get(), rcPopCurveBtns_[k], br);
    }

    // 行 2：平滑衔接 + 副标题「相邻镜头直连平移」 + 紫色 Toggle 开关
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    br->SetColor(colorFromRGB(0xF1F5F9));
    rt->DrawTextW(tr(StrId::EditorSmoothConnect), static_cast<UINT32>(wcslen(tr(StrId::EditorSmoothConnect))), fmtUi_.Get(),
                  D2D1::RectF(lx, rcPopSmoothToggle_.top - 2.0f * d, lx + 74.0f * d, rcPopSmoothToggle_.bottom + 2.0f * d), br);
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    br->SetColor(colorFromRGB(0x94A3B8));
    rt->DrawTextW(tr(StrId::EditorSmoothConnectDesc), static_cast<UINT32>(wcslen(tr(StrId::EditorSmoothConnectDesc))), fmtSmall_.Get(),
                  D2D1::RectF(lx + 72.0f * d, rcPopSmoothToggle_.top - 2.0f * d, rcPopSmoothToggle_.left - 8.0f * d, rcPopSmoothToggle_.bottom + 2.0f * d), br);

    float th = rcPopSmoothToggle_.bottom - rcPopSmoothToggle_.top;
    br->SetColor(colorFromRGB(proj_.zoomSmoothConnect ? 0x7C6FF6 : 0x334155));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcPopSmoothToggle_, th * 0.5f, th * 0.5f), br);
    float knobR = th * 0.5f - 2.5f * d;
    float kx = proj_.zoomSmoothConnect ? (rcPopSmoothToggle_.right - th * 0.5f) : (rcPopSmoothToggle_.left + th * 0.5f);
    br->SetColor(colorFromRGB(0xFFFFFF));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (rcPopSmoothToggle_.top + rcPopSmoothToggle_.bottom) * 0.5f), knobR, knobR), br);

    // 通用行滑块绘制（行 3 跟随平滑 & 行 4 运动模糊）
    auto drawParamSlider = [&](const wchar_t* label, const D2D1_RECT_F& trk, float val01) {
        float cy = (trk.top + trk.bottom) * 0.5f;
        br->SetColor(colorFromRGB(0xE2E8F0));
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmtUi_.Get(),
                      D2D1::RectF(lx, trk.top - 2.0f * d, trk.left - 6.0f * d, trk.bottom + 2.0f * d), br);

        float v = std::clamp(val01, 0.0f, 1.0f);
        float px = trk.left + v * (trk.right - trk.left);
        br->SetColor(colorFromRGB(0x2F3444));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trk.left, cy - 2.5f * d, trk.right, cy + 2.5f * d), 2.5f * d, 2.5f * d), br);
        br->SetColor(colorFromRGB(0x7C6FF6));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trk.left, cy - 2.5f * d, px, cy + 2.5f * d), 2.5f * d, 2.5f * d), br);
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, cy), 6.2f * d, 6.2f * d), br);
        br->SetColor(colorFromRGB(0x7C6FF6));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(px, cy), 6.2f * d, 6.2f * d), br, 1.8f * d);

        wchar_t pbuf[16]{};
        swprintf_s(pbuf, L"%d%%", static_cast<int>(std::lround(v * 100.0f)));
        br->SetColor(colorFromRGB(0xCBD5E1));
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        rt->DrawTextW(pbuf, static_cast<UINT32>(wcslen(pbuf)), fmtSmall_.Get(),
                      D2D1::RectF(trk.right + 6.0f * d, trk.top - 2.0f * d, rcZoomPopover_.right - 16.0f * d, trk.bottom + 2.0f * d), br);
    };
    drawParamSlider(tr(StrId::EditorFollowSmooth), rcPopFollowTrack_, sz ? sz->followSmooth : proj_.zoomFollowSmooth);
    // 运动模糊是"每个运镜各自的参数"：这里显示/编辑的始终是当前选中运镜自己的值（不再是全局共享）
    const float selBlur = (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size()))
                              ? proj_.zooms[static_cast<size_t>(selIdx_)].motionBlur
                              : proj_.zoomMotionBlur;
    drawParamSlider(tr(StrId::EditorMotionBlur),   rcPopBlurTrack_,   selBlur);
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

void VideoEditorWindow::drawOverlayPopover(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    if (!overlayPopoverOpen_) return;
    const float d = dpi_;
    const bool hasCam = !proj_.camMp4Path.empty();

    br->SetColor(colorFromRGB(0x1E2028, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcOverlayPopover_, 10.0f * d, 10.0f * d), br);
    br->SetColor(colorFromRGB(0x363B4C));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcOverlayPopover_, 10.0f * d, 10.0f * d), br, 1.0f * d);

    const float lx = rcOverlayPopover_.left + 16.0f * d;
    auto drawToggleRow = [&](const wchar_t* label, const D2D1_RECT_F& tg, bool on, uint32_t onCol) {
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        br->SetColor(colorFromRGB(0xF1F5F9));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmtUi_.Get(),
                      D2D1::RectF(lx, tg.top - 2.0f * d, tg.left - 8.0f * d, tg.bottom + 2.0f * d), br);
        float th = tg.bottom - tg.top;
        br->SetColor(colorFromRGB(on ? onCol : 0x334155));
        rt->FillRoundedRectangle(D2D1::RoundedRect(tg, th * 0.5f, th * 0.5f), br);
        float kx = on ? (tg.right - th * 0.5f) : (tg.left + th * 0.5f);
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (tg.top + tg.bottom) * 0.5f), th * 0.5f - 2.4f * d, th * 0.5f - 2.4f * d), br);
    };

    drawToggleRow(tr(StrId::EditorClickRipples), rcOvRippleToggle_, proj_.showClickRipples, 0x38BDF8);
    drawToggleRow(tr(StrId::EditorKeyOsd),       rcOvKeyOsdToggle_, proj_.showKeyOsd,       0x38BDF8);

    if (hasCam) {
        br->SetColor(colorFromRGB(0x2E3342));
        rt->DrawLine(D2D1::Point2F(lx, rcOverlayPopover_.top + 86.0f * d),
                     D2D1::Point2F(rcOverlayPopover_.right - 16.0f * d, rcOverlayPopover_.top + 86.0f * d), br, 1.0f * d);

        drawToggleRow(tr(StrId::EditorCamShow),      rcOvCamShowToggle_,   proj_.camOverlay.enabled,          0x7C6FF6);
        drawToggleRow(tr(StrId::EditorCamMirror),    rcOvCamMirrorToggle_, proj_.camOverlay.mirror,           0x7C6FF6);
        drawToggleRow(tr(StrId::EditorCamAutoAvoid), rcOvCamAvoidToggle_,  proj_.camOverlay.autoShrinkOnZoom, 0x7C6FF6);

        // 8 方位吸附九宫格（外圈 8 格）
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        br->SetColor(colorFromRGB(0xE2E8F0));
        rt->DrawTextW(tr(StrId::EditorCamPosLbl), static_cast<UINT32>(wcslen(tr(StrId::EditorCamPosLbl))), fmtUi_.Get(),
                      D2D1::RectF(lx, rcOvCamPosBtns_[0].top, rcOvCamPosBtns_[0].left - 6.0f * d, rcOvCamPosBtns_[4].bottom), br);
        const wchar_t* posGlyphs[8] = { L"↖", L"↑", L"↗", L"→", L"↘", L"↓", L"↙", L"←" };
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        for (int k = 0; k < 8; ++k) {
            bool active = (proj_.camOverlay.position == k);
            br->SetColor(colorFromRGB(active ? 0x7C6FF6 : 0x252834));
            rt->FillRoundedRectangle(D2D1::RoundedRect(rcOvCamPosBtns_[k], 4.0f * d, 4.0f * d), br);
            br->SetColor(colorFromRGB(active ? 0xA78BFA : 0x363B4C));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcOvCamPosBtns_[k], 4.0f * d, 4.0f * d), br, 1.0f * d);
            br->SetColor(colorFromRGB(active ? 0xFFFFFF : 0x94A3B8));
            rt->DrawTextW(posGlyphs[k], 1, fmtSmall_.Get(), rcOvCamPosBtns_[k], br);
        }

        // 摄像头大小滑块
        float cy = (rcOvCamSizeTrack_.top + rcOvCamSizeTrack_.bottom) * 0.5f;
        br->SetColor(colorFromRGB(0xE2E8F0));
        fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rt->DrawTextW(tr(StrId::EditorCamSizeLbl), static_cast<UINT32>(wcslen(tr(StrId::EditorCamSizeLbl))), fmtUi_.Get(),
                      D2D1::RectF(lx, rcOvCamSizeTrack_.top - 2.0f * d, rcOvCamSizeTrack_.left - 6.0f * d, rcOvCamSizeTrack_.bottom + 2.0f * d), br);
        float frac = std::clamp((proj_.camOverlay.sizeRatio - 0.12f) / (0.36f - 0.12f), 0.0f, 1.0f);
        float px = rcOvCamSizeTrack_.left + frac * (rcOvCamSizeTrack_.right - rcOvCamSizeTrack_.left);
        br->SetColor(colorFromRGB(0x2F3444));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcOvCamSizeTrack_.left, cy - 2.5f * d, rcOvCamSizeTrack_.right, cy + 2.5f * d), 2.5f * d, 2.5f * d), br);
        br->SetColor(colorFromRGB(0x7C6FF6));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rcOvCamSizeTrack_.left, cy - 2.5f * d, px, cy + 2.5f * d), 2.5f * d, 2.5f * d), br);
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, cy), 6.0f * d, 6.0f * d), br);
        br->SetColor(colorFromRGB(0x7C6FF6));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(px, cy), 6.0f * d, 6.0f * d), br, 1.8f * d);

        wchar_t pbuf[16]{};
        swprintf_s(pbuf, L"%d%%", static_cast<int>(std::lround(proj_.camOverlay.sizeRatio * 100.0f)));
        br->SetColor(colorFromRGB(0xCBD5E1));
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        rt->DrawTextW(pbuf, static_cast<UINT32>(wcslen(pbuf)), fmtSmall_.Get(),
                      D2D1::RectF(rcOvCamSizeTrack_.right + 6.0f * d, rcOvCamSizeTrack_.top - 2.0f * d, rcOverlayPopover_.right - 16.0f * d, rcOvCamSizeTrack_.bottom + 2.0f * d), br);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void VideoEditorWindow::drawTimeline(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    const float d = dpi_;

    if (stripBmpsDirty_) {
        stripBmpsDirty_ = false;
        stripBmps_.clear();
        std::lock_guard<std::mutex> lk(stripMu_);
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        for (const auto& img : filmstrip_) {
            ComPtr<ID2D1Bitmap> b;
            if (!img.empty() && SUCCEEDED(rt->CreateBitmap(
                    D2D1::SizeU(static_cast<UINT32>(img.width), static_cast<UINT32>(img.height)),
                    img.pixels.data(), static_cast<UINT32>(img.stride()), bp, b.GetAddressOf()))) {
                stripBmps_.push_back(std::move(b));
            }
        }
    }

    const float laneL = rcThumbLane_.left;
    const float laneR = rcThumbLane_.right;

    // 1) 视频胶片缩略图轨 + 首尾修剪蓝柄 + 中间删减段（严格裁剪在视口左右边界内，防止放大后溢出）
    br->SetColor(colorFromRGB(0x1E2028));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcThumbLane_, 6.0f * d, 6.0f * d), br);

    // 2) 运镜轨 / 变速轨底座（先画底座，再开 clip 绘制缩放后的内容，保证圆角边框干净）
    auto drawLaneBg = [&](const D2D1_RECT_F& lr, const wchar_t* tag, bool emptyHint) {
        br->SetColor(colorFromRGB(0x1B1D24));
        rt->FillRoundedRectangle(D2D1::RoundedRect(lr, 5.0f * d, 5.0f * d), br);
        br->SetColor(colorFromRGB(0x2A2D38));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(lr, 5.0f * d, 5.0f * d), br, 1.0f * d);
        if (emptyHint) {
            fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            br->SetColor(colorFromRGB(0x64748B));
            rt->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), fmtSmall_.Get(), lr, br);
            fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    };
    drawLaneBg(rcZoomLane_, tr(StrId::EditorZoomHint), proj_.zooms.empty());
    drawLaneBg(rcSpeedLane_, tr(StrId::EditorSpeed), proj_.speeds.empty());

    rt->PushAxisAlignedClip(
        D2D1::RectF(laneL, rcThumbLane_.top - 6.0f * d, laneR, rcSpeedLane_.bottom + 4.0f * d),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (!stripBmps_.empty() && proj_.sourceDurationMs > 0) {
        const double segDur = static_cast<double>(proj_.sourceDurationMs) / static_cast<double>(stripBmps_.size());
        for (size_t i = 0; i < stripBmps_.size(); ++i) {
            float sx0 = sourceMsToX(static_cast<int64_t>(std::llround(static_cast<double>(i) * segDur)));
            float sx1 = sourceMsToX(static_cast<int64_t>(std::llround(static_cast<double>(i + 1) * segDur)));
            if (sx1 < laneL || sx0 > laneR) continue;
            D2D1_RECT_F trc = D2D1::RectF(sx0, rcThumbLane_.top + 2.0f * d,
                                          sx1, rcThumbLane_.bottom - 2.0f * d);
            rt->DrawBitmap(stripBmps_[i].Get(), trc);
        }
    }

    float trimLx = sourceMsToX(proj_.trimStartMs);
    float trimRx = sourceMsToX(proj_.trimEndMs);
    float visTrimL = std::clamp(trimLx, laneL, laneR);
    float visTrimR = std::clamp(trimRx, laneL, laneR);
    br->SetColor(colorFromRGB(0x000000, 0.65f));
    if (visTrimL > laneL) rt->FillRectangle(D2D1::RectF(laneL, rcThumbLane_.top, visTrimL, rcThumbLane_.bottom), br);
    if (visTrimR < laneR) rt->FillRectangle(D2D1::RectF(visTrimR, rcThumbLane_.top, laneR, rcThumbLane_.bottom), br);

    for (int i = 0; i < static_cast<int>(proj_.cutRanges.size()); ++i) {
        float x0 = sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].startMs);
        float x1 = std::max(x0 + 12.0f * d, sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].endMs));
        if (x1 < laneL - 6.0f * d || x0 > laneR + 6.0f * d) continue;
        bool sel = (selTrack_ == TrackCut && selIdx_ == i);
        D2D1_RECT_F cr = D2D1::RectF(x0, rcThumbLane_.top + 2.0f * d, x1, rcThumbLane_.bottom - 2.0f * d);
        br->SetColor(colorFromRGB(0xEF4444, sel ? 0.56f : 0.40f));
        rt->FillRectangle(cr, br);
        br->SetColor(colorFromRGB(sel ? 0xFFFFFF : 0xF87171));
        rt->DrawRectangle(cr, br, sel ? 1.8f * d : 1.2f * d);
        D2D1_RECT_F cl = D2D1::RectF(x0 - 3.5f * d, cr.top, x0 + 3.5f * d, cr.bottom);
        D2D1_RECT_F ch = D2D1::RectF(x1 - 3.5f * d, cr.top, x1 + 3.5f * d, cr.bottom);
        br->SetColor(colorFromRGB(0xEF4444));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cl, 2.5f * d, 2.5f * d), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(ch, 2.5f * d, 2.5f * d), br);
        br->SetColor(colorFromRGB(0xFFFFFF, 0.9f));
        rt->DrawLine(D2D1::Point2F(x0, cr.top + 9.0f * d), D2D1::Point2F(x0, cr.bottom - 9.0f * d), br, 1.3f * d);
        rt->DrawLine(D2D1::Point2F(x1, cr.top + 9.0f * d), D2D1::Point2F(x1, cr.bottom - 9.0f * d), br, 1.3f * d);
    }

    if (visTrimR > visTrimL) {
        br->SetColor(colorFromRGB(0x3B82F6));
        rt->DrawRectangle(D2D1::RectF(visTrimL, rcThumbLane_.top, visTrimR, rcThumbLane_.bottom), br, 2.0f * d);
    }
    if (trimLx >= laneL - 6.0f * d && trimLx <= laneR + 6.0f * d) {
        br->SetColor(colorFromRGB(0x3B82F6));
        D2D1_RECT_F hL = D2D1::RectF(trimLx - 5.0f * d, rcThumbLane_.top, trimLx + 5.0f * d, rcThumbLane_.bottom);
        rt->FillRoundedRectangle(D2D1::RoundedRect(hL, 4.0f * d, 4.0f * d), br);
        br->SetColor(colorFromRGB(0xFFFFFF, 0.85f));
        rt->DrawLine(D2D1::Point2F(trimLx, rcThumbLane_.top + 12.0f * d), D2D1::Point2F(trimLx, rcThumbLane_.bottom - 12.0f * d), br, 1.5f * d);
    }
    if (trimRx >= laneL - 6.0f * d && trimRx <= laneR + 6.0f * d) {
        br->SetColor(colorFromRGB(0x3B82F6));
        D2D1_RECT_F hR = D2D1::RectF(trimRx - 5.0f * d, rcThumbLane_.top, trimRx + 5.0f * d, rcThumbLane_.bottom);
        rt->FillRoundedRectangle(D2D1::RoundedRect(hR, 4.0f * d, 4.0f * d), br);
        br->SetColor(colorFromRGB(0xFFFFFF, 0.85f));
        rt->DrawLine(D2D1::Point2F(trimRx, rcThumbLane_.top + 12.0f * d), D2D1::Point2F(trimRx, rcThumbLane_.bottom - 12.0f * d), br, 1.5f * d);
    }

    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    // 运镜块（紫色圆角 + 倍率文字 + 右侧快捷 × 删除；离屏剔除保 60fps）
    for (int i = 0; i < static_cast<int>(proj_.zooms.size()); ++i) {
        const auto& z = proj_.zooms[static_cast<size_t>(i)];
        float x0 = sourceMsToX(z.startMs);
        float x1 = std::max(x0 + 14.0f * d, sourceMsToX(z.endMs));
        if (x1 < laneL || x0 > laneR) continue;
        D2D1_RECT_F r = D2D1::RectF(x0, rcZoomLane_.top + 2.0f * d, x1, rcZoomLane_.bottom - 2.0f * d);
        bool sel = (selTrack_ == TrackZoom && selIdx_ == i);
        br->SetColor(colorFromRGB(z.isSuggestion ? 0x0EA5E9 : 0x7C6FF6, z.isSuggestion ? 0.65f : 0.92f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f * d, 5.0f * d), br);
        br->SetColor(colorFromRGB(sel ? 0xFFFFFF : (z.isSuggestion ? 0x38BDF8 : 0xC4B5FD)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 5.0f * d, 5.0f * d), br, sel ? 1.8f * d : 1.0f * d);
        wchar_t lbl[32]{};
        if (z.isSuggestion) swprintf_s(lbl, tr(StrId::EditorZoomAutoFmt), z.scale);
        else if (z.followCursor) swprintf_s(lbl, tr(StrId::EditorZoomFollowFmt), z.scale);
        else swprintf_s(lbl, L"%.1f×", z.scale);
        float visL = std::max(x0, laneL);
        float visR = std::min(x1, laneR);
        float visW = visR - visL;
        bool showCloseX = (x1 <= laneR + 1.0f && visW >= 48.0f * d);
        D2D1_RECT_F trc = showCloseX
            ? D2D1::RectF(visL + 6.0f * d, r.top, x1 - 20.0f * d, r.bottom)
            : D2D1::RectF(visL, r.top, visR, r.bottom);
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fmtSmall_.Get(), trc, br);
        if (showCloseX) {
            float xx = r.right - 12.0f * d;
            float xy = (r.top + r.bottom) * 0.5f;
            float xr = 3.2f * d;
            br->SetColor(colorFromRGB(0xFFFFFF, 0.85f));
            rt->DrawLine(D2D1::Point2F(xx - xr, xy - xr), D2D1::Point2F(xx + xr, xy + xr), br, 1.4f * d, roundStroke_.Get());
            rt->DrawLine(D2D1::Point2F(xx + xr, xy - xr), D2D1::Point2F(xx - xr, xy + xr), br, 1.4f * d, roundStroke_.Get());
        }
    }

    // 变速块（与运镜块视觉统一：右侧同样提供快捷 × 关闭删除按钮；离屏剔除）
    for (int i = 0; i < static_cast<int>(proj_.speeds.size()); ++i) {
        const auto& sp = proj_.speeds[static_cast<size_t>(i)];
        float x0 = sourceMsToX(sp.startMs);
        float x1 = std::max(x0 + 14.0f * d, sourceMsToX(sp.endMs));
        if (x1 < laneL || x0 > laneR) continue;
        D2D1_RECT_F r = D2D1::RectF(x0, rcSpeedLane_.top + 2.0f * d, x1, rcSpeedLane_.bottom - 2.0f * d);
        bool sel = (selTrack_ == TrackSpeed && selIdx_ == i);
        uint32_t c = (sp.speed >= 1.0f) ? 0xD97706 : 0x0891B2;
        br->SetColor(colorFromRGB(c, 0.88f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f * d, 5.0f * d), br);
        br->SetColor(colorFromRGB(sel ? 0xFFFFFF : 0xFDE68A));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 5.0f * d, 5.0f * d), br, sel ? 1.8f * d : 1.0f * d);
        wchar_t lbl[48]{};
        swprintf_s(lbl, tr(StrId::EditorSpeedFmt), sp.speed);
        float visL = std::max(x0, laneL);
        float visR = std::min(x1, laneR);
        float visW = visR - visL;
        bool showCloseX = (x1 <= laneR + 1.0f && visW >= 48.0f * d);
        D2D1_RECT_F trc = showCloseX
            ? D2D1::RectF(visL + 6.0f * d, r.top, x1 - 20.0f * d, r.bottom)
            : D2D1::RectF(visL, r.top, visR, r.bottom);
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fmtSmall_.Get(), trc, br);
        if (showCloseX) {
            float xx = r.right - 12.0f * d;
            float xy = (r.top + r.bottom) * 0.5f;
            float xr = 3.2f * d;
            br->SetColor(colorFromRGB(0xFFFFFF, 0.85f));
            rt->DrawLine(D2D1::Point2F(xx - xr, xy - xr), D2D1::Point2F(xx + xr, xy + xr), br, 1.4f * d, roundStroke_.Get());
            rt->DrawLine(D2D1::Point2F(xx + xr, xy - xr), D2D1::Point2F(xx - xr, xy + xr), br, 1.4f * d, roundStroke_.Get());
        }
    }
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    // 贯穿 3 轨的白色播放头（直接按源时间 playSrcMs_ 定位，放大后仅在可视范围内绘制）
    float headX = sourceMsToX(playSrcMs_);
    if (headX >= laneL - 6.0f * d && headX <= laneR + 6.0f * d) {
        br->SetColor(colorFromRGB(0xFFFFFF));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(headX - 5.0f * d, rcThumbLane_.top - 4.0f * d,
                                                               headX + 5.0f * d, rcThumbLane_.top + 3.0f * d), 2.5f * d, 2.5f * d), br);
        rt->DrawLine(D2D1::Point2F(headX, rcThumbLane_.top), D2D1::Point2F(headX, rcSpeedLane_.bottom + 2.0f * d), br, 2.0f * d);
    }

    rt->PopAxisAlignedClip();

    // 3) 底部时间轴视口导航行（未放大时显示淡灰提示；滚轮放大后亮起可拖滚动条 + 鲜明「XX× · 重置」胶囊按钮）
    if (timelineZoom_ > 1.001) {
        const float sr = (rcTimelineScrollTrack_.bottom - rcTimelineScrollTrack_.top) * 0.5f;
        br->SetColor(colorFromRGB(0x1B1D24));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcTimelineScrollTrack_, sr, sr), br);
        br->SetColor(colorFromRGB(0x2A2D38));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcTimelineScrollTrack_, sr, sr), br, 0.8f * d);

        D2D1_RECT_F thumbRc = currentTimelineScrollThumbRect();
        const bool scrollHot = (dragOp_ == DragTimelineScroll || hoverTimelineScroll_);
        br->SetColor(colorFromRGB(scrollHot ? 0x38BDF8 : 0x475569));
        rt->FillRoundedRectangle(D2D1::RoundedRect(thumbRc, sr, sr), br);

        // 鲜明青蓝胶囊按钮：点击一键重置 1.0× 全览
        br->SetColor(colorFromRGB(hoverTimelineReset_ ? 0x0E4168 : 0x0C2D48));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcTimelineResetBtn_, 10.0f * d, 10.0f * d), br);
        br->SetColor(colorFromRGB(hoverTimelineReset_ ? 0x7DD3FC : 0x38BDF8));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcTimelineResetBtn_, 10.0f * d, 10.0f * d), br, 1.2f * d);

        wchar_t resetLbl[48]{};
        if (timelineZoom_ >= 10.0) swprintf_s(resetLbl, tr(StrId::EditorTimelineResetIntFmt), timelineZoom_);
        else swprintf_s(resetLbl, tr(StrId::EditorTimelineResetFmt), timelineZoom_);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        br->SetColor(colorFromRGB(0xE0F2FE));
        rt->DrawTextW(resetLbl, static_cast<UINT32>(wcslen(resetLbl)), fmtSmall_.Get(), rcTimelineResetBtn_, br);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        const wchar_t* hint = tr(StrId::EditorTimelineZoomHint);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        br->SetColor(colorFromRGB(0x64748B, 0.78f));
        rt->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), fmtSmall_.Get(), rcTimelineNav_, br);
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void VideoEditorWindow::drawBottomBar(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    const float d = dpi_;
    br->SetColor(colorFromRGB(0x111216));
    rt->FillRectangle(rcBottomBar_, br);
    br->SetColor(colorFromRGB(0x262934));
    rt->DrawLine(D2D1::Point2F(0.0f, rcBottomBar_.top), D2D1::Point2F(rcBottomBar_.right, rcBottomBar_.top), br, 1.0f * d);

    br->SetColor(colorFromRGB(hoverBtn_ == BbPlay ? 0x262934 : 0x1B1D24));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcBotBtns_[BbPlay], 7.0f * d, 7.0f * d), br);
    drawEditorVectorIcon(rt, br, roundStroke_.Get(),
                         (rcBotBtns_[BbPlay].left + rcBotBtns_[BbPlay].right) * 0.5f,
                         (rcBotBtns_[BbPlay].top + rcBotBtns_[BbPlay].bottom) * 0.5f,
                         playing_ ? 1 : 0, 0xF8FAFC, d);

    const bool hasZoomSel = (!cropMode_ && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size()));
    const bool hasSpeedSel = (!cropMode_ && selTrack_ == TrackSpeed && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.speeds.size()));
    const float timeRight = hasZoomSel ? (rcZoomStrip_.left - 8.0f * d)
        : (hasSpeedSel ? (rcSpeedStrip_.left - 8.0f * d) : (rcBotBtns_[BbOverlay].left - 8.0f * d));

    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    int64_t curOutMs = mapSourceMsToOutputMs(segs_, playSrcMs_);
    std::wstring timeStr = formatClockMs(curOutMs) + L" / " + formatClockMs(outDurationMs_);
    D2D1_RECT_F timeRc = D2D1::RectF(rcBotBtns_[BbPlay].right + 8.0f * d, rcBottomBar_.top,
                                     std::max(rcBotBtns_[BbPlay].right + 60.0f * d, timeRight), rcBottomBar_.bottom);
    br->SetColor(colorFromRGB(0xCBD5E1));
    rt->DrawTextW(timeStr.c_str(), static_cast<UINT32>(timeStr.size()), fmtUi_.Get(), timeRc, br);

    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    auto drawBtn = [&](int id, const wchar_t* label, uint32_t bgRgb, uint32_t bdRgb, uint32_t fgRgb) {
        br->SetColor(colorFromRGB(bgRgb));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcBotBtns_[id], 7.0f * d, 7.0f * d), br);
        if (bdRgb != 0) {
            br->SetColor(colorFromRGB(bdRgb));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcBotBtns_[id], 7.0f * d, 7.0f * d), br, 1.0f * d);
        }
        br->SetColor(colorFromRGB(fgRgb));
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmtUi_.Get(), rcBotBtns_[id], br);
    };

    const bool ovActive = overlayPopoverOpen_ || proj_.showClickRipples || proj_.showKeyOsd || (proj_.camOverlay.enabled && !proj_.camMp4Path.empty());
    drawBtn(BbOverlay,  tr(StrId::EditorOverlayBtn), overlayPopoverOpen_ ? 0x2B2852 : (hoverBtn_ == BbOverlay ? 0x334155 : 0x1F222C),
            ovActive ? 0x38BDF8 : 0x334155, ovActive ? 0x7DD3FC : 0xE2E8F0);
    drawBtn(BbCut,      tr(StrId::EditorAddCut),   hoverBtn_ == BbCut ? 0x334155 : 0x1F222C, 0x334155, 0xE2E8F0);
    drawBtn(BbCrop,     tr(StrId::EditorCrop),     cropMode_ ? 0x0284C7 : (hoverBtn_ == BbCrop ? 0x334155 : 0x1F222C),
            cropMode_ ? 0x38BDF8 : 0x334155, 0xFFFFFF);
    drawBtn(BbSpeed,    tr(StrId::EditorSpeed),    hoverBtn_ == BbSpeed ? 0x334155 : 0x1F222C, 0x334155, 0xFCD34D);
    drawBtn(BbAutoZoom, tr(StrId::EditorAutoZoom), hoverBtn_ == BbAutoZoom ? 0x3730A3 : 0x26263A, 0x6366F1, 0xC7D2FE);
    drawBtn(BbAddZoom,  tr(StrId::EditorAddZoom),  hoverBtn_ == BbAddZoom ? 0x4F46E5 : 0x7C6FF6, 0, 0xFFFFFF);

    auto drawVecIconBtn = [&](int id, int iconKind, uint32_t bgRgb, uint32_t bdRgb, uint32_t fgRgb) {
        br->SetColor(colorFromRGB(bgRgb));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcBotBtns_[id], 7.0f * d, 7.0f * d), br);
        br->SetColor(colorFromRGB(bdRgb));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcBotBtns_[id], 7.0f * d, 7.0f * d), br, 1.0f * d);
        drawEditorVectorIcon(rt, br, roundStroke_.Get(),
                             (rcBotBtns_[id].left + rcBotBtns_[id].right) * 0.5f,
                             (rcBotBtns_[id].top + rcBotBtns_[id].bottom) * 0.5f,
                             iconKind, fgRgb, d);
    };
    drawVecIconBtn(BbOpenDir,  2, hoverBtn_ == BbOpenDir  ? 0x2A2D38 : 0x1B1D24, 0x2F3340, 0xE2E8F0);
    drawVecIconBtn(BbSaveAs,   3, hoverBtn_ == BbSaveAs   ? 0x2A2D38 : 0x1B1D24, 0x2F3340, 0xE2E8F0);
    drawVecIconBtn(BbExport,   4, hoverBtn_ == BbExport   ? 0x0369A1 : 0x1B1D24, 0x38BDF8, hoverBtn_ == BbExport ? 0xFFFFFF : 0x38BDF8);
    drawVecIconBtn(BbCopyFile, 5, hoverBtn_ == BbCopyFile ? 0x2A2D38 : 0x1B1D24, 0x2F3340, 0xE2E8F0);
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

// 导出进度浮层：深炭黑圆角卡片 + 进度条 + 取消按钮（全程可见、可随时取消回剪辑界面）
void VideoEditorWindow::drawExportProgress(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    if (!exporting_.load()) {
        rcExportCard_ = D2D1::RectF();
        rcExportCancel_ = D2D1::RectF();
        return;
    }
    const float d = dpi_;
    const float cardW = std::min(420.0f * d, std::max(240.0f * d, (rcPreviewArea_.right - rcPreviewArea_.left) - 32.0f * d));
    const float cardH = 94.0f * d;
    const float cx = (rcPreviewArea_.left + rcPreviewArea_.right) * 0.5f;
    const float cy = (rcPreviewArea_.top + rcPreviewArea_.bottom) * 0.5f;
    rcExportCard_ = D2D1::RectF(cx - cardW * 0.5f, cy - cardH * 0.5f, cx + cardW * 0.5f, cy + cardH * 0.5f);

    const float padX = 20.0f * d;
    const float btnW = 64.0f * d;
    const float btnH = 28.0f * d;
    rcExportCancel_ = D2D1::RectF(rcExportCard_.right - padX - btnW, rcExportCard_.top + 14.0f * d,
                                  rcExportCard_.right - padX, rcExportCard_.top + 14.0f * d + btnH);

    // 卡片底与描边（统一深色主题，同所有自绘弹窗）
    br->SetColor(colorFromRGB(0x1E2028, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcExportCard_, 12.0f * d, 12.0f * d), br);
    br->SetColor(colorFromRGB(0x334155));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcExportCard_, 12.0f * d, 12.0f * d), br, 1.0f * d);

    // 标题：正在导出 MP4… 76% / 正在取消…
    const int pct = std::clamp(exportPct_.load(), 0, 100);
    const bool cancelling = exportCancel_.load();
    std::wstring title;
    if (cancelling) {
        title = tr(StrId::EditorExportCancelling);
    } else {
        title = std::wstring(tr(StrId::EditorExporting)) + L" " + (exportIsGif_ ? L"GIF" : L"MP4") + L"…  " +
                std::to_wstring(pct) + L"%";
    }
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    br->SetColor(colorFromRGB(0xF1F5F9));
    rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), fmtUi_.Get(),
                  D2D1::RectF(rcExportCard_.left + padX, rcExportCard_.top + 14.0f * d,
                              rcExportCancel_.left - 10.0f * d, rcExportCard_.top + 14.0f * d + btnH),
                  br);

    // 取消按钮（可点即取消；取消中置灰不可重复点）
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    br->SetColor(colorFromRGB(cancelling ? 0x232630 : (hoverExportCancel_ ? 0x3A4150 : 0x2A2F3D)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcExportCancel_, 7.0f * d, 7.0f * d), br);
    br->SetColor(colorFromRGB(0x475569));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcExportCancel_, 7.0f * d, 7.0f * d), br, 1.0f * d);
    br->SetColor(colorFromRGB(cancelling ? 0x64748B : 0xE2E8F0));
    rt->DrawTextW(tr(StrId::BtnCancel), static_cast<UINT32>(wcslen(tr(StrId::BtnCancel))), fmtUi_.Get(), rcExportCancel_, br);

    // 进度条：底槽 + 进度填充（靛紫强调色，圆头）
    const D2D1_RECT_F track = D2D1::RectF(rcExportCard_.left + padX, rcExportCard_.bottom - 30.0f * d,
                                          rcExportCard_.right - padX, rcExportCard_.bottom - 22.0f * d);
    const float trackH = track.bottom - track.top;
    br->SetColor(colorFromRGB(0x2F3444));
    rt->FillRoundedRectangle(D2D1::RoundedRect(track, trackH * 0.5f, trackH * 0.5f), br);
    const float fillW = (track.right - track.left) * (static_cast<float>(pct) / 100.0f);
    if (fillW > trackH) {
        br->SetColor(colorFromRGB(0x6366F1));
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(track.left, track.top, track.left + fillW, track.bottom), trackH * 0.5f, trackH * 0.5f), br);
    }
    fmtUi_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

// 关闭剪辑工作台确认卡片：深色自绘，与导出进度卡/运镜参数卡同一套配色与圆角
void VideoEditorWindow::drawClosePrompt(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br) {
    const int n = (closePrompt_ == CpExporting) ? 2 : (closePrompt_ == CpUnsaved ? 3 : 0);
    if (n <= 0) {
        if (rcCloseCard_.right > rcCloseCard_.left) {
            rcCloseCard_ = D2D1::RectF();
            for (int i = 0; i < 3; ++i) rcCloseBtn_[i] = D2D1::RectF();
        }
        return;
    }
    const float d = dpi_;
    RECT crc{};
    GetClientRect(hwnd_, &crc);
    const float W = static_cast<float>(std::max(1, rectW(crc)));
    const float H = static_cast<float>(std::max(1, rectH(crc)));

    // 背景压暗：明确告诉用户底层此刻不可操作
    br->SetColor(colorFromRGB(0x000000, 0.5f));
    rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, H), br);

    const wchar_t* body = (closePrompt_ == CpExporting) ? tr(StrId::EditorCloseExporting) : tr(StrId::EditorCloseUnsaved);
    StrId ids[3] = { StrId::BtnCancel, StrId::EditorCloseDiscard, StrId::EditorCloseSaveQuit };
    int accent = 2; // 未保存：主按钮是「保存并关闭」（与原 MB_DEFBUTTON1=是 对应）
    if (closePrompt_ == CpExporting) {
        ids[0] = StrId::EditorCloseKeepEditing;
        ids[1] = StrId::EditorCloseCancelExportQuit;
        accent = 0; // 导出中：默认留在编辑器
    }

    const float padX = 22.0f * d;
    const float padY = 20.0f * d;
    const float btnH = 30.0f * d;
    const float gapBtn = 10.0f * d;
    const float gapBody = 18.0f * d;
    const float cardW = std::min(480.0f * d, W - 48.0f * d);
    const float textW = cardW - padX * 2.0f;

    // 正文实测高度（自动换行）：据此定位按钮，保证不溢出、不裁字
    float bodyH = 16.0f * d;
    ComPtr<IDWriteTextLayout> bodyLayout;
    if (fmtBody_) {
        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(body, static_cast<UINT32>(wcslen(body)), fmtBody_.Get(),
                                                     textW, 1200.0f * d, bodyLayout.GetAddressOf()))) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(bodyLayout->GetMetrics(&tm)) && tm.height > 0.0f) bodyH = tm.height;
        }
    }

    // 按钮宽度按文字实测（外语比中文长，固定宽度会被裁）
    float btnW[3] = { 0.0f, 0.0f, 0.0f };
    if (fmtSmall_) {
        for (int i = 0; i < n; ++i) {
            float tw = 0.0f;
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(tr(ids[i]), static_cast<UINT32>(wcslen(tr(ids[i]))),
                                                         fmtSmall_.Get(), cardW, btnH, tl.GetAddressOf()))) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) tw = tm.widthIncludingTrailingWhitespace;
            }
            btnW[i] = std::max(78.0f * d, tw + 26.0f * d);
        }
    }

    const float cardH = padY * 2.0f + bodyH + gapBody + btnH;
    const float cx = W * 0.5f;
    const float cy = H * 0.5f;
    rcCloseCard_ = D2D1::RectF(cx - cardW * 0.5f, cy - cardH * 0.5f, cx + cardW * 0.5f, cy + cardH * 0.5f);

    br->SetColor(colorFromRGB(0x1E2028, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rcCloseCard_, 12.0f * d, 12.0f * d), br);
    br->SetColor(colorFromRGB(0x334155));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rcCloseCard_, 12.0f * d, 12.0f * d), br, 1.0f * d);

    if (bodyLayout) {
        br->SetColor(colorFromRGB(0xE2E8F0));
        rt->DrawTextLayout(D2D1::Point2F(rcCloseCard_.left + padX, rcCloseCard_.top + padY), bodyLayout.Get(), br);
    }

    // 按钮行右对齐，最后一颗为强调色主按钮
    const float btnTop = rcCloseCard_.bottom - padY - btnH;
    float right = rcCloseCard_.right - padX;
    for (int i = n - 1; i >= 0; --i) {
        const float left = right - btnW[i];
        rcCloseBtn_[i] = D2D1::RectF(left, btnTop, right, btnTop + btnH);
        const bool hov = (hoverCloseBtn_ == i);
        br->SetColor(colorFromRGB(i == accent ? (hov ? 0x8B80F8 : 0x7C6FF6) : (hov ? 0x3A4150 : 0x2A2F3D)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rcCloseBtn_[i], 7.0f * d, 7.0f * d), br);
        br->SetColor(colorFromRGB(i == accent ? 0x8B80F8 : 0x334155));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcCloseBtn_[i], 7.0f * d, 7.0f * d), br, 1.0f * d);
        br->SetColor(colorFromRGB(i == accent ? 0xFFFFFF : 0xE2E8F0));
        fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        rt->DrawTextW(tr(ids[i]), static_cast<UINT32>(wcslen(tr(ids[i]))), fmtSmall_.Get(), rcCloseBtn_[i], br);
        right = left - gapBtn;
    }
    fmtSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

void VideoEditorWindow::render() {
    if (!hwnd_ || !gfx().init()) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (rectW(rc) <= 0 || rectH(rc) <= 0) return;

    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(static_cast<UINT32>(rectW(rc)), static_cast<UINT32>(rectH(rc))));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, rt_.ReleaseAndGetAddressOf()))) return;
        rt_->SetDpi(96.0f, 96.0f);
    }

    ComPtr<ID2D1SolidColorBrush> br;
    rt_->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), br.GetAddressOf());

    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->Clear(colorFromRGB(0x141519));
    drawPreview(rt_.Get(), br.Get());
    drawTimeline(rt_.Get(), br.Get());
    drawBottomBar(rt_.Get(), br.Get());
    drawExportProgress(rt_.Get(), br.Get());
    drawZoomControlStrip(rt_.Get(), br.Get());
    drawSpeedControlStrip(rt_.Get(), br.Get());
    drawZoomSettingsPopover(rt_.Get(), br.Get());
    drawOverlayPopover(rt_.Get(), br.Get());
    drawClosePrompt(rt_.Get(), br.Get());
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
        rt_.Reset();
        srcBmp_.Reset();
        srcBmpW_ = 0;
        srcBmpH_ = 0;
        uploadedFrameVer_ = 0;
        camBmp_.Reset();
        camBmpW_ = 0;
        camBmpH_ = 0;
        uploadedCamVer_ = 0;
        stripBmps_.clear();
        stripBmpsDirty_ = true;
    }
}

// ==================== 窗口消息交互 ====================

void VideoEditorWindow::requestClose(bool skipExportPrompt) {
    if (closePrompt_ != CpNone) return; // 卡片已开着，重复点 × 不叠加
    tooltip_.hide();
    if (!skipExportPrompt && exporting_.load()) {
        closePrompt_ = CpExporting;
        hoverCloseBtn_ = -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (!hasExported_ && proj_.deleteSourceOnClose && !proj_.sourceMp4Path.empty() &&
        GetFileAttributesW(proj_.sourceMp4Path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        closePrompt_ = CpUnsaved;
        hoverCloseBtn_ = -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    close();
}

void VideoEditorWindow::confirmCloseChoice(int btnIndex) {
    const int kind = closePrompt_;
    closePrompt_ = CpNone;
    hoverCloseBtn_ = -1;
    InvalidateRect(hwnd_, nullptr, FALSE);

    if (kind == CpExporting) {
        if (btnIndex == 0) return;             // 继续编辑
        exportCancel_.store(true);             // 取消导出并关闭：置取消标志后继续走未保存判断
        requestClose(true);
        return;
    }
    if (kind != CpUnsaved) return;
    if (btnIndex == 0) return;                 // 取消 → 留在编辑器
    if (btnIndex == 2) {                       // 保存并关闭（与原「是」完全一致）
        // 只有「存在剪辑内容（含录屏时按快捷键打的运镜标记）且没导出过」才落项目与独立文件夹；
        // 完全无剪辑时恢复原片秒保存，不产生多余工程目录。
        const bool edited = !undoStack_.empty() || !redoStack_.empty() ||
                            !proj_.zooms.empty() || !proj_.speeds.empty() || !proj_.cutRanges.empty() ||
                            !proj_.crop.isFull() ||
                            proj_.trimStartMs > 0 || (proj_.sourceDurationMs > 0 && proj_.trimEndMs < proj_.sourceDurationMs);
        std::wstring stem;
        std::wstring keepPath = buildDefaultExportPath(settings_.recSaveDir, false);
        if (edited) {
            // 自动新建独立文件夹：分钟级时间戳 + 6 位随机数字，整套项目文件都放进去
            SYSTEMTIME st{};
            GetLocalTime(&st);
            std::random_device rd;
            const unsigned rnd = std::uniform_int_distribution<unsigned>(0, 999999)(rd);
            wchar_t projName[64]{};
            swprintf_s(projName, L"YGShot_%04u%02u%02u_%02u%02u_%06u",
                       st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, rnd);
            std::wstring dir = settings_.recSaveDir.empty() ? getDefaultRecordSaveDir() : settings_.recSaveDir;
            if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
            const std::wstring folder = dir + projName;
            SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
            stem = folder + L'\\' + projName;
            keepPath = stem + L".mp4";
        }
        if (CopyFileW(proj_.sourceMp4Path.c_str(), keepPath.c_str(), FALSE)) {
            // 仅「剪辑过 + 没导出过」顺带落一份可双击重开 / CLI 复测的导出项目
            if (edited) {
                ExportProjectSpec spec;
                spec.proj = proj_;
                spec.proj.sourceMp4Path = keepPath;
                spec.proj.deleteSourceOnClose = false;
                spec.proj.deleteCamOnClose = false;
                spec.recResolution = settings_.recResolution;
                spec.gifFps = settings_.gifFps;
                spec.gifResolution = settings_.gifResolution;
                // 摄像头画中画独立流同样留稳定副本，保证项目重开后导出链路一致
                spec.proj.camMp4Path.clear();
                if (!proj_.camMp4Path.empty() &&
                    GetFileAttributesW(proj_.camMp4Path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    const std::wstring camKeep = stem + L".cam.mp4";
                    if (CopyFileW(proj_.camMp4Path.c_str(), camKeep.c_str(), FALSE)) {
                        spec.proj.camMp4Path = camKeep;
                    }
                }
                if (spec.proj.camMp4Path.empty()) spec.proj.camOverlay.enabled = false;
                if (writeExportProject(stem + L".ygproj", spec)) registerYgprojAssociation();
            }
            hasExported_ = true;
            if (cb_.onNotify) {
                wchar_t notifyMsg[1024]{};
                swprintf_s(notifyMsg, tr(StrId::EditorKeptRawFmt), keepPath.c_str());
                cb_.onNotify(kAppName, notifyMsg);
            }
        } else {
            proj_.deleteSourceOnClose = false;
            wchar_t warn[1024]{};
            swprintf_s(warn, tr(StrId::EditorKeepRawFailFmt), proj_.sourceMp4Path.c_str());
            MessageBoxW(hwnd_, warn, kAppName, MB_OK | MB_ICONWARNING);
        }
    }
    close();                                   // 「放弃」与「保存并关闭」最终都关窗
}

LRESULT CALLBACK VideoEditorWindow::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    VideoEditorWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<VideoEditorWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<VideoEditorWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT VideoEditorWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_GETMINMAXINFO: {
        // 严格限制窗口最小尺寸（宽 >= 980dp 确保底栏嵌入式运镜控制胶囊与按钮零重叠）
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        if (mmi) {
            RECT minRc{ 0, 0, static_cast<LONG>(std::lround(1020.0f * dpi_)), static_cast<LONG>(std::lround(420.0f * dpi_)) };
            DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
            DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
            AdjustWindowRectEx(&minRc, style ? style : (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN), FALSE, exStyle);
            mmi->ptMinTrackSize.x = std::max<LONG>(mmi->ptMinTrackSize.x, minRc.right - minRc.left);
            mmi->ptMinTrackSize.y = std::max<LONG>(mmi->ptMinTrackSize.y, minRc.bottom - minRc.top);
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            if (closePrompt_ != CpNone) { SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            SetCursor(LoadCursorW(nullptr, resolveCursorAt(pt)));
            return TRUE;
        }
        break;
    case WM_SIZE:
        if (rt_) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            rt_->Resize(D2D1::SizeU(static_cast<UINT32>(std::max(1, rectW(rc))), static_cast<UINT32>(std::max(1, rectH(rc)))));
        }
        computeLayout();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        render();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerPlay) stepPlayback();
        return 0;
    case WM_EDITOR_FRAME_READY:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_EDITOR_STRIP_READY:
        stripBmpsDirty_ = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_EDITOR_EXPORT_PROG:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_EDITOR_EXPORT_DONE: {
        auto* p = reinterpret_cast<ExportDonePayload*>(lp);
        if (p) {
            if (p->ok) {
                hasExported_ = true;
                wchar_t buf[512]{};
                if (p->copied) {
                    copyFilePathToClipboard(hwnd, p->dstPath);
                    swprintf_s(buf, tr(StrId::EditorCopiedFile), p->dstPath.c_str());
                } else {
                    swprintf_s(buf, tr(StrId::EditorExportDone), p->dstPath.c_str());
                }
                showToast(buf, 3500);
            } else if (p->cancelled) {
                showToast(tr(StrId::EditorExportCancelled), 2200);
            } else {
                std::wstring err = p->error.empty() ? std::wstring(tr(StrId::EditorExportFailed)) : p->error;
                showToast(tr(StrId::EditorExportFailed), 3000);
                MessageBoxW(hwnd, err.c_str(), kAppName, MB_OK | MB_ICONERROR);
            }
            delete p;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (closePrompt_ != CpNone) {   // 卡片期间屏蔽空格播放 / Delete 删除等快捷键；Esc = 取消
            if (wp == VK_ESCAPE) {
                closePrompt_ = CpNone;
                hoverCloseBtn_ = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            if (wp == 'Z') {
                if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) redoEdit();
                else undoEdit();
                return 0;
            }
            if (wp == 'Y') {
                redoEdit();
                return 0;
            }
            if (wp == '0' || wp == VK_NUMPAD0) {
                resetTimelineView();
                return 0;
            }
        }
        if (wp == VK_SPACE) { togglePlay(); return 0; }
        if (wp == VK_DELETE || wp == VK_BACK) {
            if (!exporting_.load()) deleteSelectedItem();
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (exporting_.load()) { exportCancel_.store(true); InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (overlayPopoverOpen_) { overlayPopoverOpen_ = false; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (zoomPopoverOpen_) { zoomPopoverOpen_ = false; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (cropMode_) { cropMode_ = false; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (selTrack_ != TrackNone) { selTrack_ = TrackNone; selIdx_ = -1; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
        }
        break;
    case WM_LBUTTONDBLCLK: {
        if (closePrompt_ != CpNone) return 0;
        // 取消双击运镜块/变速块弹窗（改为单击选中在底栏嵌入调节）；仅保留裁剪态双击重置裁剪框
        if (exporting_.load()) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (cropMode_ && ptInF(pt, rcPreviewArea_)) {
            pushUndoSnapshot();
            proj_.crop = CropRectNorm{};
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        tooltip_.hide();
        if (dragOp_ != DragNone) return 0;
        if (closePrompt_ != CpNone) {   // 卡片期间吞掉一切底层点击，只认按钮
            POINT ptC{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            const int n = (closePrompt_ == CpExporting) ? 2 : 3;
            for (int i = 0; i < n; ++i) {
                if (ptInF(ptC, rcCloseBtn_[i])) { confirmCloseChoice(i); return 0; }
            }
            return 0;
        }
        if (exporting_.load()) {
            POINT ptEx{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (ptInF(ptEx, rcExportCancel_) && !exportCancel_.load()) {
                exportCancel_.store(true);
                hoverExportCancel_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                showToast(tr(StrId::EditorExportingBusy), 1500);
            }
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        dragStartPt_ = pt;
        dragBeforeSnap_ = captureSnapshot();
        hasDragSnap_ = false;

        const bool hasZoomSel = (!cropMode_ && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size()));
        const bool hasSpeedSel = (!cropMode_ && selTrack_ == TrackSpeed && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.speeds.size()));

        // -1) 底栏「叠加」弹出卡片命中（点击波纹 / 按键提示 / 独立摄像头 8 方位吸附+镜像+大小）
        if (overlayPopoverOpen_) {
            if (ptInF(pt, rcOverlayPopover_)) {
                if (ptInF(pt, rcOvRippleToggle_)) {
                    pushUndoSnapshot();
                    proj_.showClickRipples = !proj_.showClickRipples;
                    persistOverlayPrefs();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ptInF(pt, rcOvKeyOsdToggle_)) {
                    pushUndoSnapshot();
                    proj_.showKeyOsd = !proj_.showKeyOsd;
                    persistOverlayPrefs();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (!proj_.camMp4Path.empty()) {
                    if (ptInF(pt, rcOvCamShowToggle_)) {
                        pushUndoSnapshot();
                        proj_.camOverlay.enabled = !proj_.camOverlay.enabled;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    if (ptInF(pt, rcOvCamMirrorToggle_)) {
                        pushUndoSnapshot();
                        proj_.camOverlay.mirror = !proj_.camOverlay.mirror;
                        persistOverlayPrefs();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    if (ptInF(pt, rcOvCamAvoidToggle_)) {
                        pushUndoSnapshot();
                        proj_.camOverlay.autoShrinkOnZoom = !proj_.camOverlay.autoShrinkOnZoom;
                        persistOverlayPrefs();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    for (int k = 0; k < 8; ++k) {
                        if (ptInF(pt, rcOvCamPosBtns_[k])) {
                            pushUndoSnapshot();
                            proj_.camOverlay.position = k;
                            persistOverlayPrefs();
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                    }
                    if (ptInF(pt, rcOvCamSizeTrack_)) {
                        float t = std::clamp((pt.x - rcOvCamSizeTrack_.left) / std::max(1.0f, rcOvCamSizeTrack_.right - rcOvCamSizeTrack_.left), 0.0f, 1.0f);
                        proj_.camOverlay.sizeRatio = std::clamp(std::round((0.12f + t * (0.36f - 0.12f)) * 100.0f) / 100.0f, 0.12f, 0.36f);
                        dragOp_ = DragCamSizeSlider;
                        hasDragSnap_ = true;
                        SetCapture(hwnd);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                return 0;
            }
            if (!ptInF(pt, rcBotBtns_[BbOverlay])) {
                overlayPopoverOpen_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        // 0) 运镜参数浮层卡片命中（4 行：缓动曲线 / 平滑衔接 / 跟随平滑 / 运动模糊）
        if (hasZoomSel && zoomPopoverOpen_) {
            if (ptInF(pt, rcZoomPopover_)) {
                for (int k = 0; k < 3; ++k) {
                    if (ptInF(pt, rcPopCurveBtns_[k])) {
                        // 只改当前选中运镜自己的缓动曲线，其它运镜互不影响
                        if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                            proj_.zooms[static_cast<size_t>(selIdx_)].easing = static_cast<ZoomEasingMode>(k);
                        }
                        proj_.zoomEasing = static_cast<ZoomEasingMode>(k); // 同步项目默认值，供新建运镜继承
                        persistZoomPrefs();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                if (ptInF(pt, rcPopSmoothToggle_)) {
                    proj_.zoomSmoothConnect = !proj_.zoomSmoothConnect;
                    persistZoomPrefs();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ptInF(pt, rcPopFollowTrack_)) {
                    float t = std::clamp((pt.x - rcPopFollowTrack_.left) / std::max(1.0f, rcPopFollowTrack_.right - rcPopFollowTrack_.left), 0.0f, 1.0f);
                    // 只改当前选中运镜自己的跟随平滑，其它运镜参数保持不动
                    const float nv = std::round(t * 20.0f) / 20.0f;
                    if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                        proj_.zooms[static_cast<size_t>(selIdx_)].followSmooth = nv;
                    }
                    proj_.zoomFollowSmooth = nv; // 同步项目默认值，供新建运镜继承
                    persistZoomPrefs();
                    dragOp_ = DragFollowSmoothSlider;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ptInF(pt, rcPopBlurTrack_)) {
                    float t = std::clamp((pt.x - rcPopBlurTrack_.left) / std::max(1.0f, rcPopBlurTrack_.right - rcPopBlurTrack_.left), 0.0f, 1.0f);
                    // 只改当前选中运镜自己的运动模糊，其它运镜参数保持不动
                    if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                        proj_.zooms[static_cast<size_t>(selIdx_)].motionBlur = std::round(t * 20.0f) / 20.0f;
                    } else {
                        proj_.zoomMotionBlur = std::round(t * 20.0f) / 20.0f;
                        persistZoomPrefs();
                    }
                    dragOp_ = DragMotionBlurSlider;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                return 0;
            }
            if (!ptInF(pt, rcZoomGearBtn_)) {
                zoomPopoverOpen_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        // 0.5) 底栏嵌入式运镜控制胶囊命中（倍率滑块 / 跟随鼠标 / ⚙）
        if (hasZoomSel && ptInF(pt, rcZoomStrip_)) {
            auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
            if (ptInF(pt, rcZoomScaleTrack_)) {
                float t = std::clamp((pt.x - rcZoomScaleTrack_.left) / std::max(1.0f, rcZoomScaleTrack_.right - rcZoomScaleTrack_.left), 0.0f, 1.0f);
                z.scale = std::round((1.1f + t * (3.0f - 1.1f)) * 10.0f) / 10.0f;
                z.isSuggestion = false;
                dragOp_ = DragZoomScaleSlider;
                hasDragSnap_ = true;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (ptInF(pt, rcZoomFollowBtn_)) {
                pushUndoSnapshot();
                z.followCursor = !z.followCursor;
                z.isSuggestion = false;
                if (!z.followCursor) {
                    float cx = z.focusX, cy = z.focusY;
                    if (sampleSmoothedCursorAt(proj_, playSrcMs_, cx, cy, z.followSmooth)) {
                        z.focusX = cx;
                        z.focusY = cy;
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (ptInF(pt, rcZoomGearBtn_)) {
                zoomPopoverOpen_ = !zoomPopoverOpen_;
                if (zoomPopoverOpen_) overlayPopoverOpen_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        }

        // 0.6) 底栏嵌入式变速拉动条命中（0.25× ~ 4.0×）
        if (hasSpeedSel && ptInF(pt, rcSpeedStrip_)) {
            if (ptInF(pt, rcSpeedSliderTrack_)) {
                float t = std::clamp((pt.x - rcSpeedSliderTrack_.left) / std::max(1.0f, rcSpeedSliderTrack_.right - rcSpeedSliderTrack_.left), 0.0f, 1.0f);
                proj_.speeds[static_cast<size_t>(selIdx_)].speed = speedFromSliderFrac(t);
                rebuildTimeline();
                dragOp_ = DragSpeedSlider;
                hasDragSnap_ = true;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        }

        // 1) 底部按钮点击
        for (int i = 0; i < BbCount; ++i) {
            if (!ptInF(pt, rcBotBtns_[i])) continue;
            if (i == BbPlay) togglePlay();
            else if (i == BbOverlay) {
                overlayPopoverOpen_ = !overlayPopoverOpen_;
                if (overlayPopoverOpen_) zoomPopoverOpen_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            else if (i == BbCut) addCutAtPlayhead();
            else if (i == BbCrop) { cropMode_ = !cropMode_; zoomPopoverOpen_ = false; InvalidateRect(hwnd, nullptr, FALSE); }
            else if (i == BbSpeed) {
                // 不再弹下拉选择，直接添加默认 2.0× 变速块并选中展示底栏拉动条
                addSpeedAtPlayhead(2.0f);
            }
            else if (i == BbAutoZoom) applyAutoZoomSuggestions();
            else if (i == BbAddZoom) addZoomAtPlayhead();
            else if (i == BbOpenDir) {
                SHCreateDirectoryExW(nullptr, settings_.recSaveDir.c_str(), nullptr);
                ShellExecuteW(nullptr, L"open", settings_.recSaveDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            else if (i == BbSaveAs) startExport(true, false);
            else if (i == BbExport) startExport(false, false);
            else if (i == BbCopyFile) startExport(false, true);
            return 0;
        }

        // 2) 暂停选中运镜块时，拖拽紫色「放大选区框」4 角缩放或框内拖动定位手动焦点
        if (isZoomBoxEditVisible()) {
            D2D1_RECT_F fit = currentVideoFitRect();
            int zh = hitZoomBoxHandle(pt, fit);
            if (zh >= 0) {
                const auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
                zoomBoxDragHandle_ = zh;
                dragOrigZoomBox_ = evaluateZoomSelectionRectAt(proj_, z, playSrcMs_);
                dragOrigZoomScale_ = z.scale;
                dragOp_ = (zh < 4) ? DragZoomBoxCorner : DragZoomBoxMove;
                hasDragSnap_ = true;
                SetCapture(hwnd);
                return 0;
            }
        }

        // 3) 裁剪画面框拖拽
        if (cropMode_) {
            D2D1_RECT_F fit = currentVideoFitRect();
            int h = hitCropHandle(pt, fit);
            if (h >= 0) {
                cropDragHandle_ = h;
                dragOrigCrop_ = proj_.crop;
                dragOp_ = DragCropBox;
                hasDragSnap_ = true;
                SetCapture(hwnd);
                return 0;
            }
        }

        const float edge = 8.0f * dpi_;

        // 4) 视频预览缩略图轨（唯一允许点击/拖动移动时间轴播放头的轨道，支持顺滑停在删减段内查看画面）
        if (ptInF(pt, rcThumbLane_)) {
            const float laneL = rcThumbLane_.left, laneR = rcThumbLane_.right;
            for (int i = static_cast<int>(proj_.cutRanges.size()) - 1; i >= 0; --i) {
                float cx0 = sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].startMs);
                float cx1 = std::max(cx0 + 12.0f * dpi_, sourceMsToX(proj_.cutRanges[static_cast<size_t>(i)].endMs));
                if (cx1 < laneL || cx0 > laneR) continue;
                float hitL = std::max(laneL, cx0 - edge);
                float hitR = std::min(laneR, cx1 + edge);
                if (pt.x >= hitL && pt.x <= hitR) {
                    selTrack_ = TrackCut; selIdx_ = i; zoomPopoverOpen_ = false;
                    dragOrigStartMs_ = proj_.cutRanges[static_cast<size_t>(i)].startMs;
                    dragOrigEndMs_ = proj_.cutRanges[static_cast<size_t>(i)].endMs;
                    if (cx0 >= laneL - 1.0f && std::fabs(pt.x - cx0) <= edge) dragOp_ = DragBlockLeft;
                    else if (cx1 <= laneR + 1.0f && std::fabs(pt.x - cx1) <= edge) dragOp_ = DragBlockRight;
                    else dragOp_ = DragBlockMove;
                    hasDragSnap_ = true;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            float lx = sourceMsToX(proj_.trimStartMs);
            float rx = sourceMsToX(proj_.trimEndMs);
            if (lx >= laneL - 9.0f * dpi_ && lx <= laneR + 9.0f * dpi_ && std::fabs(pt.x - lx) <= 9.0f * dpi_) { dragOp_ = DragTrimLeft; hasDragSnap_ = true; SetCapture(hwnd); return 0; }
            if (rx >= laneL - 9.0f * dpi_ && rx <= laneR + 9.0f * dpi_ && std::fabs(pt.x - rx) <= 9.0f * dpi_) { dragOp_ = DragTrimRight; hasDragSnap_ = true; SetCapture(hwnd); return 0; }
            if (playing_) togglePlay();
            dragOp_ = DragPlayhead;
            SetCapture(hwnd);
            seekSourceMs(xToSourceMs(static_cast<float>(pt.x)));
            return 0;
        }

        // 5) 运镜轨命中（仅操作可视区内的已有块；空白处点击只取消选中，绝不移动时间轴播放头！）
        if (ptInF(pt, rcZoomLane_)) {
            const float laneL = rcZoomLane_.left, laneR = rcZoomLane_.right;
            for (int i = static_cast<int>(proj_.zooms.size()) - 1; i >= 0; --i) {
                float x0 = sourceMsToX(proj_.zooms[static_cast<size_t>(i)].startMs);
                float x1 = std::max(x0 + 14.0f * dpi_, sourceMsToX(proj_.zooms[static_cast<size_t>(i)].endMs));
                if (x1 < laneL || x0 > laneR) continue;
                float hitL = std::max(laneL, x0 - edge);
                float hitR = std::min(laneR, x1 + edge);
                if (pt.x >= hitL && pt.x <= hitR) {
                    float visW = std::min(x1, laneR) - std::max(x0, laneL);
                    if (x1 <= laneR + 1.0f && visW >= 48.0f * dpi_ && pt.x >= x1 - 22.0f * dpi_ && pt.x <= x1 - 4.0f * dpi_) {
                        pushUndoSnapshot();
                        proj_.zooms.erase(proj_.zooms.begin() + i);
                        if (selTrack_ == TrackZoom) { selTrack_ = TrackNone; selIdx_ = -1; zoomPopoverOpen_ = false; }
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    selTrack_ = TrackZoom; selIdx_ = i;
                    proj_.zooms[static_cast<size_t>(i)].isSuggestion = false;
                    dragOrigStartMs_ = proj_.zooms[static_cast<size_t>(i)].startMs;
                    dragOrigEndMs_ = proj_.zooms[static_cast<size_t>(i)].endMs;
                    if (x0 >= laneL - 1.0f && std::fabs(pt.x - x0) <= edge) dragOp_ = DragBlockLeft;
                    else if (x1 <= laneR + 1.0f && std::fabs(pt.x - x1) <= edge) dragOp_ = DragBlockRight;
                    else dragOp_ = DragBlockMove;
                    hasDragSnap_ = true;
                    SetCapture(hwnd);
                    // 若当前播放头不在该运镜块内，预览同步到块中点方便直观调整放大选区框
                    if (playSrcMs_ < dragOrigStartMs_ || playSrcMs_ > dragOrigEndMs_) {
                        seekSourceMs((dragOrigStartMs_ + dragOrigEndMs_) / 2);
                    } else {
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            selTrack_ = TrackNone; selIdx_ = -1; zoomPopoverOpen_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // 6) 变速轨命中（支持点右侧 × 快速删除、左右边缘改时长、内部平移；空白处点击仅取消选中）
        if (ptInF(pt, rcSpeedLane_)) {
            const float laneL = rcSpeedLane_.left, laneR = rcSpeedLane_.right;
            for (int i = static_cast<int>(proj_.speeds.size()) - 1; i >= 0; --i) {
                float x0 = sourceMsToX(proj_.speeds[static_cast<size_t>(i)].startMs);
                float x1 = std::max(x0 + 14.0f * dpi_, sourceMsToX(proj_.speeds[static_cast<size_t>(i)].endMs));
                if (x1 < laneL || x0 > laneR) continue;
                float hitL = std::max(laneL, x0 - edge);
                float hitR = std::min(laneR, x1 + edge);
                if (pt.x >= hitL && pt.x <= hitR) {
                    float visW = std::min(x1, laneR) - std::max(x0, laneL);
                    if (x1 <= laneR + 1.0f && visW >= 48.0f * dpi_ && pt.x >= x1 - 22.0f * dpi_ && pt.x <= x1 - 4.0f * dpi_) {
                        pushUndoSnapshot();
                        proj_.speeds.erase(proj_.speeds.begin() + i);
                        if (selTrack_ == TrackSpeed) { selTrack_ = TrackNone; selIdx_ = -1; }
                        rebuildTimeline();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    selTrack_ = TrackSpeed; selIdx_ = i; zoomPopoverOpen_ = false;
                    dragOrigStartMs_ = proj_.speeds[static_cast<size_t>(i)].startMs;
                    dragOrigEndMs_ = proj_.speeds[static_cast<size_t>(i)].endMs;
                    if (x0 >= laneL - 1.0f && std::fabs(pt.x - x0) <= edge) dragOp_ = DragBlockLeft;
                    else if (x1 <= laneR + 1.0f && std::fabs(pt.x - x1) <= edge) dragOp_ = DragBlockRight;
                    else dragOp_ = DragBlockMove;
                    hasDragSnap_ = true;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            selTrack_ = TrackNone; selIdx_ = -1; zoomPopoverOpen_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // 7) 底部时间轴视口导航行（放大态点击鲜明「重置」按钮一键回 1.0×，或拖动横向滚动条平移）
        if (timelineZoom_ > 1.001 && ptInF(pt, rcTimelineNav_)) {
            if (ptInF(pt, rcTimelineResetBtn_)) {
                resetTimelineView();
                return 0;
            }
            if (pt.x >= rcTimelineScrollTrack_.left && pt.x <= rcTimelineScrollTrack_.right) {
                D2D1_RECT_F thumbRc = currentTimelineScrollThumbRect();
                if (pt.x < thumbRc.left || pt.x > thumbRc.right) {
                    // 点击空白槽直接将视口中心跳转到点击位置，并允许继续拖动
                    const float trackW = std::max(1.0f, rcTimelineScrollTrack_.right - rcTimelineScrollTrack_.left);
                    const float thumbW = thumbRc.right - thumbRc.left;
                    const float travel = std::max(1.0f, trackW - thumbW);
                    const float frac = std::clamp((static_cast<float>(pt.x) - rcTimelineScrollTrack_.left - thumbW * 0.5f) / travel, 0.0f, 1.0f);
                    const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
                    const double maxStart = std::max(0.0, dur - visibleTimelineDurationMs());
                    timelineViewStartMs_ = static_cast<double>(frac) * maxStart;
                    clampTimelineView();
                }
                dragOp_ = DragTimelineScroll;
                dragStartPt_ = pt;
                dragOrigViewStartMs_ = timelineViewStartMs_;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (closePrompt_ != CpNone || exporting_.load() || dragOp_ != DragNone) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        // 弹层打开且指针在弹层内时屏蔽时间轴滚轮，防穿透
        if (overlayPopoverOpen_ && ptInF(pt, rcOverlayPopover_)) return 0;
        if (zoomPopoverOpen_ && ptInF(pt, rcZoomPopover_)) return 0;
        if (!ptInF(pt, rcTrackArea_)) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (delta == 0) return 0;
        if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
            const double step = visibleTimelineDurationMs() * 0.15 * (-static_cast<double>(delta) / 120.0);
            panTimelineByMs(step);
        } else {
            const double factor = std::pow(1.25, static_cast<double>(delta) / 120.0);
            zoomTimelineAt(static_cast<float>(pt.x), factor);
        }
        return 0;
    }
    case WM_MOUSEHWHEEL: {
        if (closePrompt_ != CpNone || exporting_.load() || dragOp_ != DragNone) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        if (overlayPopoverOpen_ && ptInF(pt, rcOverlayPopover_)) return 0;
        if (zoomPopoverOpen_ && ptInF(pt, rcZoomPopover_)) return 0;
        if (!ptInF(pt, rcTrackArea_)) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (delta != 0) {
            const double step = visibleTimelineDurationMs() * 0.12 * (static_cast<double>(delta) / 120.0);
            panTimelineByMs(step);
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        tooltip_.hide();
        if (closePrompt_ != CpNone || exporting_.load() || dragOp_ != DragNone) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (overlayPopoverOpen_ && ptInF(pt, rcOverlayPopover_)) return 0;
        if (zoomPopoverOpen_ && ptInF(pt, rcZoomPopover_)) return 0;
        if (timelineZoom_ > 1.001 && ptInF(pt, rcTrackArea_)) {
            dragOp_ = DragTimelinePan;
            dragStartPt_ = pt;
            dragOrigViewStartMs_ = timelineViewStartMs_;
            SetCapture(hwnd);
            return 0;
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (dragOp_ == DragTimelinePan) {
            finishActiveDrag(true);
        }
        return 0;
    }
    case WM_CAPTURECHANGED: {
        if (dragOp_ != DragNone) {
            finishActiveDrag(false);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (closePrompt_ != CpNone) {   // 卡片期间只做按钮悬停
            int h = -1;
            const int n = (closePrompt_ == CpExporting) ? 2 : 3;
            for (int i = 0; i < n; ++i) {
                if (ptInF(pt, rcCloseBtn_[i])) { h = i; break; }
            }
            if (h != hoverCloseBtn_) {
                hoverCloseBtn_ = h;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        if (exporting_.load()) {
            // 导出中只响应进度浮层上的取消按钮悬停，其余编辑操作仍然屏蔽（防止结果与用户改动打架）
            const bool hovCancel = ptInF(pt, rcExportCancel_) && !exportCancel_.load();
            if (hovCancel != hoverExportCancel_) {
                hoverExportCancel_ = hovCancel;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        if (dragOp_ == DragNone) {
            int hb = -1;
            for (int i = 0; i < BbCount; ++i) {
                if (ptInF(pt, rcBotBtns_[i])) { hb = i; break; }
            }
            int hz = -1;
            int hc = -1;
            if (!cropMode_ && selTrack_ == TrackZoom && selIdx_ >= 0) {
                if (ptInF(pt, rcZoomFollowBtn_)) hz = 0;
                else if (ptInF(pt, rcZoomGearBtn_)) hz = 1;
                if (zoomPopoverOpen_) {
                    for (int k = 0; k < 3; ++k) if (ptInF(pt, rcPopCurveBtns_[k])) { hc = k; break; }
                }
            }
            bool hReset = (timelineZoom_ > 1.001 && ptInF(pt, rcTimelineResetBtn_));
            bool hScroll = (timelineZoom_ > 1.001 && ptInF(pt, rcTimelineNav_) &&
                            pt.x >= rcTimelineScrollTrack_.left && pt.x <= rcTimelineScrollTrack_.right);
            if (hb != hoverBtn_ || hz != hoverZoomCtrl_ || hc != hoverCurveBtn_ ||
                hReset != hoverTimelineReset_ || hScroll != hoverTimelineScroll_) {
                hoverBtn_ = hb;
                hoverZoomCtrl_ = hz;
                hoverCurveBtn_ = hc;
                hoverTimelineReset_ = hReset;
                hoverTimelineScroll_ = hScroll;
                updateHoverTooltip(pt);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }

        if (dragOp_ == DragTimelineScroll) {
            const float trackW = std::max(1.0f, rcTimelineScrollTrack_.right - rcTimelineScrollTrack_.left);
            const D2D1_RECT_F thumbRc = currentTimelineScrollThumbRect();
            const float travel = std::max(1.0f, trackW - (thumbRc.right - thumbRc.left));
            const double dur = static_cast<double>(std::max<int64_t>(1, proj_.sourceDurationMs));
            const double maxStart = std::max(0.0, dur - visibleTimelineDurationMs());
            const double deltaMs = (static_cast<double>(pt.x - dragStartPt_.x) / static_cast<double>(travel)) * maxStart;
            timelineViewStartMs_ = dragOrigViewStartMs_ + deltaMs;
            clampTimelineView();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragTimelinePan) {
            const double trackW = std::max(1.0, static_cast<double>(rcThumbLane_.right - rcThumbLane_.left));
            const double deltaMs = -(static_cast<double>(pt.x - dragStartPt_.x) / trackW) * visibleTimelineDurationMs();
            timelineViewStartMs_ = dragOrigViewStartMs_ + deltaMs;
            clampTimelineView();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragPlayhead) {
            // 源时间直接追帧，顺滑停在删减段内查看画面
            seekSourceMs(xToSourceMs(static_cast<float>(pt.x)));
        } else if (dragOp_ == DragTrimLeft) {
            proj_.trimStartMs = std::clamp<int64_t>(xToSourceMs(static_cast<float>(pt.x)), 0, std::max<int64_t>(0, proj_.trimEndMs - 300));
            rebuildTimeline();
            seekSourceMs(proj_.trimStartMs);
        } else if (dragOp_ == DragTrimRight) {
            proj_.trimEndMs = std::clamp<int64_t>(xToSourceMs(static_cast<float>(pt.x)), proj_.trimStartMs + 300, proj_.sourceDurationMs);
            rebuildTimeline();
            seekSourceMs(proj_.trimEndMs);
        } else if (dragOp_ == DragZoomScaleSlider && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
            float t = std::clamp((pt.x - rcZoomScaleTrack_.left) / std::max(1.0f, rcZoomScaleTrack_.right - rcZoomScaleTrack_.left), 0.0f, 1.0f);
            proj_.zooms[static_cast<size_t>(selIdx_)].scale = std::round((1.1f + t * (3.0f - 1.1f)) * 10.0f) / 10.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragSpeedSlider && selTrack_ == TrackSpeed && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.speeds.size())) {
            float t = std::clamp((pt.x - rcSpeedSliderTrack_.left) / std::max(1.0f, rcSpeedSliderTrack_.right - rcSpeedSliderTrack_.left), 0.0f, 1.0f);
            float ns = speedFromSliderFrac(t);
            if (std::fabs(proj_.speeds[static_cast<size_t>(selIdx_)].speed - ns) > 1e-3f) {
                proj_.speeds[static_cast<size_t>(selIdx_)].speed = ns;
                rebuildTimeline();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (dragOp_ == DragFollowSmoothSlider) {
            float t = std::clamp((pt.x - rcPopFollowTrack_.left) / std::max(1.0f, rcPopFollowTrack_.right - rcPopFollowTrack_.left), 0.0f, 1.0f);
            const float nv = std::round(t * 20.0f) / 20.0f;
            // 拖动只影响当前选中运镜自己的跟随平滑
            if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                proj_.zooms[static_cast<size_t>(selIdx_)].followSmooth = nv;
            }
            proj_.zoomFollowSmooth = nv;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragMotionBlurSlider) {
            float t = std::clamp((pt.x - rcPopBlurTrack_.left) / std::max(1.0f, rcPopBlurTrack_.right - rcPopBlurTrack_.left), 0.0f, 1.0f);
            const float nv = std::round(t * 20.0f) / 20.0f;
            // 拖动只影响当前选中运镜自己的运动模糊
            if (selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                proj_.zooms[static_cast<size_t>(selIdx_)].motionBlur = nv;
            } else {
                proj_.zoomMotionBlur = nv;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragCamSizeSlider) {
            float t = std::clamp((pt.x - rcOvCamSizeTrack_.left) / std::max(1.0f, rcOvCamSizeTrack_.right - rcOvCamSizeTrack_.left), 0.0f, 1.0f);
            proj_.camOverlay.sizeRatio = std::clamp(std::round((0.12f + t * (0.36f - 0.12f)) * 100.0f) / 100.0f, 0.12f, 0.36f);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragZoomBoxCorner && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
            D2D1_RECT_F fit = currentVideoFitRect();
            CropRectNorm c = proj_.crop;
            c.clampValid();
            const float cw = std::max(0.05f, c.right - c.left);
            const float ch = std::max(0.05f, c.bottom - c.top);
            const float nx = std::clamp((static_cast<float>(pt.x) - fit.left) / std::max(1.0f, fit.right - fit.left), 0.0f, 1.0f);
            const float ny = std::clamp((static_cast<float>(pt.y) - fit.top)  / std::max(1.0f, fit.bottom - fit.top), 0.0f, 1.0f);
            const float sx = c.left + nx * cw;
            const float sy = c.top  + ny * ch;

            auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
            z.isSuggestion = false;
            if (z.followCursor) {
                // 跟随模式下拖动任意角点：绕当前光标中心等比缩放选区，实时反推倍率并与底栏滑块同步
                const float ocx = (dragOrigZoomBox_.srcLeft + dragOrigZoomBox_.srcRight) * 0.5f;
                const float ocy = (dragOrigZoomBox_.srcTop  + dragOrigZoomBox_.srcBottom) * 0.5f;
                const float rx = std::fabs(sx - ocx) / std::max(0.01f, cw * 0.5f);
                const float ry = std::fabs(sy - ocy) / std::max(0.01f, ch * 0.5f);
                const float frac = std::clamp(std::max(rx, ry), 1.0f / 3.0f, 1.0f / 1.1f);
                z.scale = std::clamp(std::round((1.0f / frac) * 10.0f) / 10.0f, 1.1f, 3.0f);
            } else {
                // 手动焦点模式：锁定对角锚点等比缩放选区，实时联动焦点与倍率
                const float ax = (zoomBoxDragHandle_ == 0 || zoomBoxDragHandle_ == 3) ? dragOrigZoomBox_.srcRight : dragOrigZoomBox_.srcLeft;
                const float ay = (zoomBoxDragHandle_ == 0 || zoomBoxDragHandle_ == 1) ? dragOrigZoomBox_.srcBottom : dragOrigZoomBox_.srcTop;
                const float dx = std::fabs(sx - ax) / cw;
                const float dy = std::fabs(sy - ay) / ch;
                const float frac = std::clamp(std::max(dx, dy), 1.0f / 3.0f, 1.0f / 1.1f);
                const float newScale = std::clamp(std::round((1.0f / frac) * 10.0f) / 10.0f, 1.1f, 3.0f);
                const float nw = cw / newScale;
                const float nh = ch / newScale;
                const float dirX = (zoomBoxDragHandle_ == 0 || zoomBoxDragHandle_ == 3) ? -1.0f : 1.0f;
                const float dirY = (zoomBoxDragHandle_ == 0 || zoomBoxDragHandle_ == 1) ? -1.0f : 1.0f;
                z.scale = newScale;
                z.focusX = std::clamp(ax + dirX * nw * 0.5f, c.left + nw * 0.5f, c.right - nw * 0.5f);
                z.focusY = std::clamp(ay + dirY * nh * 0.5f, c.top  + nh * 0.5f, c.bottom - nh * 0.5f);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (dragOp_ == DragZoomBoxMove && selTrack_ == TrackZoom && selIdx_ >= 0 && selIdx_ < static_cast<int>(proj_.zooms.size())) {
            if (std::abs(pt.x - dragStartPt_.x) >= 2 || std::abs(pt.y - dragStartPt_.y) >= 2) {
                D2D1_RECT_F fit = currentVideoFitRect();
                CropRectNorm c = proj_.crop;
                c.clampValid();
                const float cw = std::max(0.05f, c.right - c.left);
                const float ch = std::max(0.05f, c.bottom - c.top);
                const float dx = (static_cast<float>(pt.x - dragStartPt_.x) / std::max(1.0f, fit.right - fit.left)) * cw;
                const float dy = (static_cast<float>(pt.y - dragStartPt_.y) / std::max(1.0f, fit.bottom - fit.top)) * ch;

                auto& z = proj_.zooms[static_cast<size_t>(selIdx_)];
                z.followCursor = false; // 手动拖动选区框即自动接管为手动焦点定位
                z.isSuggestion = false;
                const float hw = (cw / std::clamp(z.scale, 1.0f, 3.0f)) * 0.5f;
                const float hh = (ch / std::clamp(z.scale, 1.0f, 3.0f)) * 0.5f;
                const float ocx = (dragOrigZoomBox_.srcLeft + dragOrigZoomBox_.srcRight) * 0.5f;
                const float ocy = (dragOrigZoomBox_.srcTop  + dragOrigZoomBox_.srcBottom) * 0.5f;
                z.focusX = std::clamp(ocx + dx, c.left + hw, c.right - hw);
                z.focusY = std::clamp(ocy + dy, c.top  + hh, c.bottom - hh);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (dragOp_ == DragCropBox) {
            D2D1_RECT_F fit = currentVideoFitRect();
            float dx = static_cast<float>(pt.x - dragStartPt_.x) / std::max(1.0f, fit.right - fit.left);
            float dy = static_cast<float>(pt.y - dragStartPt_.y) / std::max(1.0f, fit.bottom - fit.top);
            CropRectNorm c = dragOrigCrop_;
            if (cropDragHandle_ == 8) {
                float cw = c.right - c.left, ch = c.bottom - c.top;
                c.left = std::clamp(c.left + dx, 0.0f, 1.0f - cw);
                c.top = std::clamp(c.top + dy, 0.0f, 1.0f - ch);
                c.right = c.left + cw;
                c.bottom = c.top + ch;
            } else {
                if (cropDragHandle_ == 0 || cropDragHandle_ == 6 || cropDragHandle_ == 7) c.left += dx;
                if (cropDragHandle_ == 2 || cropDragHandle_ == 3 || cropDragHandle_ == 4) c.right += dx;
                if (cropDragHandle_ == 0 || cropDragHandle_ == 1 || cropDragHandle_ == 2) c.top += dy;
                if (cropDragHandle_ == 4 || cropDragHandle_ == 5 || cropDragHandle_ == 6) c.bottom += dy;
                c.clampValid();
            }
            proj_.crop = c;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (selIdx_ >= 0) {
            double trackW = std::max(1.0, static_cast<double>(rcThumbLane_.right - rcThumbLane_.left));
            int64_t deltaSrc = static_cast<int64_t>(std::llround((static_cast<double>(pt.x - dragStartPt_.x) / trackW) * visibleTimelineDurationMs()));

            auto applySpanNonOverlapping = [&](int64_t& s, int64_t& e, int64_t lb, int64_t rb, int64_t minDur) {
                int64_t dur = dragOrigEndMs_ - dragOrigStartMs_;
                if (dragOp_ == DragBlockMove) {
                    s = std::clamp<int64_t>(dragOrigStartMs_ + deltaSrc, lb, std::max<int64_t>(lb, rb - dur));
                    e = s + dur;
                } else if (dragOp_ == DragBlockLeft) {
                    s = std::clamp<int64_t>(dragOrigStartMs_ + deltaSrc, lb, std::max<int64_t>(lb, dragOrigEndMs_ - minDur));
                } else if (dragOp_ == DragBlockRight) {
                    e = std::clamp<int64_t>(dragOrigEndMs_ + deltaSrc, dragOrigStartMs_ + minDur, rb);
                }
            };

            if (selTrack_ == TrackCut && selIdx_ < static_cast<int>(proj_.cutRanges.size())) {
                int64_t lb = 0, rb = 0;
                computeNeighborBounds(proj_.cutRanges, selIdx_, dragOrigStartMs_, dragOrigEndMs_,
                                      proj_.trimStartMs, proj_.trimEndMs, lb, rb);
                applySpanNonOverlapping(proj_.cutRanges[static_cast<size_t>(selIdx_)].startMs,
                                        proj_.cutRanges[static_cast<size_t>(selIdx_)].endMs, lb, rb, 200);
                rebuildTimeline();
            } else if (selTrack_ == TrackZoom && selIdx_ < static_cast<int>(proj_.zooms.size())) {
                std::vector<TimeRange> ranges;
                ranges.reserve(proj_.zooms.size());
                for (const auto& z : proj_.zooms) ranges.push_back({ z.startMs, z.endMs });
                int64_t lb = 0, rb = 0;
                computeNeighborBounds(ranges, selIdx_, dragOrigStartMs_, dragOrigEndMs_,
                                      0, proj_.sourceDurationMs, lb, rb);
                applySpanNonOverlapping(proj_.zooms[static_cast<size_t>(selIdx_)].startMs,
                                        proj_.zooms[static_cast<size_t>(selIdx_)].endMs, lb, rb, 250);
            } else if (selTrack_ == TrackSpeed && selIdx_ < static_cast<int>(proj_.speeds.size())) {
                std::vector<TimeRange> ranges;
                ranges.reserve(proj_.speeds.size());
                for (const auto& sp : proj_.speeds) ranges.push_back({ sp.startMs, sp.endMs });
                int64_t lb = 0, rb = 0;
                computeNeighborBounds(ranges, selIdx_, dragOrigStartMs_, dragOrigEndMs_,
                                      0, proj_.sourceDurationMs, lb, rb);
                applySpanNonOverlapping(proj_.speeds[static_cast<size_t>(selIdx_)].startMs,
                                        proj_.speeds[static_cast<size_t>(selIdx_)].endMs, lb, rb, 250);
                rebuildTimeline();
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        hoverBtn_ = -1;
        hoverZoomCtrl_ = -1;
        hoverCurveBtn_ = -1;
        hoverCloseBtn_ = -1;
        hoverTimelineReset_ = false;
        hoverTimelineScroll_ = false;
        tooltip_.hide();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (dragOp_ != DragNone && dragOp_ != DragTimelinePan) {
            finishActiveDrag(true);
        }
        return 0;
    case WM_CLOSE: {
        // 关闭提示改为自绘卡片：先出卡片，由按钮回调真正关窗（不再弹系统白色 MessageBox）
        requestClose();
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace yg
