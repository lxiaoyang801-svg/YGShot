#include "smart_selector.h"
#include <uiautomation.h>
#include <unordered_map>

namespace yg {

namespace {

// 参考 snow-shot：kScreenshotSelectionMinimumSize = 1.0
constexpr int kMinRegionSize = 1;
// 链头小到不可用的装饰/隐藏节点直接丢弃（kMinRegionSize=1 的必要保护）
constexpr int kMinUsableSize = 8;
// 单窗口节点数上限（正常 200~600，防异常窗口撑爆内存）
constexpr UINT kMaxNodes = 12000;
// 建树队列长度上限（鼠标快速划过多个窗口时只保留最近几个）
constexpr size_t kMaxBuildQueue = 6;
// 预热窗口数：Z 序最前几个（鼠标最可能先碰到的）
constexpr int kPrebuildWindows = 3;
// 目标窗口无响应时跳过 UIA（跨进程调用会把后台线程一起拖死），直接退化为窗口级
constexpr UINT kHungProbeMs = 100;
// 上溯层数保护
constexpr int kMaxAncestors = 64;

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
    return (r.right - r.left >= kMinRegionSize) && (r.bottom - r.top >= kMinRegionSize);
}

inline bool rectSame(const RECT& a, const RECT& b) {
    return std::abs(a.left - b.left) <= 1 && std::abs(a.top - b.top) <= 1 &&
           std::abs(a.right - b.right) <= 1 && std::abs(a.bottom - b.bottom) <= 1;
}

inline bool rectContains(const RECT& outer, const RECT& inner) {
    return outer.left <= inner.left + 1 && outer.top <= inner.top + 1 &&
           outer.right >= inner.right - 1 && outer.bottom >= inner.bottom - 1;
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

// UIA 树节点（扁平存放，parent 为数组下标）
struct ElemNode {
    RECT rect{};
    int parent = -1;
};

// 规范化候选层级链（snow-shot 的 hit path 语义：从最深元素到最外层窗口的祖先路径）
std::vector<RECT> normalizeChain(std::vector<RECT> raw, POINT localPt, const RECT& fullBounds,
                                 const RECT& monRect, const RECT& deskRect) {
    std::vector<RECT> uniq;
    uniq.reserve(raw.size() + 2);
    for (RECT r : raw) {
        if (!clampRectTo(r, fullBounds)) continue;
        if (!PtInRect(&r, localPt)) continue;
        bool dup = false;
        for (const RECT& kept : uniq) {
            if (rectSame(kept, r)) { dup = true; break; }
        }
        if (!dup) uniq.push_back(r);
    }
    for (RECT r : { monRect, deskRect }) {
        if (!clampRectTo(r, fullBounds) || !PtInRect(&r, localPt)) continue;
        bool dup = false;
        for (const RECT& kept : uniq) {
            if (rectSame(kept, r)) { dup = true; break; }
        }
        if (!dup) uniq.push_back(r);
    }
    if (uniq.empty()) uniq.push_back(monRect);

    std::stable_sort(uniq.begin(), uniq.end(), [](const RECT& a, const RECT& b) {
        return rectArea(a) < rectArea(b);
    });

    std::vector<RECT> out;
    out.reserve(uniq.size());
    out.push_back(uniq[0]);
    for (size_t i = 1; i < uniq.size(); ++i) {
        const RECT& cur = out.back();
        const RECT& cand = uniq[i];
        if (!rectContains(cand, cur)) continue;
        if (rectArea(cand) <= rectArea(cur)) continue;  // 只往前推进，不过滤小幅增长
        out.push_back(cand);
    }
    while (out.size() > 1 &&
           (rectW(out.front()) < kMinUsableSize || rectH(out.front()) < kMinUsableSize)) {
        out.erase(out.begin());
    }
    return out;
}

// 窗口内可见子 HWND 矩形（同进程枚举，无跨进程 COM 开销；补 UIA 可能漏掉的子窗口）
struct ChildHwndCtx {
    RECT virtualBounds{};
    RECT winLocalRect{};
    std::vector<RECT> out;
};

BOOL CALLBACK enumChildProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<ChildHwndCtx*>(lp);
    if (!IsWindowVisible(hwnd)) return TRUE;
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return TRUE;
    OffsetRect(&rc, -ctx->virtualBounds.left, -ctx->virtualBounds.top);
    RECT clipped{};
    if (IntersectRect(&clipped, &rc, &ctx->winLocalRect)) {
        if (clampRectTo(clipped, ctx->winLocalRect)) ctx->out.push_back(clipped);
    }
    return TRUE;
}

} // namespace

struct SmartSelector::Impl {
    // ---- 会话与建树队列（mu_ 保护）----
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool active_ = false;
    uint32_t sid_ = 0;
    RECT vBounds_{};
    std::vector<WindowCandidate> wins_;
    HWND notify_ = nullptr;
    UINT msg_ = 0;
    std::vector<HWND> buildQueue_;

    // ---- 每个窗口的元素树（treeMu_ 保护，主线程读、后台写）----
    std::mutex treeMu_;
    struct WinTree {
        bool ready = false;
        bool queued = false;  // 已在建树队列里
        int attempts = 0;     // 失败次数（provider 首次常失败，允许重试一次）
        std::vector<ElemNode> nodes;
    };
    std::unordered_map<HWND, WinTree> trees_;

    enum class BuildResult { Ok, Empty, Failed };

    std::thread th_;

    // ---- 仅 worker 线程访问 ----
    ComPtr<IUIAutomation> uia_;
    ComPtr<IUIAutomationCacheRequest> cacheReq_;
    ComPtr<IUIAutomationCondition> trueCond_;
    bool uiaTried_ = false;

    bool ensureUia() {
        if (uia_) return true;
        if (uiaTried_) return false;  // 失败不重试，避免每次建树白付 COM 冷启动
        uiaTried_ = true;

        ComPtr<IUIAutomation> inst;
        HRESULT hr = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&inst));
        if (FAILED(hr)) {
            hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&inst));
        }
        if (FAILED(hr) || !inst) return false;

        // 跨进程 provider 卡死保护
        ComPtr<IUIAutomation2> uia2;
        if (SUCCEEDED(inst.As(&uia2)) && uia2) {
            uia2->put_ConnectionTimeout(150);
            uia2->put_TransactionTimeout(200);
        }

        if (FAILED(inst->CreateCacheRequest(&cacheReq_)) || !cacheReq_) return false;
        cacheReq_->AddProperty(UIA_BoundingRectanglePropertyId);
        cacheReq_->AddProperty(UIA_IsOffscreenPropertyId);
        cacheReq_->put_AutomationElementMode(AutomationElementMode_Full);

        if (FAILED(inst->CreateTrueCondition(&trueCond_)) || !trueCond_) return false;

        uia_ = std::move(inst);
        return true;
    }

    // 后台线程：把一个窗口的整棵 UIA 树取成纯数据（矩形 + 父子关系）
    BuildResult buildTree(HWND hwnd, const RECT& vBounds, const RECT& winLocal,
                          std::vector<ElemNode>& out) {
        out.clear();
        if (!ensureUia()) return BuildResult::Failed;

        // 目标窗口无响应时不做 UIA，直接退化为窗口级
        DWORD_PTR alive = 0;
        if (!SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, kHungProbeMs,
                                 &alive)) {
            return BuildResult::Failed;
        }

        ComPtr<IUIAutomationElement> root;
        if (FAILED(uia_->ElementFromHandle(hwnd, &root)) || !root) return BuildResult::Failed;

        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(root->FindAllBuildCache(TreeScope_Subtree, trueCond_.Get(), cacheReq_.Get(),
                                           &arr)) ||
            !arr) {
            return BuildResult::Failed;
        }

        int count = 0;
        arr->get_Length(&count);
        if (count <= 0) return BuildResult::Empty;
        const int n = std::min<int>(count, static_cast<int>(kMaxNodes));

        // 第一遍：逐节点读缓存矩形（本地缓存，不跨进程），转成虚拟桌面局部坐标
        struct RawNode {
            RECT rect{};
            bool hasRect = false;
        };
        std::vector<RawNode> raw;
        raw.resize(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            ComPtr<IUIAutomationElement> e;
            if (FAILED(arr->GetElement(i, &e)) || !e) continue;

            RECT rc{};
            if (FAILED(e->get_CachedBoundingRectangle(&rc))) continue;
            if (rc.right <= rc.left || rc.bottom <= rc.top) continue;

            BOOL offscreen = FALSE;
            bool visible = true;
            if (SUCCEEDED(e->get_CachedIsOffscreen(&offscreen))) visible = (offscreen == FALSE);
            if (!visible) continue;

            OffsetRect(&rc, -vBounds.left, -vBounds.top);
            RECT clipped{};
            if (!IntersectRect(&clipped, &rc, &winLocal)) continue;
            if (!clampRectTo(clipped, winLocal)) continue;

            raw[static_cast<size_t>(i)].rect = clipped;
            raw[static_cast<size_t>(i)].hasRect = true;
        }

        // 第二遍：用 FindAll 的前序顺序 + 矩形包含关系还原父子（geometry.rs 的
        // "父先子后" 语义：父一定排在子之前，所以用栈就能重建）
        out.resize(static_cast<size_t>(n));
        std::vector<int> stack;
        stack.reserve(32);
        for (int i = 0; i < n; ++i) {
            out[static_cast<size_t>(i)].parent = stack.empty() ? -1 : stack.back();
            if (!raw[static_cast<size_t>(i)].hasRect) continue;  // 无矩形的容器节点：不参与几何回溯
            const RECT& rc = raw[static_cast<size_t>(i)].rect;
            while (!stack.empty()) {
                const RECT& top = raw[static_cast<size_t>(stack.back())].rect;
                if (rectContains(top, rc)) break;
                stack.pop_back();
            }
            out[static_cast<size_t>(i)].rect = rc;
            stack.push_back(i);
        }

        // 去掉没有矩形的占位节点（保留索引会让后续 parent 失效，这里统一重映射）
        std::vector<int> remap(static_cast<size_t>(n), -1);
        std::vector<ElemNode> compact;
        compact.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            if (!raw[static_cast<size_t>(i)].hasRect) continue;
            remap[static_cast<size_t>(i)] = static_cast<int>(compact.size());
            ElemNode node;
            node.rect = out[static_cast<size_t>(i)].rect;
            node.parent = out[static_cast<size_t>(i)].parent;
            compact.push_back(node);
        }
        for (ElemNode& node : compact) {
            int p = node.parent;
            while (p >= 0 && remap[static_cast<size_t>(p)] < 0) {
                p = out[static_cast<size_t>(p)].parent;
            }
            node.parent = (p >= 0) ? remap[static_cast<size_t>(p)] : -1;
        }
        out = std::move(compact);

        // 子 HWND 补进树（作为窗口的直接子级；UIA 树有时不含这些中间层）
        ChildHwndCtx ctx{ vBounds, winLocal, {} };
        EnumChildWindows(hwnd, enumChildProc, reinterpret_cast<LPARAM>(&ctx));
        for (const RECT& r : ctx.out) {
            ElemNode node;
            node.rect = r;
            node.parent = -1;
            out.push_back(node);
        }
        return out.empty() ? BuildResult::Empty : BuildResult::Ok;
    }

    void workerMain() {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uiaTried_ = false;  // 线程是新的（releaseIdle 后重建），必须允许重新尝试 COM
        for (;;) {
            HWND target = nullptr;
            RECT vBounds{}, winLocal{};
            HWND notify = nullptr;
            UINT msg = 0;
            uint32_t sid = 0;
            bool found = false;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&]() { return stop_ || (active_ && !buildQueue_.empty()); });
                if (stop_) break;
                target = buildQueue_.front();
                buildQueue_.erase(buildQueue_.begin());
                vBounds = vBounds_;
                notify = notify_;
                msg = msg_;
                sid = sid_;
                for (const auto& w : wins_) {
                    if (w.hwnd == target) { winLocal = w.rect; found = true; break; }
                }
            }

            std::vector<ElemNode> nodes;
            BuildResult res = BuildResult::Failed;
            if (found && target) res = buildTree(target, vBounds, winLocal, nodes);

            bool alive = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                alive = active_ && (sid_ == sid);
            }
            if (!alive) continue;

            {
                std::lock_guard<std::mutex> lk(treeMu_);
                WinTree& slot = trees_[target];
                slot.queued = false;
                if (res == BuildResult::Failed) {
                    // provider 首次常失败（无障碍树刚被唤醒），允许重试一次再放弃
                    slot.attempts++;
                    slot.ready = (slot.attempts >= 2);
                } else {
                    slot.ready = true;  // Empty 也算就绪：自绘窗口本来就没有子元素几何
                }
                slot.nodes = std::move(nodes);
            }
            if (alive && notify && msg) PostMessageW(notify, msg, 0, 0);
        }
        {
            std::lock_guard<std::mutex> lk(treeMu_);
            trees_.clear();
        }
        cacheReq_.Reset();
        trueCond_.Reset();
        uia_.Reset();
        if (SUCCEEDED(comHr)) CoUninitialize();
    }

    // 请求建树（非阻塞）。已就绪或在队列里的窗口直接忽略，避免每帧重复排队。
    void requestBuild(HWND hwnd) {
        if (!hwnd) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!active_) return;
        }
        {
            std::lock_guard<std::mutex> lk(treeMu_);
            auto it = trees_.find(hwnd);
            if (it != trees_.end()) {
                if (it->second.ready || it->second.queued) return;
                it->second.queued = true;
            } else {
                WinTree slot;
                slot.queued = true;
                trees_.emplace(hwnd, std::move(slot));
            }
        }
        HWND victim = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!active_) return;
            if (buildQueue_.size() >= kMaxBuildQueue) {
                victim = buildQueue_.back();
                buildQueue_.pop_back();
            }
            buildQueue_.insert(buildQueue_.begin(), hwnd);  // 鼠标当前窗口优先
        }
        if (victim && victim != hwnd) {
            // 被挤出队列的窗口要清 queued，否则以后再也排不进来
            std::lock_guard<std::mutex> lk(treeMu_);
            auto it = trees_.find(victim);
            if (it != trees_.end() && !it->second.ready) it->second.queued = false;
        }
        cv_.notify_one();
    }
};

SmartSelector::SmartSelector() : impl_(std::make_unique<Impl>()) {}

SmartSelector::~SmartSelector() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu_);
        impl_->active_ = false;
        impl_->stop_ = true;
        impl_->buildQueue_.clear();
    }
    impl_->cv_.notify_all();
    if (impl_->th_.joinable()) impl_->th_.join();
}

void SmartSelector::beginSession(const RECT& virtualBounds,
                                 const std::vector<WindowCandidate>& topWindows,
                                 HWND notifyHwnd,
                                 UINT notifyMsg) {
    if (!impl_->th_.joinable()) {
        {
            std::lock_guard<std::mutex> lk(impl_->mu_);
            impl_->stop_ = false;
        }
        impl_->th_ = std::thread([impl = impl_.get()]() { impl->workerMain(); });
    }

    std::vector<WindowCandidate> wins;
    wins.reserve(topWindows.size());
    for (const auto& w : topWindows) {
        if (w.hwnd && w.hwnd != notifyHwnd) wins.push_back(w);
    }

    {
        std::lock_guard<std::mutex> lk(impl_->treeMu_);
        impl_->trees_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mu_);
        impl_->active_ = true;
        impl_->sid_++;
        impl_->vBounds_ = virtualBounds;
        impl_->wins_ = std::move(wins);
        impl_->notify_ = notifyHwnd;
        impl_->msg_ = notifyMsg;
        impl_->buildQueue_.clear();
    }

    // 预热：Z 序最前几个「像样的」窗口（跳过 tooltip / 阴影 / IME 状态窗这类小浮层，
    // 否则它们会白占预热名额，真正要框的窗口要等好几轮才轮到）
    std::vector<HWND> pre;
    pre.reserve(static_cast<size_t>(kPrebuildWindows));
    for (const auto& w : impl_->wins_) {
        if (static_cast<int>(pre.size()) >= kPrebuildWindows) break;
        if (rectW(w.rect) < 64 || rectH(w.rect) < 64) continue;
        pre.push_back(w.hwnd);
    }
    for (auto it = pre.rbegin(); it != pre.rend(); ++it) {
        impl_->requestBuild(*it);  // 逆序入队，队首仍是最顶层的窗口
    }
}

void SmartSelector::endSession() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu_);
        impl_->active_ = false;
        impl_->sid_++;
        impl_->buildQueue_.clear();
        impl_->wins_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->treeMu_);
        impl_->trees_.clear();
    }
    impl_->cv_.notify_one();
}

void SmartSelector::releaseIdle() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu_);
        if (impl_->active_) return;
        impl_->stop_ = true;
        impl_->buildQueue_.clear();
        impl_->wins_.clear();
        impl_->wins_.shrink_to_fit();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->treeMu_);
        impl_->trees_.clear();
    }
    impl_->cv_.notify_all();
    if (impl_->th_.joinable()) impl_->th_.join();
}

std::vector<RECT> SmartSelector::queryAsync(POINT localPt) {
    RECT vBounds{};
    HWND hitHwnd = nullptr;
    RECT hitRect{};
    {
        std::lock_guard<std::mutex> lk(impl_->mu_);
        if (!impl_->active_) return {};
        vBounds = impl_->vBounds_;
        for (const auto& w : impl_->wins_) {
            if (PtInRect(&w.rect, localPt)) { hitHwnd = w.hwnd; hitRect = w.rect; break; }
        }
    }

    const RECT fullBounds{ 0, 0, rectW(vBounds), rectH(vBounds) };
    const POINT screenPt{ localPt.x + vBounds.left, localPt.y + vBounds.top };
    const RECT monRect = getMonitorLocalRect(screenPt, vBounds);

    std::vector<RECT> raw;
    bool ready = false;

    if (hitHwnd) {
        raw.push_back(hitRect);

        std::lock_guard<std::mutex> lk(impl_->treeMu_);
        auto it = impl_->trees_.find(hitHwnd);
        if (it != impl_->trees_.end() && it->second.ready) {
            ready = true;
            const std::vector<ElemNode>& nodes = it->second.nodes;

            // 找包含该点、面积最小的元素（同面积时取下标更大者 = 前序更靠后 = 更深）
            int best = -1;
            int64_t bestArea = 0;
            for (size_t i = 0; i < nodes.size(); ++i) {
                const RECT& r = nodes[i].rect;
                if (!PtInRect(&r, localPt)) continue;
                const int64_t a = rectArea(r);
                if (best < 0 || a <= bestArea) { best = static_cast<int>(i); bestArea = a; }
            }
            // 沿 parent 上溯，构造内→外的链
            int cur = best;
            int guard = 0;
            while (cur >= 0 && guard++ < kMaxAncestors) {
                raw.push_back(nodes[static_cast<size_t>(cur)].rect);
                cur = nodes[static_cast<size_t>(cur)].parent;
            }
        }
    }

    if (hitHwnd && !ready) impl_->requestBuild(hitHwnd);

    return normalizeChain(std::move(raw), localPt, fullBounds, monRect, fullBounds);
}

} // namespace yg
