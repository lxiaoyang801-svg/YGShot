#include "export_project.h"
#include "video_editor.h"
#include "settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace yg {
namespace {

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string fmtF(float v) {
    char b[64]{};
    snprintf(b, sizeof(b), "%.6f", static_cast<double>(v));
    return b;
}
std::string fmtI(long long v) {
    char b[64]{};
    snprintf(b, sizeof(b), "%lld", v);
    return b;
}

std::vector<std::wstring> splitAll(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t e = s.find(sep, pos);
        out.push_back((e == std::wstring::npos) ? s.substr(pos) : s.substr(pos, e - pos));
        if (e == std::wstring::npos) break;
        pos = e + 1;
    }
    return out;
}

void projPrint(const char* s) {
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

bool readAllBytes(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.assign(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

std::wstring argValue(const std::wstring& cmd, const wchar_t* prefix) {
    size_t pos = cmd.find(prefix);
    if (pos == std::wstring::npos) return {};
    pos += wcslen(prefix);
    if (pos >= cmd.size()) return {};
    if (cmd[pos] == L'"') {
        const size_t end = cmd.find(L'"', pos + 1);
        return (end == std::wstring::npos) ? cmd.substr(pos + 1) : cmd.substr(pos + 1, end - pos - 1);
    }
    const size_t end = cmd.find_first_of(L" \t", pos);
    return (end == std::wstring::npos) ? cmd.substr(pos) : cmd.substr(pos, end - pos);
}

} // namespace

bool writeExportProject(const std::wstring& path, const ExportProjectSpec& spec) {
    const VideoEditProject& p = spec.proj;
    std::string buf = "YGShotProject 1\n";
    auto kv = [&](const char* k, const std::string& v) {
        buf += k;
        buf += '=';
        buf += v;
        buf += '\n';
    };
    kv("source", utf8(p.sourceMp4Path));
    kv("cam", utf8(p.camMp4Path));
    kv("width", fmtI(p.sourceWidth));
    kv("height", fmtI(p.sourceHeight));
    kv("fps", fmtI(p.sourceFps));
    kv("duration", fmtI(p.sourceDurationMs));
    kv("gif", p.exportAsGif ? "1" : "0");
    kv("recResolution", fmtI(spec.recResolution));
    kv("gifFps", fmtI(spec.gifFps));
    kv("gifResolution", fmtI(spec.gifResolution));
    kv("trimStart", fmtI(p.trimStartMs));
    kv("trimEnd", fmtI(p.trimEndMs));
    kv("crop", fmtF(p.crop.left) + "," + fmtF(p.crop.top) + "," + fmtF(p.crop.right) + "," + fmtF(p.crop.bottom));
    kv("ripples", p.showClickRipples ? "1" : "0");
    kv("osd", p.showKeyOsd ? "1" : "0");
    kv("camOverlay", fmtI(p.camOverlay.enabled ? 1 : 0) + "," + fmtI(p.camOverlay.style) + "," +
                         fmtI(p.camOverlay.position) + "," + fmtI(p.camOverlay.mirror ? 1 : 0) + "," +
                         fmtF(p.camOverlay.sizeRatio) + "," + fmtI(p.camOverlay.autoShrinkOnZoom ? 1 : 0));
    kv("zoomEasing", fmtI(static_cast<int>(p.zoomEasing)));
    kv("zoomSmoothConnect", p.zoomSmoothConnect ? "1" : "0");
    kv("zoomFollowSmooth", fmtF(p.zoomFollowSmooth));
    kv("zoomMotionBlur", fmtF(p.zoomMotionBlur));

    for (const auto& r : p.cutRanges) kv("cut", fmtI(r.startMs) + "," + fmtI(r.endMs));
    for (const auto& z : p.zooms) {
        kv("zoom", fmtI(z.startMs) + "," + fmtI(z.endMs) + "," + fmtF(z.scale) + "," +
                       fmtF(z.focusX) + "," + fmtF(z.focusY) + "," +
                       fmtI(z.isSuggestion ? 1 : 0) + "," + fmtI(z.followCursor ? 1 : 0) + "," +
                       fmtI(static_cast<int>(z.easing)) + "," + fmtF(z.motionBlur) + "," + fmtF(z.followSmooth));
    }
    for (const auto& r : p.speeds) kv("speed", fmtI(r.startMs) + "," + fmtI(r.endMs) + "," + fmtF(r.speed));
    for (const auto& c : p.cursorSamples) {
        kv("cursor", fmtI(c.timeMs) + "," + fmtI(static_cast<int>(c.eventType)) + "," +
                         fmtF(c.cx) + "," + fmtF(c.cy));
    }
    for (const auto& k : p.keyEvents) kv("key", fmtI(k.timeMs) + "," + utf8(k.text));

    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == buf.size();
}

bool readExportProject(const std::wstring& path, ExportProjectSpec& out) {
    std::string bytes;
    if (!readAllBytes(path, bytes)) return false;
    const std::wstring text = wide(bytes);
    ExportProjectSpec s;
    VideoEditProject& p = s.proj;
    bool header = false;

    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t e = text.find(L'\n', pos);
        std::wstring line = (e == std::wstring::npos) ? text.substr(pos) : text.substr(pos, e - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (line == L"YGShotProject 1") { header = true; }
        else {
            const size_t eq = line.find(L'=');
            if (eq != std::wstring::npos) {
                const std::wstring key = line.substr(0, eq);
                const std::wstring val = line.substr(eq + 1);
                const long long i = _wtoi64(val.c_str());
                const float f = static_cast<float>(_wtof(val.c_str()));
                const std::vector<std::wstring> a = splitAll(val, L',');
                auto ai = [&](size_t k) -> int { return (k < a.size()) ? _wtoi(a[k].c_str()) : 0; };
                auto af = [&](size_t k) -> float { return (k < a.size()) ? static_cast<float>(_wtof(a[k].c_str())) : 0.0f; };
                auto a64 = [&](size_t k) -> int64_t { return (k < a.size()) ? _wtoi64(a[k].c_str()) : 0; };

                if (key == L"source") p.sourceMp4Path = val;
                else if (key == L"cam") p.camMp4Path = val;
                else if (key == L"width") p.sourceWidth = static_cast<int>(i);
                else if (key == L"height") p.sourceHeight = static_cast<int>(i);
                else if (key == L"fps") p.sourceFps = static_cast<int>(i);
                else if (key == L"duration") p.sourceDurationMs = i;
                else if (key == L"gif") p.exportAsGif = (i != 0);
                else if (key == L"recResolution") s.recResolution = static_cast<int>(i);
                else if (key == L"gifFps") s.gifFps = static_cast<int>(i);
                else if (key == L"gifResolution") s.gifResolution = static_cast<int>(i);
                else if (key == L"trimStart") p.trimStartMs = i;
                else if (key == L"trimEnd") p.trimEndMs = i;
                else if (key == L"crop") {
                    p.crop.left = af(0); p.crop.top = af(1); p.crop.right = af(2); p.crop.bottom = af(3);
                    p.crop.clampValid();
                }
                else if (key == L"ripples") p.showClickRipples = (i != 0);
                else if (key == L"osd") p.showKeyOsd = (i != 0);
                else if (key == L"camOverlay") {
                    p.camOverlay.enabled = (ai(0) != 0);
                    p.camOverlay.style = ai(1);
                    p.camOverlay.position = ai(2);
                    p.camOverlay.mirror = (ai(3) != 0);
                    p.camOverlay.sizeRatio = af(4);
                    p.camOverlay.autoShrinkOnZoom = (ai(5) != 0);
                }
                else if (key == L"zoomEasing") p.zoomEasing = static_cast<ZoomEasingMode>(std::clamp(static_cast<int>(i), 0, 2));
                else if (key == L"zoomSmoothConnect") p.zoomSmoothConnect = (i != 0);
                else if (key == L"zoomFollowSmooth") p.zoomFollowSmooth = f;
                else if (key == L"zoomMotionBlur") p.zoomMotionBlur = f;
                else if (key == L"cut") p.cutRanges.push_back(TimeRange{ a64(0), a64(1) });
                else if (key == L"zoom") {
                    ZoomRegion z;
                    z.startMs = a64(0); z.endMs = a64(1);
                    z.scale = af(2); z.focusX = af(3); z.focusY = af(4);
                    z.isSuggestion = (ai(5) != 0);
                    z.followCursor = (ai(6) != 0);
                    z.easing = static_cast<ZoomEasingMode>(std::clamp(ai(7), 0, 2));
                    z.motionBlur = af(8); z.followSmooth = af(9);
                    p.zooms.push_back(z);
                }
                else if (key == L"speed") p.speeds.push_back(SpeedRegion{ a64(0), a64(1), af(2) });
                else if (key == L"cursor") {
                    CursorSample c;
                    c.timeMs = a64(0);
                    c.eventType = static_cast<CursorEventType>(std::clamp(ai(1), 0, 3));
                    c.cx = af(2); c.cy = af(3);
                    p.cursorSamples.push_back(c);
                }
                else if (key == L"key") {
                    size_t comma = val.find(L',');
                    KeystrokeEvent k;
                    k.timeMs = (comma == std::wstring::npos) ? _wtoi64(val.c_str()) : _wtoi64(val.substr(0, comma).c_str());
                    if (comma != std::wstring::npos) k.text = val.substr(comma + 1);
                    p.keyEvents.push_back(k);
                }
            }
        }
        if (e == std::wstring::npos) break;
        pos = e + 1;
    }
    if (!header) return false;
    out = std::move(s);
    return true;
}

bool registerYgprojAssociation() {
    wchar_t exe[MAX_PATH * 2]{};
    if (!GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe))) return false;
    const wchar_t* progId = L"YGShot.Project";
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\.ygproj", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    RegSetValueExW(k, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(progId),
                   static_cast<DWORD>((wcslen(progId) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\YGShot.Project\\shell\\open\\command", 0,
                        nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    wchar_t cmd[MAX_PATH * 2 + 64]{};
    swprintf_s(cmd, L"\"%s\" --open-project=\"%%1\"", exe);
    const bool ok = RegSetValueExW(k, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd),
                                   static_cast<DWORD>((wcslen(cmd) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

int runExportProjectTestCli() {
    ExportProjectSpec s;
    VideoEditProject& p = s.proj;
    p.sourceMp4Path = L"C:\\中文 目录\\YGShot_20261213_163900.mp4";
    p.camMp4Path = L"C:\\中文 目录\\cam.mp4";
    p.sourceWidth = 1920; p.sourceHeight = 1080; p.sourceFps = 60; p.sourceDurationMs = 123456;
    p.exportAsGif = false;
    s.recResolution = 1; s.gifFps = 12; s.gifResolution = 2;
    p.trimStartMs = 100; p.trimEndMs = 120000;
    p.crop = CropRectNorm{ 0.1f, 0.2f, 0.9f, 0.8f };
    p.showClickRipples = true; p.showKeyOsd = true;
    p.camOverlay = CamOverlayConfig{ true, 2, 3, false, 0.25f, false };
    p.zoomEasing = ZoomEasingMode::Spring; p.zoomSmoothConnect = false;
    p.zoomFollowSmooth = 0.75f; p.zoomMotionBlur = 0.5f;
    p.cutRanges.push_back(TimeRange{ 1000, 2000 });
    ZoomRegion z;
    z.startMs = 3000; z.endMs = 4000; z.scale = 1.8f; z.focusX = 0.25f; z.focusY = 0.75f;
    z.isSuggestion = true; z.followCursor = false; z.motionBlur = 0.3f;
    z.easing = ZoomEasingMode::Quintic; z.followSmooth = 0.6f;
    p.zooms.push_back(z);
    p.speeds.push_back(SpeedRegion{ 5000, 6000, 2.0f });
    p.cursorSamples.push_back(CursorSample{ 1234, 0.125f, 0.875f, CursorEventType::LeftClick });
    p.keyEvents.push_back(KeystrokeEvent{ 2345, L"Ctrl + C, 测试" });

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(tmp), tmp);
    const std::wstring path1 = std::wstring(tmp) + L"ygshot_export_project_test.ygproj";
    const std::wstring path2 = std::wstring(tmp) + L"ygshot_export_project_test_2.ygproj";
    if (!writeExportProject(path1, s)) {
        projPrint("PROJECT-TEST ERROR: write failed\r\n");
        return 2;
    }
    ExportProjectSpec r;
    const bool readOk = readExportProject(path1, r);
    const bool writeOk = readOk && writeExportProject(path2, r);
    std::string b1, b2;
    const bool bytesOk = writeOk && readAllBytes(path1, b1) && readAllBytes(path2, b2) && b1 == b2;
    const bool fieldsOk = readOk &&
        r.proj.sourceMp4Path == p.sourceMp4Path && r.proj.camMp4Path == p.camMp4Path &&
        r.proj.sourceWidth == p.sourceWidth && r.proj.sourceFps == p.sourceFps &&
        r.recResolution == s.recResolution &&
        r.proj.cutRanges.size() == 1 && r.proj.zooms.size() == 1 && r.proj.speeds.size() == 1 &&
        r.proj.cursorSamples.size() == 1 && r.proj.keyEvents.size() == 1 &&
        r.proj.keyEvents[0].text == L"Ctrl + C, 测试" &&
        r.proj.zooms[0].easing == ZoomEasingMode::Quintic &&
        r.proj.cursorSamples[0].eventType == CursorEventType::LeftClick;
    DeleteFileW(path1.c_str());
    DeleteFileW(path2.c_str());
    char line[256]{};
    snprintf(line, sizeof(line), "PROJECT-TEST read=%d bytes_identical=%d fields=%d bytes=%d\r\n",
             readOk ? 1 : 0, bytesOk ? 1 : 0, fieldsOk ? 1 : 0, static_cast<int>(b1.size()));
    projPrint(line);
    return (readOk && bytesOk && fieldsOk) ? 0 : 3;
}

int runExportProjectCli(const std::wstring& cmdLine) {
    const std::wstring projPath = argValue(cmdLine, L"--export-project=");
    if (projPath.empty()) {
        projPrint("EXPORT-PROJECT ERROR: missing --export-project=<path>\r\n");
        return 2;
    }
    ExportProjectSpec spec;
    if (!readExportProject(projPath, spec)) {
        projPrint("EXPORT-PROJECT ERROR: cannot read project file\r\n");
        return 3;
    }

    // 加速导出调参：只覆盖项目元数据/导出设置，不改任何像素与编码路径
    const std::wstring fpsArg = argValue(cmdLine, L"--fps=");
    if (!fpsArg.empty()) {
        const int fps = _wtoi(fpsArg.c_str());
        if (fps == 30 || fps == 60 || fps == 120) spec.proj.sourceFps = fps;
    }
    const std::wstring resArg = argValue(cmdLine, L"--resolution=");
    if (!resArg.empty()) {
        const int res = _wtoi(resArg.c_str());
        if (res == 0 || res == 1 || res == 2) spec.recResolution = res;
    }
    const std::wstring repeatArg = argValue(cmdLine, L"--repeat=");
    int repeat = repeatArg.empty() ? 1 : _wtoi(repeatArg.c_str());
    repeat = std::clamp(repeat, 1, 50);
    const std::wstring outPath = argValue(cmdLine, L"--out=");

    AppSettings settings = loadAppSettings();
    settings.recResolution = spec.recResolution;
    settings.gifFps = spec.gifFps;
    settings.gifResolution = spec.gifResolution;
    // 加速导出调参：只切换已有编码档位（0=硬编 / 1=软编），不改任何画质参数（R13）
    const std::wstring encArg = argValue(cmdLine, L"--encoder=");
    if (!encArg.empty()) {
        const int enc = _wtoi(encArg.c_str());
        if (enc == 0 || enc == 1) settings.recEncoder = enc;
    }

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(tmpDir), tmpDir);
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    int okCount = 0;
    long long totalMs = 0, minMs = 0x7fffffffffffffffLL, maxMs = 0;

    char line[1024]{};
    snprintf(line, sizeof(line), "EXPORT-PROJECT file=%s repeat=%d fps=%d resolution=%d encoder=%d\r\n",
             utf8(projPath).c_str(), repeat, spec.proj.sourceFps, spec.recResolution, settings.recEncoder);
    projPrint(line);
    // 后端决策结构化记录（Recordly backendPolicy 范式）：为什么走整片重编码、
    // 为什么不做区间混拼，全部可观测，不改任何导出行为
    std::string backendReason = "effects_present";
    if (spec.proj.zooms.empty() && !spec.proj.showClickRipples && !spec.proj.showKeyOsd) {
        backendReason = "no_effects";
    }
    // 区间混拼要求段间同帧率/同 SPS-PPS；实证源片原生帧率与导出固定 fps 不同，直接禁用
    const char* intermix = "unsupported_fps_mismatch";
    snprintf(line, sizeof(line), "EXPORT-BACKEND policy=full_reencode reason=%s intermix=%s\r\n",
             backendReason.c_str(), intermix);
    projPrint(line);

    for (int i = 0; i < repeat; ++i) {
        const std::wstring dst = outPath.empty()
            ? std::wstring(tmpDir) + L"ygshot_export_project_" + std::to_wstring(i) + L".mp4"
            : outPath;
        QueryPerformanceCounter(&t0);
        VideoEditorWindow w;
        const auto r = w.exportHeadless(spec.proj, settings, dst, spec.proj.exportAsGif);
        QueryPerformanceCounter(&t1);
        const long long ms = (freq.QuadPart > 0)
            ? static_cast<long long>((t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart) : 0;
        if (r.ok) ++okCount;
        totalMs += ms;
        minMs = std::min(minMs, ms);
        maxMs = std::max(maxMs, ms);
        LARGE_INTEGER sz{};
        HANDLE hf = CreateFileW(dst.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            GetFileSizeEx(hf, &sz);
            CloseHandle(hf);
        }
        snprintf(line, sizeof(line), "[%d] ok=%d cancelled=%d ms=%lld seg=%d bytes=%lld%s%s\r\n",
                 i + 1, r.ok ? 1 : 0, r.cancelled ? 1 : 0, ms, r.segments,
                 static_cast<long long>(sz.QuadPart),
                 r.error.empty() ? "" : " err=", r.error.empty() ? "" : utf8(r.error).c_str());
        projPrint(line);
        if (outPath.empty()) DeleteFileW(dst.c_str());
    }
    const double errRate = 100.0 * (repeat - okCount) / repeat;
    snprintf(line, sizeof(line),
             "SUMMARY ok=%d/%d err_rate=%.2f%% avg_ms=%lld min_ms=%lld max_ms=%lld\r\n",
             okCount, repeat, errRate, totalMs / repeat, minMs, maxMs);
    projPrint(line);
    return (okCount == repeat) ? 0 : 4;
}

}
