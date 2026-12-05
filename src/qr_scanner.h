#pragma once
#include "common.h"

namespace yg {

struct QrScanResult {
    bool ok = false;
    std::vector<std::wstring> payloads;
    double elapsedMs = 0.0;
};

// 离线扫描 32bpp BGRA 图像中的全部二维码（内置白边补全 + 反色重试，基于 quirc ISC）
QrScanResult scanQrCodes(const ImageBuffer& img);

// 展示识别结果：自动复制内容到剪贴板，若为 http(s) 链接则提供一键浏览器打开
void presentQrScanResult(HWND owner, const QrScanResult& res,
                         std::function<void(const wchar_t*, const wchar_t*)> onNotify = nullptr);

// CLI 二维码识别验收入口（`YG截图.exe --qr-test=<pngPath> [--out=<txtPath>]`）
int runQrSelfTestCli(const std::wstring& cmdLine);

} // namespace yg
