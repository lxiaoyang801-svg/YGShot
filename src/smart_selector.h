#pragma once
#include "common.h"
#include "capture.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace yg {

// 三层融合智能选区引擎（参考 SnowAir / Snow Shot）：
// 1. 顶层窗口 + 子 HWND 树（0ms 即时响应）
// 2. Windows UI Automation 异步惰性元素树（CUIAutomation8 + CacheRequest，≤14ms 时间预算）
// 3. 纯 C++ 轻量视觉矩形补盲（针对图片查看器/远程桌面/游戏/无 UIA 面板）
// 全部 UIA / 视觉计算均在独立 MTA 后台线程执行，主渲染线程 0 阻塞。
class SmartSelector {
public:
    SmartSelector();
    ~SmartSelector();

    SmartSelector(const SmartSelector&) = delete;
    SmartSelector& operator=(const SmartSelector&) = delete;

    // 截图开始时绑定当前虚拟桌面、屏幕快照与顶层窗口列表
    void beginSession(const RECT& virtualBounds,
                      const ImageBuffer* screenImg,
                      const std::vector<WindowCandidate>& topWindows,
                      HWND notifyHwnd,
                      UINT notifyMsg);

    // 截图结束时立即取消未完成查询并释放全部 UIA/窗口缓存
    void endSession();

    // 空闲深度回收：安全停止后台 UIA 线程并彻底释放 COM/线程资源（下次 beginSession 自动重建）
    void releaseIdle();

    // 鼠标移动时调用（非阻塞）：
    // - 立即返回基于内存缓存/顶层窗口的同步候选链（从最细子元素到显示器全屏）
    // - 同时投递异步精细探测请求，完成后通过 PostMessage(notifyHwnd, notifyMsg, seq, 0) 通知
    std::vector<RECT> queryAsync(POINT localPt, uint32_t& outSeq);

    // 收到 notifyMsg 后取回最新异步结果
    bool fetchResult(uint32_t seq, std::vector<RECT>& outChain);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace yg
