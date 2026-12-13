#include "export_bench.h"

// 开发期性能探针，默认不参与编译（不进入产品运行路径、不产生任何代码）。
// 需要时：cmake -DYGSHOT_ENABLE_BENCH=ON 重新配置，或临时 define YGSHOT_ENABLE_BENCH。
#if defined(YGSHOT_ENABLE_BENCH)

#include "screen_recorder.h"

#include <psapi.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace yg {

namespace {

std::wstring argValue(const std::wstring& cmd, const wchar_t* prefix) {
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

void benchPrint(const char* s) {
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

SIZE_T workingSetBytes() {
    PROCESS_MEMORY_COUNTERS pmc{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
    return pmc.WorkingSetSize;
}

double processCpuSeconds() {
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    ULARGE_INTEGER kk{}, uu{};
    kk.LowPart = k.dwLowDateTime;
    kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime;
    uu.HighPart = u.dwHighDateTime;
    return static_cast<double>(kk.QuadPart + uu.QuadPart) / 1e7;
}

} // namespace

int runRecBenchCli(const std::wstring& cmdLine) {
    // YGShot.exe --rec-bench=<宽x高@秒> [--fps=30|60|120] [--encoder=0|1]
    // 只量 start() 的耗时（点「开始录制」到真正开始采集），不弹窗、不动鼠标键盘。
    const std::wstring spec = argValue(cmdLine, L"--rec-bench=");
    if (spec.empty()) {
        benchPrint("REC-BENCH ERROR: missing --rec-bench=<WxH@seconds>\r\n");
        return 2;
    }
    int w = 1920, h = 1080, sec = 2;
    if (swscanf_s(spec.c_str(), L"%dx%d@%d", &w, &h, &sec) < 2) {
        benchPrint("REC-BENCH ERROR: bad spec, use e.g. --rec-bench=1920x1080@3\r\n");
        return 2;
    }
    if (w < 64 || h < 64) { w = 1920; h = 1080; }
    if (sec < 1) sec = 1;

    int fps = 30;
    {
        const std::wstring v = argValue(cmdLine, L"--fps=");
        if (!v.empty()) fps = _wtoi(v.c_str());
    }
    if (fps != 30 && fps != 60 && fps != 120) fps = 30;

    int encoderMode = 0;
    {
        const std::wstring v = argValue(cmdLine, L"--encoder=");
        if (!v.empty()) encoderMode = _wtoi(v.c_str());
    }
    if (encoderMode != 0 && encoderMode != 1) encoderMode = 0;

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    RecordConfig cfg{};
    cfg.captureRect = RECT{ 0, 0, w, h };
    cfg.fps = fps;
    cfg.encoderMode = encoderMode;
    cfg.enableSysAudio = false; // 只量视频链路启动，避免音频设备枚举噪声
    cfg.enableMicAudio = false;

    const SIZE_T memBefore = workingSetBytes();
    const double cpuBefore = processCpuSeconds();

    LARGE_INTEGER f{}, t0{}, t1{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);

    ScreenRecorder rec;
    const bool started = rec.start(cfg);

    QueryPerformanceCounter(&t1);
    const int startMs = (f.QuadPart > 0)
        ? static_cast<int>((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart)
        : 0;

    SIZE_T memPeak = workingSetBytes();
    RecordedSessionResult res{};
    if (started) {
        for (int i = 0; i < sec * 10; ++i) {
            Sleep(100);
            const SIZE_T cur = workingSetBytes();
            if (cur > memPeak) memPeak = cur;
        }
        res = rec.stop();
    }
    // stop() 返回后录制器对象仍存活（编辑器里是常驻成员），此时的工作集才是用户
    // 在任务管理器里看到的「录完还占着多少」。与 memBefore 的差就是没还给系统的量。
    const SIZE_T memAfterStop = workingSetBytes();
    const double cpuAfter = processCpuSeconds();

    char line[512];
    snprintf(line, sizeof(line),
             "REC-BENCH %dx%d@%d | start=%dms | mem=+%lldMB peak=%lldMB after=%lldMB | cpu=%.2fcore | audio=off\r\n",
             w, h, fps, startMs,
             static_cast<long long>((memBefore > memPeak ? 0 : memPeak - memBefore) / (1024 * 1024)),
             static_cast<long long>(memPeak / (1024 * 1024)),
             static_cast<long long>((memBefore > memAfterStop ? 0 : memAfterStop - memBefore) / (1024 * 1024)),
             cpuAfter - cpuBefore);
    benchPrint(line);

    snprintf(line, sizeof(line), "REC-BENCH result: ok=%d dur=%lldms out=%dx%d\r\n",
             started ? 1 : 0, static_cast<long long>(res.durationMs), res.width, res.height);
    benchPrint(line);
    {
        const long long expected = static_cast<long long>(res.durationMs) * res.fps / 1000;
        snprintf(line, sizeof(line), "REC-BENCH frames: %lld/%lld missed_slots=%lld\r\n",
                 static_cast<long long>(res.videoFrames), expected,
                 static_cast<long long>(res.missedSlots));
        benchPrint(line);
    }
    if (!started && !res.error.empty()) {
        char err[512]{};
        WideCharToMultiByte(CP_UTF8, 0, res.error.c_str(), -1, err, sizeof(err) - 1, nullptr, nullptr);
        benchPrint(err);
        benchPrint("\r\n");
    }
    // stop() 已收尾；默认删掉临时 MP4，--keep 时另存一份供 ffprobe 复核时间轴
    // （临时文件会在 ScreenRecorder 析构的 abort() 里被清掉，所以这里必须拷出来）
    if (!res.tempMp4Path.empty()) {
        if (cmdLine.find(L"--keep") != std::wstring::npos) {
            const std::wstring keptPath = res.tempMp4Path + L".keep.mp4";
            if (CopyFileW(res.tempMp4Path.c_str(), keptPath.c_str(), FALSE)) {
                char keepLine[1024]{};
                WideCharToMultiByte(CP_UTF8, 0, keptPath.c_str(), -1, keepLine, sizeof(keepLine) - 1, nullptr, nullptr);
                benchPrint("REC-BENCH kept: ");
                benchPrint(keepLine);
                benchPrint("\r\n");
            } else {
                benchPrint("REC-BENCH kept: copy failed\r\n");
            }
        }
    }

    if (SUCCEEDED(coHr)) CoUninitialize();
    return started ? 0 : 1;
}

} // namespace yg

#endif // YGSHOT_ENABLE_BENCH
