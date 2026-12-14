#include "ocr_worker.h"
#include "overlay_pack.h"
#include <cstring>

namespace yg {

namespace {

constexpr uint32_t kOcrProtoMagic = 0x59474F43u; // "YGOC"
enum : uint32_t {
    kCmdRecognize = 1,
    kCmdShutdown  = 2,
};

bool writeExact(HANDLE h, const void* data, size_t bytes, HANDLE ovEv = nullptr) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < bytes) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(1024 * 1024, bytes - sent));
        DWORD written = 0;
        if (ovEv) {
            ResetEvent(ovEv);
            OVERLAPPED ov{};
            ov.hEvent = ovEv;
            BOOL ok = WriteFile(h, p + sent, chunk, &written, &ov);
            if (!ok) {
                if (GetLastError() != ERROR_IO_PENDING) return false;
                if (!GetOverlappedResult(h, &ov, &written, TRUE)) return false;
            }
        } else {
            if (!WriteFile(h, p + sent, chunk, &written, nullptr)) return false;
        }
        if (written == 0) return false;
        sent += written;
    }
    return true;
}

bool readExact(HANDLE h, void* data, size_t bytes, HANDLE ovEv = nullptr) {
    auto* p = static_cast<uint8_t*>(data);
    size_t gotTotal = 0;
    while (gotTotal < bytes) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(1024 * 1024, bytes - gotTotal));
        DWORD got = 0;
        if (ovEv) {
            ResetEvent(ovEv);
            OVERLAPPED ov{};
            ov.hEvent = ovEv;
            BOOL ok = ReadFile(h, p + gotTotal, chunk, &got, &ov);
            if (!ok) {
                if (GetLastError() != ERROR_IO_PENDING) return false;
                if (!GetOverlappedResult(h, &ov, &got, TRUE)) return false;
            }
        } else {
            if (!ReadFile(h, p + gotTotal, chunk, &got, nullptr)) return false;
        }
        if (got == 0) return false;
        gotTotal += got;
    }
    return true;
}

bool writeWStr(HANDLE h, const std::wstring& s, HANDLE ovEv = nullptr) {
    uint32_t len = static_cast<uint32_t>(s.size());
    return writeExact(h, &len, sizeof(len), ovEv) &&
           (len == 0 || writeExact(h, s.data(), len * sizeof(wchar_t), ovEv));
}

bool readWStr(HANDLE h, std::wstring& s, HANDLE ovEv = nullptr) {
    uint32_t len = 0;
    if (!readExact(h, &len, sizeof(len), ovEv) || len > 16 * 1024 * 1024) return false;
    s.resize(len);
    return len == 0 || readExact(h, s.data(), len * sizeof(wchar_t), ovEv);
}

bool writeOcrResult(HANDLE h, const OcrResult& r, HANDLE ovEv = nullptr) {
    uint32_t ok = r.ok ? 1u : 0u;
    uint32_t isTbl = r.isTable ? 1u : 0u;
    uint32_t nLines = static_cast<uint32_t>(r.lines.size());
    if (!writeExact(h, &ok, 4, ovEv) || !writeExact(h, &isTbl, 4, ovEv) ||
        !writeExact(h, &r.msFind, sizeof(double), ovEv) || !writeExact(h, &r.msRead, sizeof(double), ovEv) ||
        !writeWStr(h, r.error, ovEv) || !writeWStr(h, r.plainText, ovEv) || !writeWStr(h, r.tableText, ovEv) ||
        !writeExact(h, &nLines, 4, ovEv)) {
        return false;
    }
    for (const auto& ln : r.lines) {
        uint8_t rot = ln.rotated ? 1u : 0u;
        if (!writeExact(h, &ln.rc, sizeof(RECT), ovEv) || !writeExact(h, &ln.score, sizeof(float), ovEv) ||
            !writeExact(h, &ln.row, sizeof(int), ovEv) || !writeExact(h, &ln.paragraphId, sizeof(int), ovEv) ||
            !writeExact(h, &rot, sizeof(uint8_t), ovEv) ||
            !writeExact(h, &ln.cx, sizeof(float), ovEv) || !writeExact(h, &ln.cy, sizeof(float), ovEv) ||
            !writeExact(h, &ln.rw, sizeof(float), ovEv) || !writeExact(h, &ln.rh, sizeof(float), ovEv) ||
            !writeExact(h, &ln.angleRad, sizeof(float), ovEv) ||
            !writeWStr(h, ln.text, ovEv)) {
            return false;
        }
    }
    return true;
}

bool readOcrResult(HANDLE h, OcrResult& r) {
    uint32_t ok = 0, isTbl = 0, nLines = 0;
    if (!readExact(h, &ok, 4) || !readExact(h, &isTbl, 4) ||
        !readExact(h, &r.msFind, sizeof(double)) || !readExact(h, &r.msRead, sizeof(double)) ||
        !readWStr(h, r.error) || !readWStr(h, r.plainText) || !readWStr(h, r.tableText) ||
        !readExact(h, &nLines, 4) || nLines > 100000) {
        return false;
    }
    r.ok = (ok != 0);
    r.isTable = (isTbl != 0);
    r.lines.resize(nLines);
    for (uint32_t i = 0; i < nLines; ++i) {
        auto& ln = r.lines[i];
        uint8_t rot = 0;
        if (!readExact(h, &ln.rc, sizeof(RECT)) || !readExact(h, &ln.score, sizeof(float)) ||
            !readExact(h, &ln.row, sizeof(int)) || !readExact(h, &ln.paragraphId, sizeof(int)) ||
            !readExact(h, &rot, sizeof(uint8_t)) ||
            !readExact(h, &ln.cx, sizeof(float)) || !readExact(h, &ln.cy, sizeof(float)) ||
            !readExact(h, &ln.rw, sizeof(float)) || !readExact(h, &ln.rh, sizeof(float)) ||
            !readExact(h, &ln.angleRad, sizeof(float)) ||
            !readWStr(h, ln.text)) {
            return false;
        }
        ln.rotated = (rot != 0);
    }
    return true;
}

std::wstring extractArgValue(const std::wstring& cmd, const wchar_t* prefix) {
    size_t pos = cmd.find(prefix);
    if (pos == std::wstring::npos) return {};
    pos += wcslen(prefix);
    if (pos >= cmd.size()) return {};
    if (cmd[pos] == L'"') {
        size_t end = cmd.find(L'"', pos + 1);
        return (end == std::wstring::npos) ? cmd.substr(pos + 1) : cmd.substr(pos + 1, end - pos - 1);
    }
    size_t end = cmd.find_first_of(L" \t", pos);
    return (end == std::wstring::npos) ? cmd.substr(pos) : cmd.substr(pos, end - pos);
}

constexpr uint64_t kMaxOcrPixels = 40000000ull; // OCR 管线单次识别上限（4000 万像素，客户端与服务端共用）

bool loadImageFileToBuffer(const std::wstring& path, ImageBuffer& out) {
    if (!gfx().init()) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(gfx().wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(gfx().wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    if (static_cast<uint64_t>(w) * h > kMaxImagePixels) return false;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.pixels.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(w * 4),
                                      static_cast<UINT>(out.pixels.size()), out.pixels.data()));
}

} // namespace

int runOcrWorkerMain(const std::wstring& cmdLine) {
    std::wstring pipe = extractArgValue(cmdLine, L"--pipe=");
    if (pipe.empty()) return 1;

    DWORD idleMs = 30000;
    std::wstring idleStr = extractArgValue(cmdLine, L"--idle=");
    if (!idleStr.empty()) {
        int sec = _wtoi(idleStr.c_str());
        if (sec >= 2 && sec <= 600) idleMs = static_cast<DWORD>(sec) * 1000;
    }

    OcrEngine engine;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return 2;

    for (;;) {
        HANDLE hPipe = CreateNamedPipeW(
            pipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 256 * 1024, 256 * 1024, 0, nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) break;

        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        BOOL connected = ConnectNamedPipe(hPipe, &ov);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                DWORD w = WaitForSingleObject(ev, idleMs);
                if (w != WAIT_OBJECT_0) {
                    // 空闲超时：立即结束 Worker 进程，100% 归还物理内存给操作系统
                    CancelIo(hPipe);
                    CloseHandle(hPipe);
                    break;
                }
                DWORD dummy = 0;
                connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }
        if (!connected) {
            CloseHandle(hPipe);
            continue;
        }

        // 服务端管道带 FILE_FLAG_OVERLAPPED，所有读写必须传入 OVERLAPPED 事件
        uint32_t magic = 0, cmd = 0;
        bool shouldExit = false;
        if (readExact(hPipe, &magic, 4, ev) && magic == kOcrProtoMagic && readExact(hPipe, &cmd, 4, ev)) {
            if (cmd == kCmdShutdown) {
                shouldExit = true;
            } else if (cmd == kCmdRecognize) {
                int32_t w = 0, h = 0;
                float dpi = 1.0f;
                if (readExact(hPipe, &w, 4, ev) && readExact(hPipe, &h, 4, ev) && readExact(hPipe, &dpi, 4, ev) &&
                    w > 0 && h > 0 && static_cast<uint64_t>(w) * h <= kMaxOcrPixels) {
                    const size_t nbytes = static_cast<size_t>(w) * h * 4;
                    std::vector<uint8_t> pixels(nbytes);
                    if (readExact(hPipe, pixels.data(), nbytes, ev)) {
                        OcrResult res;
                        if (!engine.isLoaded()) {
                            std::wstring packDir, packErr;
                            if (!ensurePackReady("ocr", packDir, &packErr)) {
                                res.error = packErr.empty() ? L"OCR 组件未就绪" : packErr;
                            } else if (!engine.load(packDir)) {
                                res.error = engine.lastError();
                            }
                        }
                        if (engine.isLoaded()) {
                            res = engine.run(reinterpret_cast<const uint32_t*>(pixels.data()), w, w, h, dpi);
                        }
                        writeOcrResult(hPipe, res, ev);
                        FlushFileBuffers(hPipe);
                    }
                }
            }
        }

        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        if (shouldExit) break;
    }

    CloseHandle(ev);
    engine.unload();
    return 0;
}

int runOcrFileCli(const std::wstring& cmdLine) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring imgPath = extractArgValue(cmdLine, L"--ocr-file=");
    std::wstring outPath = extractArgValue(cmdLine, L"--ocr-out=");

    ImageBuffer img;
    OcrResult res;
    if (imgPath.empty() || !loadImageFileToBuffer(imgPath, img)) {
        res.error = L"无法读取输入图像文件";
    } else {
        std::wstring packDir, packErr;
        OcrEngine engine;
        if (!ensurePackReady("ocr", packDir, &packErr)) {
            res.error = packErr;
        } else if (!engine.load(packDir)) {
            res.error = engine.lastError();
        } else {
            res = engine.run(reinterpret_cast<const uint32_t*>(img.pixels.data()),
                             img.width, img.width, img.height, 1.0f);
        }
    }

    std::wstring report;
    if (!res.ok) {
        report = L"ERROR: " + res.error + L"\r\n";
    } else {
        wchar_t hdr[256]{};
        swprintf_s(hdr, L"OK | lines=%zu | isTable=%d | msFind=%.1f | msRead=%.1f\r\n",
                   res.lines.size(), res.isTable ? 1 : 0, res.msFind, res.msRead);
        report = hdr;
        for (const auto& ln : res.lines) {
            wchar_t lb[256]{};
            swprintf_s(lb, L"  [%ld,%ld,%ld,%ld] score=%.3f: ", ln.rc.left, ln.rc.top, ln.rc.right, ln.rc.bottom, ln.score);
            report += lb + ln.text + L"\r\n";
        }
        report += L"--- PLAIN ---\r\n" + res.plainText + L"\r\n";
        if (res.isTable) {
            report += L"--- TABLE ---\r\n" + res.tableText + L"\r\n";
        }
    }

    if (!outPath.empty()) {
        int u8len = WideCharToMultiByte(CP_UTF8, 0, report.c_str(), static_cast<int>(report.size()),
                                        nullptr, 0, nullptr, nullptr);
        std::string u8(static_cast<size_t>(std::max(0, u8len)), '\0');
        if (u8len > 0) {
            WideCharToMultiByte(CP_UTF8, 0, report.c_str(), static_cast<int>(report.size()),
                                u8.data(), u8len, nullptr, nullptr);
        }
        HANDLE hf = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &written, nullptr);
            CloseHandle(hf);
        }
    }

    gfx().release();
    if (SUCCEEDED(comHr)) CoUninitialize();
    return res.ok ? 0 : 1;
}

OcrClient& OcrClient::instance() {
    static OcrClient inst;
    return inst;
}

std::wstring OcrClient::pipeName() const {
    return L"\\\\.\\pipe\\YGShot_OCR_" + std::to_wstring(GetCurrentProcessId());
}

bool OcrClient::ensureWorkerRunning(std::wstring& outErr) {
    // 串行化「拉起 Worker」：多个识别线程同时命中未就绪状态时只允许一个 CreateProcess，
    // 避免连点 OCR 拉起两个 Worker 各占一份模型内存（另一个要空转 30 秒才退出）。
    static std::mutex spawnMu;
    std::lock_guard<std::mutex> spawnLock(spawnMu);

    std::wstring pipe = pipeName();
    if (WaitNamedPipeW(pipe.c_str(), 120)) return true;

    wchar_t exePath[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" --worker=ocr --pipe=" + pipe + L" --idle=30";

    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(exePath, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        outErr = L"无法启动 OCR 后台进程";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    // 轮询等待 Worker 创建好命名管道（最多等 5 秒）
    for (int i = 0; i < 50; ++i) {
        if (WaitNamedPipeW(pipe.c_str(), 100)) return true;
        Sleep(50);
    }
    outErr = L"等待 OCR 后台进程就绪超时";
    return false;
}

OcrResult OcrClient::recognize(const ImageBuffer& img, float dpiScale) {
    OcrResult res;
    if (img.empty()) {
        res.error = L"待识别图像为空";
        return res;
    }
    if (static_cast<uint64_t>(img.width) * static_cast<uint64_t>(img.height) > kMaxOcrPixels) {
        res.error = L"图像像素超过 OCR 上限（4000 万像素），请缩小选区后重试";
        return res;
    }

    std::wstring err;
    if (!ensureWorkerRunning(err)) {
        res.error = err;
        return res;
    }

    std::wstring pipe = pipeName();
    HANDLE hPipe = INVALID_HANDLE_VALUE;
    for (int retry = 0; retry < 10; ++retry) {
        hPipe = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hPipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(pipe.c_str(), 500);
        } else {
            Sleep(50);
        }
    }
    if (hPipe == INVALID_HANDLE_VALUE) {
        res.error = L"连接 OCR 后台进程失败";
        return res;
    }

    uint32_t magic = kOcrProtoMagic, cmd = kCmdRecognize;
    int32_t w = img.width, h = img.height;
    bool ok = writeExact(hPipe, &magic, 4) &&
              writeExact(hPipe, &cmd, 4) &&
              writeExact(hPipe, &w, 4) &&
              writeExact(hPipe, &h, 4) &&
              writeExact(hPipe, &dpiScale, 4) &&
              writeExact(hPipe, img.pixels.data(), img.pixels.size()) &&
              readOcrResult(hPipe, res);
    CloseHandle(hPipe);

    if (!ok && res.error.empty()) {
        res.error = L"与 OCR 后台进程通信中断";
    }
    return res;
}

void OcrClient::shutdownWorker() {
    std::wstring pipe = pipeName();
    if (!WaitNamedPipeW(pipe.c_str(), 50)) return;
    HANDLE hPipe = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hPipe == INVALID_HANDLE_VALUE) return;
    uint32_t magic = kOcrProtoMagic, cmd = kCmdShutdown;
    writeExact(hPipe, &magic, 4);
    writeExact(hPipe, &cmd, 4);
    CloseHandle(hPipe);
}

} // namespace yg
