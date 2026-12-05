#pragma once
#include "ocr_engine.h"

namespace yg {

// 短生命周期 OCR Worker 服务端入口（由 `YG截图.exe --worker=ocr --pipe=<name> [--idle=<sec>]` 启动）
// 首次收到请求自动释放 EXE 尾部 ocr 包并加载模型，空闲超时自动退出进程 100% 归还物理内存
int runOcrWorkerMain(const std::wstring& cmdLine);

// CLI 单文件识别入口（`YG截图.exe --ocr-file=<imgPath> [--ocr-out=<txtPath>]`），用于命令行与自动化验收
int runOcrFileCli(const std::wstring& cmdLine);

// 主进程侧 OCR 客户端：按需拉起自身 Worker 子进程，阻塞/异步调用均安全
class OcrClient {
public:
    static OcrClient& instance();

    // 执行识别（建议在后台工作线程调用，避免阻塞 UI 渲染）
    OcrResult recognize(const ImageBuffer& img, float dpiScale = 1.0f);

    // 主进程退出前通知空闲 Worker 立即关闭
    void shutdownWorker();

private:
    OcrClient() = default;
    std::wstring pipeName() const;
    bool ensureWorkerRunning(std::wstring& outErr);
};

} // namespace yg
