#pragma once
#include "common.h"
#include "capture.h"
#include <condition_variable>
#include <thread>

namespace yg {

// 智能选区引擎（对齐 snow-shot selector service 的 refresh / query 两段式）。
//
// 命中来源：UI Automation 的元素树（Chromium / Electron 的 DOM 盒也在其中）。
// 关键：UIA 的 ElementFromPoint 在 Electron 上只返回顶层控件，必须走
// 「ElementFromHandle + FindAllBuildCache」把整棵树的矩形一次性缓存成纯数据，
// 之后鼠标移动全部在内存里查（实测建树 ~400ms/窗口，建成后单次查询 < 0.1ms）。
//
// 线程模型：后台线程只负责建树；主线程 queryAsync 直接读内存树，永不阻塞。
class SmartSelector {
public:
    SmartSelector();
    ~SmartSelector();

    SmartSelector(const SmartSelector&) = delete;
    SmartSelector& operator=(const SmartSelector&) = delete;

    // 截图开始时绑定虚拟桌面与顶层窗口列表，并把 Z 序最前几个窗口排入预热队列
    void beginSession(const RECT& virtualBounds,
                      const std::vector<WindowCandidate>& topWindows,
                      HWND notifyHwnd,
                      UINT notifyMsg);

    // 截图结束时立刻作废未完成的建树
    void endSession();

    // 空闲深度回收：安全停止后台线程并释放 COM 资源（下次 beginSession 自动重建）
    void releaseIdle();

    // 鼠标移动时调用（非阻塞）：
    // - 命中窗口的树已就绪 → 内存查链（微秒级）
    // - 未就绪 → 返回窗口级链，同时把该窗口插队建树；
    //   建好后 PostMessage(notifyHwnd, notifyMsg, 0, 0) 让上层重取
    std::vector<RECT> queryAsync(POINT localPt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace yg
