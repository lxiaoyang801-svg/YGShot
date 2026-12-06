#include "smart_selector.h"
#include <uiautomation.h>
#include <unordered_map>

namespace yg {

namespace {

constexpr double kQueryBudgetMs = 14.0;
constexpr int    kMaxUiaDepth   = 14;
constexpr int    kMaxChildrenExpand = 128;

inline double nowMs() {
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

inline int64_t rectArea(const RECT& r) {
    int64_t w = std::max<int64_t>(0, static_cast<int64_t>(r.right) - r.left);
    int64_t h = std::max<int64_t>(0, static_cast<int64_t>(r.bottom) - r.top);
    return w * h;
}

inline bool clampRectTo(RECT& r, const RECT& bounds) {
    r.left   = std::clamp(r.left,   bounds.left, bounds.right);
    r.top    = std::clamp(r.top,    bounds.top,  bounds.bottom);
    r.right  = std::clamp(r.right,  bounds.left, bounds.right);
    r.bottom = std::clamp(r.bottom, bounds.top,  bounds.bottom);
    return (r.right - r.left >= 10) && (r.bottom - r.top >= 10);
}

inline bool rectNearlySame(const RECT& a, const RECT& b) {
    if (std::abs(a.left - b.left) <= 4 && std::abs(a.top - b.top) <= 4 &&
        std::abs(a.right - b.right) <= 4 && std::abs(a.bottom - b.bottom) <= 4) {
        return true;
    }
    int il = std::max(a.left, b.left);
    int it = std::max(a.top, b.top);
    int ir = std::min(a.right, b.right);
    int ib = std::min(a.bottom, b.bottom);
    if (ir <= il || ib <= it) return false;
    double inter = static_cast<double>(ir - il) * static_cast<double>(ib - it);
    double uni = static_cast<double>(rectArea(a) + rectArea(b)) - inter;
    return uni > 0.0 && (inter / uni) > 0.93;
}

RECT getMonitorLocalRect(POINT screenPt, const RECT& virtualBounds) {
    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (mon && GetMonitorInfoW(mon, &mi)) {
        RECT r = mi.rcMonitor;
        OffsetRect(&r, -virtualBounds.left, -virtualBounds.top);
        return r;
    }
    return RECT{ 0, 0, rectW(virtualBounds), rectH(virtualBounds) };
}

// 规范化候选层级链：全部包含 localPt、裁剪至 fullBounds、按面积从小到大排序并去重
std::vector<RECT> normalizeChain(std::vector<RECT> raw, POINT localPt, const RECT& fullBounds, const RECT& monRect) {
    std::vector<RECT> valid;
    valid.reserve(raw.size() + 1);
    for (RECT r : raw) {
        if (!clampRectTo(r, fullBounds)) continue;
        if (!PtInRect(&r, localPt)) continue;
        valid.push_back(r);
    }
    RECT mon = monRect;
    if (clampRectTo(mon, fullBounds) && PtInRect(&mon, localPt)) {
        valid.push_back(mon);
    }

    std::stable_sort(valid.begin(), valid.end(), [](const RECT& a, const RECT& b) {
        return rectArea(a) < rectArea(b);
    });

    std::vector<RECT> out;
    out.reserve(valid.size());
    for (const RECT& r : valid) {
        bool dup = false;
        for (const RECT& kept : out) {
            if (rectNearlySame(r, kept)) { dup = true; break; }
        }
        if (!dup) out.push_back(r);
    }
    if (out.empty()) {
        out.push_back(mon);
    }
    return out;
}

// 第 1 层补充：枚举指定顶层窗口下可见且包含 screenPt 的子 HWND 矩形（轻量无跨进程 COM 开销）
struct ChildHwndCtx {
    POINT screenPt{};
    RECT virtualBounds{};
    RECT winLocalRect{};
    std::vector<RECT> out;
};

BOOL CALLBACK enumChildProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<ChildHwndCtx*>(lp);
    if (!IsWindowVisible(hwnd)) return TRUE;
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return TRUE;
    if (!PtInRect(&rc, ctx->screenPt)) return TRUE;
    OffsetRect(&rc, -ctx->virtualBounds.left, -ctx->virtualBounds.top);
    if (clampRectTo(rc, ctx->winLocalRect)) {
        ctx->out.push_back(rc);
    }
    return TRUE;
}

inline int colorDistL1(uint32_t p1, uint32_t p2) {
    int db = std::abs(static_cast<int>(p1 & 255u) - static_cast<int>(p2 & 255u));
    int dg = std::abs(static_cast<int>((p1 >> 8) & 255u) - static_cast<int>((p2 >> 8) & 255u));
    int dr = std::abs(static_cast<int>((p1 >> 16) & 255u) - static_cast<int>((p2 >> 16) & 255u));
    return dr + dg + db;
}

// 第 3 层：纯 C++ 轻量视觉矩形补盲（耗时 < 3ms，零 OpenCV）
// 针对无 UIA 细粒度子元素的画面（图片查看器、游戏、远程桌面、未开放无障碍的界面）自动吸附卡片/面板/图片矩形
void detectVisualRegionsAt(const ImageBuffer& img, const RECT& winRect, POINT pt, std::vector<RECT>& out) {
    if (img.empty()) return;
    RECT wb = winRect;
    RECT imgBounds{ 0, 0, img.width, img.height };
    if (!clampRectTo(wb, imgBounds) || !PtInRect(&wb, pt)) return;

    const int ww = rectW(wb);
    const int wh = rectH(wb);
    if (ww < 60 || wh < 60) return;

    // 限制视觉扫描半径（最大以鼠标为中心 1100x800），兼顾大屏卡片吸附与 3ms 极速
    const int rx0 = std::max<int>(wb.left, pt.x - 550);
    const int rx1 = std::min<int>(wb.right - 1, pt.x + 550);
    const int ry0 = std::max<int>(wb.top, pt.y - 400);
    const int ry1 = std::min<int>(wb.bottom - 1, pt.y + 400);
    const int64_t winArea = rectArea(wb);

    // 路 A：强直线边围合盒探测（优先吸附网页卡片、图片边框、对话框、面板、表格格）
    // 以 2px 步长从鼠标点向外分别扫描左/右垂直强边与上/下水平强边
    auto findVerticalEdge = [&](int startX, int dir) -> int {
        int bestX = -1;
        const int limitX = (dir < 0) ? rx0 : rx1;
        const int spanY = std::min<int>(96, std::min<int>(pt.y - ry0, ry1 - pt.y) + 48);
        const int yLo = std::max<int>(ry0 + 1, pt.y - spanY);
        const int yHi = std::min<int>(ry1 - 1, pt.y + spanY);
        const int samples = std::max(1, (yHi - yLo) / 3 + 1);

        for (int x = startX + dir * 6; (dir < 0 ? x > limitX + 1 : x < limitX - 1); x += dir * 2) {
            int strong = 0;
            for (int y = yLo; y <= yHi; y += 3) {
                int d = colorDistL1(img.pixelAt(x - 1, y), img.pixelAt(x + 1, y));
                if (d >= 36) ++strong;
            }
            if (strong * 100 >= samples * 58) {
                // 精调 1px 到梯度峰值
                int xBest = x, peak = strong;
                for (int dx : { -1, 1 }) {
                    int cx = x + dx;
                    if (cx <= rx0 || cx >= rx1) continue;
                    int s = 0;
                    for (int y = yLo; y <= yHi; y += 3) {
                        if (colorDistL1(img.pixelAt(cx - 1, y), img.pixelAt(cx + 1, y)) >= 36) ++s;
                    }
                    if (s > peak) { peak = s; xBest = cx; }
                }
                bestX = xBest;
                break;
            }
        }
        return bestX;
    };

    auto findHorizontalEdge = [&](int startY, int dir, int xLo, int xHi) -> int {
        int bestY = -1;
        const int limitY = (dir < 0) ? ry0 : ry1;
        const int samples = std::max(1, (xHi - xLo) / 3 + 1);
        for (int y = startY + dir * 6; (dir < 0 ? y > limitY + 1 : y < limitY - 1); y += dir * 2) {
            int strong = 0;
            for (int x = xLo; x <= xHi; x += 3) {
                int d = colorDistL1(img.pixelAt(x, y - 1), img.pixelAt(x, y + 1));
                if (d >= 36) ++strong;
            }
            if (strong * 100 >= samples * 55) {
                int yBest = y, peak = strong;
                for (int dy : { -1, 1 }) {
                    int cy = y + dy;
                    if (cy <= ry0 || cy >= ry1) continue;
                    int s = 0;
                    for (int x = xLo; x <= xHi; x += 3) {
                        if (colorDistL1(img.pixelAt(x, cy - 1), img.pixelAt(x, cy + 1)) >= 36) ++s;
                    }
                    if (s > peak) { peak = s; yBest = cy; }
                }
                bestY = yBest;
                break;
            }
        }
        return bestY;
    };

    int lx = findVerticalEdge(pt.x, -1);
    int rx = findVerticalEdge(pt.x,  1);
    if (lx >= 0 && rx >= 0 && rx - lx >= 24) {
        int ty = findHorizontalEdge(pt.y, -1, lx + 2, rx - 2);
        int by = findHorizontalEdge(pt.y,  1, lx + 2, rx - 2);
        if (ty >= 0 && by >= 0 && by - ty >= 24) {
            // 二次校验：沿最终 [ty, by] 精炼左右垂直边闭合度，防止误吸半截线
            int vSamples = std::max(1, (by - ty) / 3);
            int lHits = 0, rHits = 0;
            for (int y = ty + 2; y <= by - 2; y += 3) {
                if (colorDistL1(img.pixelAt(lx - 1, y), img.pixelAt(lx + 1, y)) >= 32) ++lHits;
                if (colorDistL1(img.pixelAt(rx - 1, y), img.pixelAt(rx + 1, y)) >= 32) ++rHits;
            }
            if (lHits * 100 >= vSamples * 48 && rHits * 100 >= vSamples * 48) {
                RECT cand{ lx, ty, rx, by };
                int64_t ca = rectArea(cand);
                if (ca >= 576 && ca * 100 <= winArea * 88) {
                    out.push_back(cand);
                }
            }
        }
    }

    // 路 B：均匀底色块（按钮/提示框/卡片）快速四向同色边界扩展
    const uint32_t seed = img.pixelAt(pt.x, pt.y);
    int seedVar = 0;
    for (int dy = -2; dy <= 2; dy += 2) {
        for (int dx = -2; dx <= 2; dx += 2) {
            seedVar = std::max(seedVar, colorDistL1(seed, img.pixelAt(pt.x + dx, pt.y + dy)));
        }
    }
    if (seedVar <= 18) {
        constexpr int kTol = 22;
        auto scanSame = [&](int dx, int dy, int maxSteps) -> int {
            int lastGood = 0;
            int miss = 0;
            for (int s = 1; s <= maxSteps; ++s) {
                int nx = pt.x + dx * s;
                int ny = pt.y + dy * s;
                if (nx < rx0 || nx > rx1 || ny < ry0 || ny > ry1) break;
                if (colorDistL1(seed, img.pixelAt(nx, ny)) <= kTol) {
                    lastGood = s;
                    miss = 0;
                } else if (++miss >= 3) {
                    break;
                }
            }
            return lastGood;
        };
        int dL = scanSame(-1, 0, static_cast<int>(pt.x) - rx0);
        int dR = scanSame( 1, 0, rx1 - static_cast<int>(pt.x));
        int dT = scanSame( 0, -1, static_cast<int>(pt.y) - ry0);
        int dB = scanSame( 0,  1, ry1 - static_cast<int>(pt.y));
        RECT card{ pt.x - dL, pt.y - dT, pt.x + dR + 1, pt.y + dB + 1 };
        int cw = rectW(card), ch = rectH(card);
        int64_t ca = rectArea(card);
        if (cw >= 24 && ch >= 18 && ca * 100 <= winArea * 78) {
            // 验证卡片四边外侧 2px 确实与种子色存在明显色差边界（避免在纯白空白大背景乱框一块）
            int diffSides = 0;
            auto sideDiff = [&](int x1, int y1, int x2, int y2, int ox, int oy) -> bool {
                int hits = 0, total = 0;
                for (int i = 1; i <= 9; ++i) {
                    int x = x1 + ((x2 - x1) * i) / 10 + ox;
                    int y = y1 + ((y2 - y1) * i) / 10 + oy;
                    if (x < 0 || x >= img.width || y < 0 || y >= img.height) continue;
                    ++total;
                    if (colorDistL1(seed, img.pixelAt(x, y)) >= 28) ++hits;
                }
                return total >= 4 && hits * 10 >= total * 6;
            };
            if (sideDiff(card.left, card.top, card.right, card.top, 0, -2)) ++diffSides;
            if (sideDiff(card.left, card.bottom, card.right, card.bottom, 0, 2)) ++diffSides;
            if (sideDiff(card.left, card.top, card.left, card.bottom, -2, 0)) ++diffSides;
            if (sideDiff(card.right, card.top, card.right, card.bottom, 2, 0)) ++diffSides;
            if (diffSides >= 3) {
                out.push_back(card);
            }
        }
    }
}

// UIA 懒加载树节点（仅在后台 MTA 线程访问，确保 100% COM 线程安全）
struct UiaNode {
    ComPtr<IUIAutomationElement> elem;
    RECT localRect{};
    int controlType = 0;
    bool childrenLoaded = false;
    std::vector<std::unique_ptr<UiaNode>> children;
};

struct WindowUiaCache {
    HWND hwnd = nullptr;
    RECT winLocalRect{};
    bool rootTried = false;
    std::unique_ptr<UiaNode> root;
    bool childHwndsLoaded = false;
    std::vector<RECT> childHwndRects;
};

} // namespace

struct SmartSelector::Impl {
    // 共享配置与状态（mutex_ 保护）
    std::mutex mutex_;
    std::mutex imgReadMu_; // 保护 screenImg_ 只读访问与 endSession 销毁同步，杜绝悬空指针竞态
    std::condition_variable cv_;
    bool stopThread_ = false;
    bool sessionActive_ = false;
    uint32_t sessionId_ = 0;
    bool clearCachePending_ = false;

    RECT virtualBounds_{};
    const ImageBuffer* screenImg_ = nullptr;
    std::vector<WindowCandidate> topWindows_;
    HWND notifyHwnd_ = nullptr;
    UINT notifyMsg_ = 0;

    // 异步查询槽位（只保留最新一次请求，老请求自动覆盖丢弃，零积压）
    bool hasPendingQuery_ = false;
    POINT pendingPt_{};
    uint32_t pendingSeq_ = 0;
    uint32_t pendingSessionId_ = 0;

    // 最新完成的异步结果
    uint32_t resultSeq_ = 0;
    uint32_t resultSessionId_ = 0;
    std::vector<RECT> resultChain_;

    // 纯数据快速缓存（供主线程 0ms 同步查询命中已探测过的元素矩形）
    std::unordered_map<HWND, std::vector<RECT>> fastRectsByWin_;

    std::thread worker_;

    // 以下成员仅由后台 MTA 线程独占读写
    ComPtr<IUIAutomation> uia_;
    ComPtr<IUIAutomationCacheRequest> cacheReq_;
    std::unordered_map<HWND, WindowUiaCache> winCaches_;

    void startThreadIfNeeded() {
        if (worker_.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            stopThread_ = false;
            clearCachePending_ = false;
            hasPendingQuery_ = false;
        }
        worker_ = std::thread([this]() { workerMain(); });
    }

    bool initUiaOnWorker() {
        if (uia_) return true;
        ComPtr<IUIAutomation> inst;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&inst));
        if (FAILED(hr)) {
            hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&inst));
        }
        if (FAILED(hr) || !inst) return false;

        // 限制跨进程 COM 超时，防止无响应/僵尸窗口拖死智能选区
        ComPtr<IUIAutomation2> uia2;
        if (SUCCEEDED(inst.As(&uia2)) && uia2) {
            uia2->put_ConnectionTimeout(150);
            uia2->put_TransactionTimeout(200);
        }

        ComPtr<IUIAutomationCacheRequest> req;
        if (FAILED(inst->CreateCacheRequest(&req)) || !req) return false;
        req->AddProperty(UIA_BoundingRectanglePropertyId);
        req->AddProperty(UIA_ControlTypePropertyId);
        req->AddProperty(UIA_IsOffscreenPropertyId);
        req->put_TreeScope(static_cast<TreeScope>(TreeScope_Element | TreeScope_Children));
        req->put_AutomationElementMode(AutomationElementMode_Full);

        uia_ = std::move(inst);
        cacheReq_ = std::move(req);
        return true;
    }

    static bool extractNodeRect(IUIAutomationElement* el, const RECT& vBounds,
                                const RECT& clipRect, RECT& outLocal, int& outCtrlType) {
        if (!el) return false;
        BOOL offscreen = FALSE;
        if (SUCCEEDED(el->get_CachedIsOffscreen(&offscreen)) && offscreen) {
            return false;
        }
        RECT rc{};
        if (FAILED(el->get_CachedBoundingRectangle(&rc))) return false;
        if (rc.right <= rc.left || rc.bottom <= rc.top) return false;
        OffsetRect(&rc, -vBounds.left, -vBounds.top);
        if (!clampRectTo(rc, clipRect)) return false;

        CONTROLTYPEID ct = 0;
        if (SUCCEEDED(el->get_CachedControlType(&ct))) {
            outCtrlType = static_cast<int>(ct);
        } else {
            outCtrlType = 0;
        }
        outLocal = rc;
        return true;
    }

    void expandNodeChildren(UiaNode& node, const RECT& vBounds, const RECT& winRect,
                            double deadlineMs, uint32_t reqSeq) {
        if (node.childrenLoaded || !node.elem || !uia_ || !cacheReq_) return;
        if (nowMs() >= deadlineMs) return;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (pendingSeq_ != reqSeq || !sessionActive_) return;
        }

        // 用 UpdatedCache 一次性批量拉取子元素及三项核心属性（单次 RPC，极大减少跨进程开销）
        ComPtr<IUIAutomationElement> updated;
        if (FAILED(node.elem->BuildUpdatedCache(cacheReq_.Get(), &updated)) || !updated) {
            node.childrenLoaded = true;
            return;
        }
        node.elem = updated;
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(updated->GetCachedChildren(&arr)) || !arr) {
            node.childrenLoaded = true;
            return;
        }
        int len = 0;
        if (FAILED(arr->get_Length(&len)) || len <= 0) {
            node.childrenLoaded = true;
            return;
        }
        const int cap = std::min(len, kMaxChildrenExpand);
        node.children.reserve(static_cast<size_t>(cap));
        for (int i = 0; i < cap; ++i) {
            ComPtr<IUIAutomationElement> ch;
            if (FAILED(arr->GetElement(i, &ch)) || !ch) continue;
            RECT lrc{};
            int ct = 0;
            if (!extractNodeRect(ch.Get(), vBounds, winRect, lrc, ct)) continue;
            auto child = std::make_unique<UiaNode>();
            child->elem = std::move(ch);
            child->localRect = lrc;
            child->controlType = ct;
            node.children.push_back(std::move(child));
        }
        node.childrenLoaded = true;
    }

    void drillUiaNode(UiaNode& node, POINT localPt, const RECT& vBounds, const RECT& winRect,
                      int depth, double deadlineMs, uint32_t reqSeq,
                      std::vector<RECT>& outChain, std::vector<RECT>& newlyDiscovered) {
        if (!PtInRect(&node.localRect, localPt)) return;
        outChain.push_back(node.localRect);
        if (depth >= kMaxUiaDepth || nowMs() >= deadlineMs) return;

        if (!node.childrenLoaded) {
            expandNodeChildren(node, vBounds, winRect, deadlineMs, reqSeq);
            for (const auto& ch : node.children) {
                newlyDiscovered.push_back(ch->localRect);
            }
        }
        if (node.children.empty()) return;

        // 筛选包含 localPt 的子节点，按面积从小到大择优深入（最多探 2 个重叠候选，防止兄妹遮挡漏命中）
        std::vector<UiaNode*> hits;
        for (const auto& ch : node.children) {
            if (PtInRect(&ch->localRect, localPt)) {
                hits.push_back(ch.get());
            }
        }
        if (hits.empty()) return;
        std::stable_sort(hits.begin(), hits.end(), [](const UiaNode* a, const UiaNode* b) {
            return rectArea(a->localRect) < rectArea(b->localRect);
        });

        const size_t maxBranch = std::min<size_t>(2, hits.size());
        for (size_t i = 0; i < maxBranch; ++i) {
            if (nowMs() >= deadlineMs) break;
            drillUiaNode(*hits[i], localPt, vBounds, winRect, depth + 1,
                         deadlineMs, reqSeq, outChain, newlyDiscovered);
        }
    }

    void workerMain() {
        HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            POINT pt{};
            uint32_t seq = 0;
            uint32_t sessId = 0;
            RECT vBounds{};
            const ImageBuffer* imgPtr = nullptr;
            std::vector<WindowCandidate> wins;
            HWND notifyHwnd = nullptr;
            UINT notifyMsg = 0;

            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait(lk, [&]() {
                    return stopThread_ || clearCachePending_ || hasPendingQuery_;
                });
                if (clearCachePending_) {
                    clearCachePending_ = false;
                    lk.unlock();
                    winCaches_.clear();
                    continue;
                }
                if (stopThread_) break;
                if (!hasPendingQuery_ || !sessionActive_) {
                    hasPendingQuery_ = false;
                    continue;
                }
                hasPendingQuery_ = false;
                pt = pendingPt_;
                seq = pendingSeq_;
                sessId = pendingSessionId_;
                vBounds = virtualBounds_;
                imgPtr = screenImg_;
                wins = topWindows_;
                notifyHwnd = notifyHwnd_;
                notifyMsg = notifyMsg_;
            }

            const RECT fullBounds{ 0, 0, rectW(vBounds), rectH(vBounds) };
            const POINT screenPt{ pt.x + vBounds.left, pt.y + vBounds.top };
            const RECT monRect = getMonitorLocalRect(screenPt, vBounds);

            // 找到鼠标下最顶层窗口
            const WindowCandidate* hitWin = nullptr;
            for (const auto& w : wins) {
                if (PtInRect(&w.rect, pt)) {
                    hitWin = &w;
                    break;
                }
            }

            std::vector<RECT> raw;
            if (hitWin) {
                raw.push_back(hitWin->rect);
                auto& wc = winCaches_[hitWin->hwnd];
                wc.hwnd = hitWin->hwnd;
                wc.winLocalRect = hitWin->rect;

                // 第 1 层：子 HWND 树
                ChildHwndCtx cctx{ screenPt, vBounds, hitWin->rect, {} };
                EnumChildWindows(hitWin->hwnd, enumChildProc, reinterpret_cast<LPARAM>(&cctx));
                for (const RECT& cr : cctx.out) raw.push_back(cr);

                // 第 2 层：UIA 惰性分层探测（≤ 14ms 时间预算）
                std::vector<RECT> newlyDiscovered;
                if (initUiaOnWorker()) {
                    const double deadline = nowMs() + kQueryBudgetMs;
                    if (!wc.rootTried) {
                        wc.rootTried = true;
                        ComPtr<IUIAutomationElement> rootEl;
                        if (SUCCEEDED(uia_->ElementFromHandleBuildCache(hitWin->hwnd, cacheReq_.Get(), &rootEl)) && rootEl) {
                            auto rootNode = std::make_unique<UiaNode>();
                            rootNode->elem = rootEl;
                            rootNode->localRect = hitWin->rect;
                            // 趁着初次 BuildCache 已经带回第 1 层孩子，直接填进缓存
                            ComPtr<IUIAutomationElementArray> arr;
                            if (SUCCEEDED(rootEl->GetCachedChildren(&arr)) && arr) {
                                int len = 0;
                                if (SUCCEEDED(arr->get_Length(&len)) && len > 0) {
                                    int cap = std::min(len, kMaxChildrenExpand);
                                    rootNode->children.reserve(static_cast<size_t>(cap));
                                    for (int i = 0; i < cap; ++i) {
                                        ComPtr<IUIAutomationElement> ch;
                                        if (FAILED(arr->GetElement(i, &ch)) || !ch) continue;
                                        RECT lrc{};
                                        int ct = 0;
                                        if (!extractNodeRect(ch.Get(), vBounds, hitWin->rect, lrc, ct)) continue;
                                        auto child = std::make_unique<UiaNode>();
                                        child->elem = std::move(ch);
                                        child->localRect = lrc;
                                        child->controlType = ct;
                                        newlyDiscovered.push_back(lrc);
                                        rootNode->children.push_back(std::move(child));
                                    }
                                    rootNode->childrenLoaded = true;
                                }
                            }
                            wc.root = std::move(rootNode);
                        }
                    }
                    if (wc.root) {
                        drillUiaNode(*wc.root, pt, vBounds, hitWin->rect, 0,
                                     deadline, seq, raw, newlyDiscovered);
                    }
                }

                // 检查是否已找到明显细于顶层窗口的子元素；若没有则启动第 3 层纯 C++ 视觉矩形补盲
                const int64_t winArea = std::max<int64_t>(1, rectArea(hitWin->rect));
                bool hasFineSubElem = false;
                for (const RECT& r : raw) {
                    int64_t a = rectArea(r);
                    if (a >= 400 && a * 100 < winArea * 82) {
                        hasFineSubElem = true;
                        break;
                    }
                }
                if (!hasFineSubElem && imgPtr) {
                    std::lock_guard<std::mutex> imgLk(imgReadMu_);
                    bool stillValid = false;
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        stillValid = (sessionActive_ && sessionId_ == sessId && screenImg_ == imgPtr);
                    }
                    if (stillValid && !imgPtr->empty()) {
                        detectVisualRegionsAt(*imgPtr, hitWin->rect, pt, raw);
                    }
                }

                // 把新发现的纯 RECT 同步回主线程快查表（供后续鼠标划过同一区域 0ms 即时命中）
                if (!newlyDiscovered.empty()) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (sessionActive_ && sessionId_ == sessId) {
                        auto& dst = fastRectsByWin_[hitWin->hwnd];
                        if (dst.size() < 2048) {
                            dst.insert(dst.end(), newlyDiscovered.begin(), newlyDiscovered.end());
                        }
                    }
                }
            }

            std::vector<RECT> chain = normalizeChain(std::move(raw), pt, fullBounds, monRect);

            bool shouldPost = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                if (sessionActive_ && sessionId_ == sessId && seq == pendingSeq_) {
                    resultSeq_ = seq;
                    resultSessionId_ = sessId;
                    resultChain_ = std::move(chain);
                    shouldPost = (notifyHwnd != nullptr && notifyMsg != 0);
                }
            }
            if (shouldPost) {
                PostMessageW(notifyHwnd, notifyMsg, static_cast<WPARAM>(seq), 0);
            }
        }

        winCaches_.clear();
        cacheReq_.Reset();
        uia_.Reset();
        if (SUCCEEDED(comHr)) CoUninitialize();
    }
};

SmartSelector::SmartSelector() : impl_(std::make_unique<Impl>()) {}

SmartSelector::~SmartSelector() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex_);
        impl_->sessionActive_ = false;
        impl_->stopThread_ = true;
        impl_->hasPendingQuery_ = false;
    }
    impl_->cv_.notify_all();
    if (impl_->worker_.joinable()) {
        impl_->worker_.join();
    }
}

void SmartSelector::beginSession(const RECT& virtualBounds,
                                 const ImageBuffer* screenImg,
                                 const std::vector<WindowCandidate>& topWindows,
                                 HWND notifyHwnd,
                                 UINT notifyMsg) {
    impl_->startThreadIfNeeded();
    {
        std::lock_guard<std::mutex> lk(impl_->mutex_);
        impl_->sessionActive_ = true;
        impl_->sessionId_++;
        impl_->clearCachePending_ = true;
        impl_->virtualBounds_ = virtualBounds;
        impl_->screenImg_ = screenImg;
        impl_->topWindows_ = topWindows;
        impl_->notifyHwnd_ = notifyHwnd;
        impl_->notifyMsg_ = notifyMsg;
        impl_->hasPendingQuery_ = false;
        impl_->pendingSeq_++;
        impl_->resultChain_.clear();
        impl_->fastRectsByWin_.clear();
    }
    impl_->cv_.notify_one();
}

void SmartSelector::endSession() {
    std::lock_guard<std::mutex> imgLk(impl_->imgReadMu_);
    {
        std::lock_guard<std::mutex> lk(impl_->mutex_);
        impl_->sessionActive_ = false;
        impl_->sessionId_++;
        impl_->screenImg_ = nullptr;
        impl_->topWindows_.clear();
        impl_->hasPendingQuery_ = false;
        impl_->clearCachePending_ = true;
        impl_->resultChain_.clear();
        impl_->fastRectsByWin_.clear();
    }
    impl_->cv_.notify_one();
}

void SmartSelector::releaseIdle() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> imgLk(impl_->imgReadMu_);
        std::lock_guard<std::mutex> lk(impl_->mutex_);
        if (impl_->sessionActive_) return;
        impl_->stopThread_ = true;
        impl_->hasPendingQuery_ = false;
        impl_->clearCachePending_ = false;
        impl_->screenImg_ = nullptr;
        impl_->topWindows_.clear();
        impl_->topWindows_.shrink_to_fit();
        impl_->resultChain_.clear();
        impl_->resultChain_.shrink_to_fit();
        impl_->fastRectsByWin_.clear();
    }
    impl_->cv_.notify_all();
    if (impl_->worker_.joinable()) {
        impl_->worker_.join();
    }
}

std::vector<RECT> SmartSelector::queryAsync(POINT localPt, uint32_t& outSeq) {
    std::vector<RECT> raw;
    RECT vBounds{};
    RECT monRect{};
    RECT fullBounds{};

    {
        std::lock_guard<std::mutex> lk(impl_->mutex_);
        vBounds = impl_->virtualBounds_;
        fullBounds = RECT{ 0, 0, rectW(vBounds), rectH(vBounds) };
        POINT screenPt{ localPt.x + vBounds.left, localPt.y + vBounds.top };
        monRect = getMonitorLocalRect(screenPt, vBounds);

        // 0ms 同步快查：命中当前顶层窗口 + 已缓存的 UIA 矩形
        for (const auto& w : impl_->topWindows_) {
            if (PtInRect(&w.rect, localPt)) {
                raw.push_back(w.rect);
                auto it = impl_->fastRectsByWin_.find(w.hwnd);
                if (it != impl_->fastRectsByWin_.end()) {
                    for (const RECT& r : it->second) {
                        if (PtInRect(&r, localPt)) raw.push_back(r);
                    }
                }
                break;
            }
        }

        outSeq = ++impl_->pendingSeq_;
        if (impl_->sessionActive_) {
            impl_->pendingPt_ = localPt;
            impl_->pendingSessionId_ = impl_->sessionId_;
            impl_->hasPendingQuery_ = true;
        }
    }
    impl_->cv_.notify_one();
    return normalizeChain(std::move(raw), localPt, fullBounds, monRect);
}

bool SmartSelector::fetchResult(uint32_t seq, std::vector<RECT>& outChain) {
    std::lock_guard<std::mutex> lk(impl_->mutex_);
    if (!impl_->sessionActive_ || impl_->resultSeq_ != seq || impl_->resultSessionId_ != impl_->sessionId_) {
        return false;
    }
    outChain = impl_->resultChain_;
    return !outChain.empty();
}

} // namespace yg
