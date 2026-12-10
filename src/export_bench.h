#pragma once
#include <string>

namespace yg {

// 录制启动耗时基准（开发期探针）。
// 默认不编译；需要时 cmake -DYGSHOT_ENABLE_BENCH=ON：
//   YGShot.exe --rec-bench=1920x1080@3 [--fps=30] [--encoder=0|1]
// 输出：启动毫秒数、内存涨幅与峰值、CPU 核数消耗。
#if defined(YGSHOT_ENABLE_BENCH)
int runRecBenchCli(const std::wstring& cmdLine);
#endif

} // namespace yg
