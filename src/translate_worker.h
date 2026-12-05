#pragma once
#include "translate_engine.h"

namespace yg {

// 短生命周期离线翻译 Worker 服务端入口（由 `YG截图.exe --worker=translate --pipe=<name> [--idle=<sec>]` 启动）
// 首次收到请求自动释放 EXE 尾部 translate 包并加载 Bergamot 模型，空闲 30 秒自动退出 100% 归还内存
int runTranslateWorkerMain(const std::wstring& cmdLine);

// CLI 离线翻译验收入口（`YG截图.exe --translate-test="Hello world" [--dir=auto|en-zh|zh-en] [--out=<path>]`）
int runTranslateTestCli(const std::wstring& cmdLine);

// 主进程侧翻译客户端：按需拉起自身 Worker 子进程，阻塞/异步调用均安全
class TranslateClient {
public:
    static TranslateClient& instance();

    TranslateBatchResult translateLines(const std::vector<std::wstring>& lines,
                                        const std::wstring& srcLang = L"auto",
                                        const std::wstring& tgtLang = L"auto");

    void shutdownWorker();

private:
    TranslateClient() = default;
    std::wstring pipeName() const;
    bool ensureWorkerRunning(std::wstring& outErr);
};

} // namespace yg
