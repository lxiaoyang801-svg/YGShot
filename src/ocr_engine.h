#pragma once
#include "common.h"

namespace yg {

struct OcrLine {
    RECT rc{};
    float score = 0.0f;
    int row = 0;
    int paragraphId = 0;
    bool rotated = false;
    float cx = 0.0f;
    float cy = 0.0f;
    float rw = 0.0f;
    float rh = 0.0f;
    float angleRad = 0.0f; // 文本行阅读方向与水平 +X 轴夹角（弧度）
    std::wstring text;
};

struct OcrResult {
    bool ok = false;
    std::wstring error;
    std::vector<OcrLine> lines;
    std::wstring plainText;
    bool isTable = false;
    std::wstring tableText;
    double msFind = 0.0;
    double msRead = 0.0;
};

// 基于 MrTangLuyao/sniplite (MIT) 移植的 PP-OCRv6 Tiny + ONNX Runtime 纯 C++/SSE2 引擎
// 注意：应在独立的短生命周期 Worker 进程中加载运行，退出进程即可 100% 归还物理内存
class OcrEngine {
public:
    OcrEngine();
    ~OcrEngine();
    OcrEngine(const OcrEngine&) = delete;
    OcrEngine& operator=(const OcrEngine&) = delete;

    bool load(const std::wstring& dir, int threads = 0);
    void unload();
    bool isLoaded() const;

    OcrResult run(const uint32_t* bgraPixels, int stridePixels, int width, int height, float dpiScale = 1.0f);
    const std::wstring& lastError() const { return lastErr_; }

    static std::wstring formatPlainText(const std::vector<OcrLine>& lines, wchar_t between = L' ');
    static bool formatAsTable(const std::vector<OcrLine>& lines,
                              const uint32_t* bgraPixels, int stridePixels, int width, int height,
                              std::wstring& outTabText);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::wstring lastErr_;
};

} // namespace yg
