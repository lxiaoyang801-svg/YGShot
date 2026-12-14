#include "qr_scanner.h"
#include "capture.h"
#include "lang.h"
extern "C" {
#include "quirc.h"
}

namespace yg {

namespace {

std::wstring decodePayloadBytes(const uint8_t* data, int len) {
    if (!data || len <= 0) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(data), len, nullptr, 0);
    if (n > 0) {
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(data), len, w.data(), n);
        return w;
    }
    n = MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(data), len, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(data), len, w.data(), n);
    return w;
}

bool scanPass(quirc* q, const ImageBuffer& img, bool invert, std::vector<std::wstring>& outPayloads) {
    // 四周自动补 16px 静区（quiet zone），避免用户紧贴二维码边缘框选导致解码失败
    constexpr int kPad = 16;
    const int gw = img.width + kPad * 2;
    const int gh = img.height + kPad * 2;
    if (quirc_resize(q, gw, gh) < 0) return false;

    int bw = 0, bh = 0;
    uint8_t* buf = quirc_begin(q, &bw, &bh);
    if (!buf || bw != gw || bh != gh) return false;

    std::memset(buf, 255, static_cast<size_t>(gw) * static_cast<size_t>(gh));
    for (int y = 0; y < img.height; ++y) {
        const uint8_t* src = img.pixels.data() + static_cast<size_t>(y) * img.width * 4;
        uint8_t* dst = buf + static_cast<size_t>(y + kPad) * gw + kPad;
        for (int x = 0; x < img.width; ++x) {
            const uint32_t a = src[x * 4 + 3];
            uint32_t b = src[x * 4 + 0];
            uint32_t g = src[x * 4 + 1];
            uint32_t r = src[x * 4 + 2];
            if (a < 255) {
                const uint32_t inv = 255 - a;
                b = (b * a + 255 * inv + 127) / 255;
                g = (g * a + 255 * inv + 127) / 255;
                r = (r * a + 255 * inv + 127) / 255;
            }
            uint8_t lum = static_cast<uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
            dst[x] = invert ? static_cast<uint8_t>(255 - lum) : lum;
        }
    }
    quirc_end(q);

    int count = quirc_count(q);
    for (int i = 0; i < count; ++i) {
        quirc_code code{};
        quirc_data data{};
        quirc_extract(q, i, &code);
        if (quirc_decode(&code, &data) == QUIRC_SUCCESS) {
            std::wstring text = decodePayloadBytes(data.payload, data.payload_len);
            if (!text.empty() &&
                std::find(outPayloads.begin(), outPayloads.end(), text) == outPayloads.end()) {
                outPayloads.push_back(std::move(text));
            }
        }
    }
    return !outPayloads.empty();
}

bool isHttpUrl(const std::wstring& s) {
    return (s.size() > 7 && _wcsnicmp(s.c_str(), L"http://", 7) == 0) ||
           (s.size() > 8 && _wcsnicmp(s.c_str(), L"https://", 8) == 0);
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

QrScanResult scanQrCodes(const ImageBuffer& img) {
    QrScanResult res;
    if (img.empty() || img.width < 16 || img.height < 16) return res;

    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    quirc* q = quirc_new();
    if (!q) return res;

    // 常规扫描未命中时，自动反色再扫一次（兼容深色底浅色二维码）
    if (!scanPass(q, img, false, res.payloads)) {
        scanPass(q, img, true, res.payloads);
    }
    quirc_destroy(q);

    QueryPerformanceCounter(&t1);
    res.elapsedMs = (freq.QuadPart > 0)
        ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
        : 0.0;
    res.ok = !res.payloads.empty();
    return res;
}

void presentQrScanResult(HWND owner, const QrScanResult& res,
                         std::function<void(const wchar_t*, const wchar_t*)> onNotify) {
    if (!res.ok || res.payloads.empty()) {
        if (onNotify) onNotify(kAppName, tr(StrId::QrNoCode));
        return;
    }

    std::wstring joined;
    for (size_t i = 0; i < res.payloads.size(); ++i) {
        if (i > 0) joined += L"\r\n";
        joined += res.payloads[i];
    }
    const bool copied = copyTextToClipboard(owner, joined);

    if (res.payloads.size() == 1 && isHttpUrl(res.payloads[0])) {
        const std::wstring& url = res.payloads[0];
        std::wstring msg(url.size() + 256, L'\0');
        int n = swprintf_s(msg.data(), msg.size(), tr(StrId::QrLinkPromptFmt), url.c_str());
        if (n > 0) msg.resize(static_cast<size_t>(n));
        if (!copied) msg += L"\r\n（剪贴板被占用，未能自动复制）";
        if (MessageBoxW(owner, msg.c_str(), tr(StrId::QrTitle), MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) == IDYES) {
            ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else {
        std::wstring msg(joined.size() + 256, L'\0');
        int n = swprintf_s(msg.data(), msg.size(), tr(StrId::QrTextPromptFmt), joined.c_str());
        if (n > 0) msg.resize(static_cast<size_t>(n));
        if (!copied) msg += L"\r\n（剪贴板被占用，未能自动复制）";
        MessageBoxW(owner, msg.c_str(), tr(StrId::QrTitle), MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    }
}

int runQrSelfTestCli(const std::wstring& cmdLine) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring imgPath = extractArgValue(cmdLine, L"--qr-test=");
    std::wstring outPath = extractArgValue(cmdLine, L"--out=");

    ImageBuffer img;
    QrScanResult res;
    if (!imgPath.empty() && loadImageFromFile(imgPath, img)) {
        res = scanQrCodes(img);
    }

    std::wstring report;
    if (!res.ok) {
        report = L"ERROR: no QR code decoded\r\n";
    } else {
        wchar_t hdr[128]{};
        swprintf_s(hdr, L"OK | count=%zu | ms=%.2f\r\n", res.payloads.size(), res.elapsedMs);
        report = hdr;
        for (size_t i = 0; i < res.payloads.size(); ++i) {
            report += L"[" + std::to_wstring(i) + L"] " + res.payloads[i] + L"\r\n";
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

} // namespace yg
