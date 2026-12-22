#include "translate_worker.h"
#include "translate_online.h"
#include "overlay_pack.h"
#include "settings.h"

namespace yg {

namespace {

constexpr uint32_t kTransProtoMagic = 0x59475452u; // "YGTR"
enum : uint32_t {
    kCmdTranslate = 1,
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
    if (!readExact(h, &len, sizeof(len), ovEv) || len > 4 * 1024 * 1024) return false;
    s.resize(len);
    return len == 0 || readExact(h, s.data(), len * sizeof(wchar_t), ovEv);
}

bool writeResult(HANDLE h, const TranslateBatchResult& r, HANDLE ovEv = nullptr) {
    uint32_t ok = r.ok ? 1u : 0u;
    uint32_t n = static_cast<uint32_t>(r.lines.size());
    if (!writeExact(h, &ok, 4, ovEv) || !writeExact(h, &r.elapsedMs, sizeof(double), ovEv) ||
        !writeWStr(h, r.error, ovEv) || !writeWStr(h, r.direction, ovEv) || !writeExact(h, &n, 4, ovEv)) {
        return false;
    }
    for (const auto& s : r.lines) {
        if (!writeWStr(h, s, ovEv)) return false;
    }
    return true;
}

bool readResult(HANDLE h, TranslateBatchResult& r) {
    uint32_t ok = 0, n = 0;
    if (!readExact(h, &ok, 4) || !readExact(h, &r.elapsedMs, sizeof(double)) ||
        !readWStr(h, r.error) || !readWStr(h, r.direction) || !readExact(h, &n, 4) || n > 100000) {
        return false;
    }
    r.ok = (ok != 0);
    r.lines.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        if (!readWStr(h, r.lines[i])) return false;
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

} // namespace

int runTranslateWorkerMain(const std::wstring& cmdLine) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring pipe = extractArgValue(cmdLine, L"--pipe=");
    if (pipe.empty()) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        return 1;
    }

    DWORD idleMs = 30000;
    std::wstring idleStr = extractArgValue(cmdLine, L"--idle=");
    if (!idleStr.empty()) {
        int sec = _wtoi(idleStr.c_str());
        if (sec >= 2 && sec <= 600) idleMs = static_cast<DWORD>(sec) * 1000;
    }

    TranslateEngine engine;
    std::wstring cachedPackDir;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        return 2;
    }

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

        uint32_t magic = 0, cmd = 0;
        bool shouldExit = false;
        if (readExact(hPipe, &magic, 4, ev) && magic == kTransProtoMagic && readExact(hPipe, &cmd, 4, ev)) {
            if (cmd == kCmdShutdown) {
                shouldExit = true;
            } else if (cmd == kCmdTranslate) {
                std::wstring srcLang, tgtLang;
                uint32_t nLines = 0;
                if (readWStr(hPipe, srcLang, ev) && readWStr(hPipe, tgtLang, ev) &&
                    readExact(hPipe, &nLines, 4, ev) && nLines <= 100000) {
                    std::vector<std::wstring> lines(nLines);
                    bool readOk = true;
                    for (uint32_t i = 0; i < nLines; ++i) {
                        if (!readWStr(hPipe, lines[i], ev)) { readOk = false; break; }
                    }
                    if (readOk) {
                        TranslateBatchResult res;
                        if (cachedPackDir.empty()) {
                            std::wstring packErr;
                            if (!ensurePackReady("translate", cachedPackDir, &packErr)) {
                                res.error = packErr.empty() ? getTranslateMissingHint() : packErr;
                            }
                        }
                        if (!cachedPackDir.empty()) {
                            res = engine.translateBatch(cachedPackDir, lines, srcLang, tgtLang);
                        }
                        writeResult(hPipe, res, ev);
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
    if (SUCCEEDED(comHr)) CoUninitialize();
    return 0;
}

int runTranslateTestCli(const std::wstring& cmdLine) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring text = extractArgValue(cmdLine, L"--translate-test=");
    std::wstring dir  = extractArgValue(cmdLine, L"--dir=");
    std::wstring outPath = extractArgValue(cmdLine, L"--out=");

    std::wstring src = L"auto", tgt = L"auto";
    if (_wcsicmp(dir.c_str(), L"en-zh") == 0) { src = L"en"; tgt = L"zh"; }
    else if (_wcsicmp(dir.c_str(), L"zh-en") == 0) { src = L"zh"; tgt = L"en"; }

    // 支持用 "|" 分隔多行测试句子
    std::vector<std::wstring> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t bar = text.find(L'|', start);
        if (bar == std::wstring::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, bar - start));
        start = bar + 1;
    }

    TranslateBatchResult res;
    std::wstring onlineMode = extractArgValue(cmdLine, L"--online=");
    if (!onlineMode.empty()) {
        AppSettings onlineCfg = loadAppSettings();
        if (_wcsicmp(onlineMode.c_str(), L"bilibili") == 0) {
            onlineCfg.translateProvider = TranslateBilibili;
            auto& p = onlineCfg.onlineProfile(TranslateBilibili);
            if (p.baseUrl.empty()) p.baseUrl = defaultTranslateBaseUrl(TranslateBilibili);
            if (p.model.empty()) p.model = defaultTranslateModel(TranslateBilibili);
        } else if (_wcsicmp(onlineMode.c_str(), L"doubao") == 0) {
            onlineCfg.translateProvider = TranslateDoubao;
        }
        res = translateOnlineBatch(onlineCfg, lines, src, tgt);
    } else {
        std::wstring packDir, packErr;
        if (!ensurePackReady("translate", packDir, &packErr)) {
            res.error = packErr.empty() ? L"未找到离线翻译包" : packErr;
        } else {
            TranslateEngine engine;
            res = engine.translateBatch(packDir, lines, src, tgt);
        }
    }

    std::wstring report;
    if (!res.ok) {
        report = L"ERROR: " + res.error + L"\r\n";
    } else {
        wchar_t hdr[256]{};
        swprintf_s(hdr, L"OK | dir=%s | lines=%zu | ms=%.1f\r\n",
                   res.direction.c_str(), res.lines.size(), res.elapsedMs);
        report = hdr;
        for (size_t i = 0; i < res.lines.size(); ++i) {
            report += L"[" + std::to_wstring(i) + L"] " + lines[i] + L"  =>  " + res.lines[i] + L"\r\n";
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

    if (SUCCEEDED(comHr)) CoUninitialize();
    return res.ok ? 0 : 1;
}

TranslateClient& TranslateClient::instance() {
    static TranslateClient inst;
    return inst;
}

std::wstring TranslateClient::pipeName() const {
    return L"\\\\.\\pipe\\YGShot_TR_" + std::to_wstring(GetCurrentProcessId());
}

bool TranslateClient::ensureWorkerRunning(std::wstring& outErr) {
    static std::mutex spawnMu;
    std::lock_guard<std::mutex> spawnLock(spawnMu);
    std::wstring pipe = pipeName();
    if (WaitNamedPipeW(pipe.c_str(), 120)) return true;

    wchar_t exePath[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" --worker=translate --pipe=" + pipe + L" --idle=30";

    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(exePath, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        outErr = L"无法启动离线翻译后台进程";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    for (int i = 0; i < 50; ++i) {
        if (WaitNamedPipeW(pipe.c_str(), 100)) return true;
        Sleep(50);
    }
    outErr = L"等待离线翻译后台进程就绪超时";
    return false;
}

TranslateBatchResult TranslateClient::translateLines(const std::vector<std::wstring>& lines,
                                                     const std::wstring& srcLang,
                                                     const std::wstring& tgtLang) {
    TranslateBatchResult res;
    if (lines.empty()) {
        res.error = L"待翻译文本为空";
        return res;
    }

    // 若用户已在「设置 → 翻译」切换到在线引擎，直接走 WinHTTP 在线接口（零 Worker 进程开销）
    const AppSettings curSettings = getActiveAppSettings();
    if (curSettings.translateProvider != TranslateOffline) {
        return translateOnlineBatch(curSettings, lines, srcLang, tgtLang);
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
        res.error = L"连接离线翻译后台进程失败";
        return res;
    }

    uint32_t magic = kTransProtoMagic, cmd = kCmdTranslate;
    uint32_t n = static_cast<uint32_t>(lines.size());
    bool ok = writeExact(hPipe, &magic, 4) &&
              writeExact(hPipe, &cmd, 4) &&
              writeWStr(hPipe, srcLang) &&
              writeWStr(hPipe, tgtLang) &&
              writeExact(hPipe, &n, 4);
    for (uint32_t i = 0; ok && i < n; ++i) {
        ok = writeWStr(hPipe, lines[i]);
    }
    if (ok) {
        ok = readResult(hPipe, res);
    }
    CloseHandle(hPipe);

    if (!ok && res.error.empty()) {
        res.error = L"与离线翻译后台进程通信中断";
    }
    return res;
}

void TranslateClient::shutdownWorker() {
    std::wstring pipe = pipeName();
    if (!WaitNamedPipeW(pipe.c_str(), 50)) return;
    HANDLE hPipe = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hPipe == INVALID_HANDLE_VALUE) return;
    uint32_t magic = kTransProtoMagic, cmd = kCmdShutdown;
    writeExact(hPipe, &magic, 4);
    writeExact(hPipe, &cmd, 4);
    CloseHandle(hPipe);
}

} // namespace yg
