#include "scroll_capture.h"
#include "scroll_simd.h"
#include "capture.h"
#include "dxgi_capture.h"
#include "lang.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <intrin.h>
#include <thread>
#include <unordered_map>

namespace yg {

namespace {

constexpr wchar_t kScrollClass[] = L"YGShot_ScrollAuxWindow";
constexpr UINT_PTR kTimerGrab = 1;
constexpr UINT_PTR kTimerAutoScroll = 2;
constexpr UINT kTickActiveMs = 16;
constexpr UINT kTickQuietMs  = 45;
constexpr int  kQuietSlowAfter = 120;
constexpr int  kTailRefreshTick = 6;
constexpr UINT kAutoScrollMs = 24;
constexpr int  kAutoWheelMicro = 24;
constexpr int  kAutoStationaryMinDelta = 360;
constexpr ULONGLONG kAutoStationaryMinMs = 450;
constexpr int kHkCancel = 9001;
constexpr int kHkDone   = 9002;
constexpr UINT WM_SCROLL_OCR_DONE = WM_APP + 210;
constexpr UINT WM_SCROLL_WHEEL_WAKE = WM_APP + 211;

// snow-shot 内核常量，与 estimator.rs / region.rs / state.rs 一一对应。
constexpr float kLoweRatio       = 0.8f;
constexpr float kMinResidualGain = 0.15f;
constexpr float kMinConfidence   = 0.65f;
constexpr float kExtendedMotionConfidence = 0.75f; // 超出 0.60 比例的大位移需更高置信度才采纳
// 单帧可接受的基础/扩展最大位移比例：保留至少 max(96px, 25% h) 重叠区，
// 严格对齐 bandHeight() 的 h/4 下限，杜绝 (0.75h, 0.78h] 静默丢帧死区。
constexpr float kMaxMotionRatio  = 0.6f;
constexpr float kExtendedMotionRatio = 0.75f;

inline int baseMaxMotionShift(int h) {
    return static_cast<int>(std::floor(static_cast<float>(h) * kMaxMotionRatio));
}
inline int extendedMaxMotionShift(int h) {
    const int base = baseMaxMotionShift(h);
    const int minOverlap = std::max(96, h / 4);
    const int byRatio = static_cast<int>(std::floor(static_cast<float>(h) * kExtendedMotionRatio));
    const int byOverlap = std::max(0, h - minOverlap);
    return std::max(base, std::min(byRatio, byOverlap));
}
constexpr float kMaxHammingF     = 64.0f;   // 与 Rust MAX_HAMMING_DISTANCE 一致
constexpr float kSsimC1          = 6.5025f;
constexpr float kSsimC2          = 58.5225f;
constexpr int   kDownsample      = 4;
constexpr int   kDescRadius      = 12;

// ---- 临时诊断：单帧三段耗时（拿到实测数字后移除） ----
struct PerfStat {
    static constexpr int kCap = 512;
    double grab[kCap]{};
    double stitch[kCap]{};
    double thumb[kCap]{};
    int n = 0;
    int failedFrames = 0;
    void push(double g, double s, double t) {
        if (n >= kCap) return;
        grab[n] = g; stitch[n] = s; thumb[n] = t; ++n;
    }
};
PerfStat& perfStat() { static PerfStat s; return s; }

double perfNowMs() {
    static const double kToMs = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * kToMs;
}

void perfDump() {
    PerfStat& p = perfStat();
    if (p.n <= 0) return;
    wchar_t dir[MAX_PATH]{};
    const DWORD got = GetTempPathW(MAX_PATH, dir);
    if (got == 0 || got >= MAX_PATH) return;
    const std::wstring file = std::wstring(dir) + L"ygshot_perf.txt";
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, file.c_str(), L"w") != 0 || !fp) return;
    fwprintf(fp, L"frames=%d failed=%d\n", p.n, p.failedFrames);
    auto line = [&](const wchar_t* name, const double* v) {
        std::vector<double> s(v, v + p.n);
        std::sort(s.begin(), s.end());
        double sum = 0.0;
        int over16 = 0;
        for (double x : s) {
            sum += x;
            if (x > 16.0) ++over16;
        }
        const double p50 = s[static_cast<size_t>(p.n) / 2];
        const double p95 = s[std::min(p.n - 1, static_cast<int>(p.n * 0.95))];
        fwprintf(fp, L"%ls mean=%.2f p50=%.2f p95=%.2f max=%.2f over16ms=%d\n",
                 name, sum / p.n, p50, p95, s.back(), over16);
    };
    line(L"grab", p.grab);
    line(L"stitch", p.stitch);
    line(L"thumb", p.thumb);
    double total[PerfStat::kCap]{};
    for (int i = 0; i < p.n; ++i) total[i] = p.grab[i] + p.stitch[i] + p.thumb[i];
    line(L"total", total);
    fclose(fp);
    p.n = 0;
    p.failedFrames = 0;
}

constexpr float kInfDist         = 1.0e9f;

// ---- 有界并行：固定静态分块（对照 snow-shot 的 rayon par_iter；单核或线程创建失败自动退回串行） ----
int workerThreads() {
    static const int n = [] {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        int c = static_cast<int>(si.dwNumberOfProcessors);
        if (c < 1) c = 1;
        if (c > 8) c = 8;   // 上限 8：给采集/UI 线程留核，低内存机器也不会起太多线程
        return c;
    }();
    return n;
}

struct ThreadJoiner {
    std::vector<std::thread>& pool;
    ~ThreadJoiner() {
        for (std::thread& t : pool)
            if (t.joinable()) t.join();
    }
};

// tasks 个互相独立的任务静态切成 threads 段：主线程跑第 0 段，其余并发；任何路径都会 join 回收。
template <typename Fn>
void parallelFor(int tasks, Fn fn) {
    if (tasks <= 0) return;
    const int threads = std::min(workerThreads(), tasks);
    if (threads <= 1) {
        for (int i = 0; i < tasks; ++i) fn(i);
        return;
    }
    std::vector<std::thread> pool;
    ThreadJoiner joiner{pool};
    int spawned = 0;
    try {
        pool.reserve(static_cast<size_t>(threads - 1));
        for (int t = 1; t < threads; ++t) {
            const int begin = t * tasks / threads;
            const int end = (t + 1) * tasks / threads;
            pool.emplace_back([&fn, begin, end] {
                for (int i = begin; i < end; ++i) fn(i);
            });
            spawned = t;
        }
    } catch (...) {
        // 线程创建失败（资源不足）：已启动的段照常跑，剩余段由主线程补齐，不崩不降级正确性
    }
    const int end0 = tasks / threads;
    for (int i = 0; i < end0; ++i) fn(i);
    if (spawned < threads - 1) {
        const int begin = (spawned + 1) * tasks / threads;
        for (int i = begin; i < tasks; ++i) fn(i);
    }
}

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float clampRange(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
inline uint8_t lumaOf(const uint8_t* p) {
    return static_cast<uint8_t>((29u * p[0] + 150u * p[1] + 77u * p[2] + 128u) >> 8);
}

// 只比较可见 RGB，忽略 alpha（DXGI / BitBlt 的 alpha 不保证稳定）
inline bool visibleRowEqual(const uint8_t* a, const uint8_t* b, int w) {
    for (int x = 0; x < w; ++x) {
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) return false;
        a += 4;
        b += 4;
    }
    return true;
}

struct BriefPair { int ax, ay, bx, by; };
const std::array<BriefPair, 256>& briefPairs() {
    static const std::array<BriefPair, 256> pairs = [] {
        std::array<BriefPair, 256> out{};
        uint32_t s = 0x9E3779B9u;
        auto next = [&]() { s = s * 1664525u + 1013904223u; return (s >> 16) & 0xFFFFu; };
        for (int i = 0; i < 256; ++i) {
            const int span = 2 * kDescRadius + 1;
            out[i] = BriefPair{
                static_cast<int>(next() % span) - kDescRadius,
                static_cast<int>(next() % span) - kDescRadius,
                static_cast<int>(next() % span) - kDescRadius,
                static_cast<int>(next() % span) - kDescRadius };
        }
        return out;
    }();
    return pairs;
}

} // namespace

// ==================== ScrollStitcher（snow-shot 决策逻辑复刻） ====================

bool ScrollStitcher::init(int width, int height) {
    reset();
    if (width < 5 || height < 5) return false;
    w_ = width;
    h_ = height;
    rowBytes_ = static_cast<size_t>(w_) * 4;
    const int byRows = static_cast<int>(kMaxBytes / rowBytes_);
    maxRows_ = std::min(kMaxRows, byRows);
    if (maxRows_ < h_) maxRows_ = h_;
    tileCols_ = (w_ + kTileSize - 1) / kTileSize;
    tileRows_ = (h_ + kTileSize - 1) / kTileSize;
    const size_t frameBytes = static_cast<size_t>(h_) * rowBytes_;
    previousRaw_.assign(frameBytes, 0);
    syntheticRef_.assign(frameBytes, 0);
    first_ = true;
    tailRefreshed_ = true;
    return true;
}

void ScrollStitcher::reset() {
    canvas_.clear();
    previousRaw_.clear();
    syntheticRef_.clear();
    cachedRefFeatures_.clear();
    featA_.clear();
    featB_.clear();
    obsScratch_.clear();
    w_ = 0; h_ = 0; maskCols_ = 0; rowBytes_ = 0;
    maxRows_ = 0; canvasH_ = 0; tileCols_ = 0; tileRows_ = 0;
    first_ = true; lost_ = false; syncLost_ = false; full_ = false; tailRefreshed_ = false;
    dirtyFromRow_ = 0; sceneCutStreak_ = 0; noMotionStreak_ = 0; indeterminateStreak_ = 0;
    stuckSinceMs_ = 0;
    refMode_ = RefMode::Synthetic;
    loadedWindow_ = -1;
    statePos_ = 0;
    maxPosition_ = 0;
    refFeaturesValid_ = false;
}

// POPCNT（SSE4.2）运行期探测一次：老 CPU 自动退回逐位计数（AGENTS 第 9 条第 11 款）
static bool cpuHasPopcnt() {
#if defined(_M_X64) || defined(_M_AMD64)
    static const bool value = [] {
        int regs[4]{};
        __cpuid(regs, 1);
        return (regs[2] & (1 << 23)) != 0;
    }();
    return value;
#else
    return false;
#endif
}

// AVX2 运行期探测：CPUID 要看 OSXSAVE + AVX + XCR0 的 YMM 位，缺一不可（老系统会漏保存 YMM）。
static bool cpuHasAvx2() {
#if defined(_M_X64) || defined(_M_AMD64)
    static const bool value = [] {
        int regs[4]{};
        __cpuid(regs, 0);
        if (regs[0] < 7) return false;
        __cpuid(regs, 1);
        const bool osxsave = (regs[2] & (1 << 27)) != 0;
        const bool avx = (regs[2] & (1 << 28)) != 0;
        if (!osxsave || !avx) return false;
        if ((_xgetbv(0) & 0x6) != 0x6) return false;
        __cpuidex(regs, 7, 0);
        return (regs[1] & (1 << 5)) != 0;
    }();
    return value;
#else
    return false;
#endif
}

int ScrollStitcher::tileIndex(int x, int y) const {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return -1;
    return (y / kTileSize) * tileCols_ + (x / kTileSize);
}

// 1/4 降采样亮度图 + 3x3 模糊 + Sobel 梯度幅值（对应 region.rs 的 GrayImage）
ScrollStitcher::GrayDown ScrollStitcher::makeGrayDown(const uint8_t* bgra, int w, int h) {
    GrayDown g;
    g.w = (w + kDownsample - 1) / kDownsample;
    g.h = (h + kDownsample - 1) / kDownsample;
    g.lum.assign(static_cast<size_t>(g.w) * g.h, 0.0f);
    g.grad.assign(static_cast<size_t>(g.w) * g.h, 0.0f);
    // 先把每个输入行的亮度算进行缓冲（可走 AVX2），再做 4x4 整数求和。
    // 整数加法与求和顺序无关，所以块内和与原来逐像素相加完全一致；cnt 只统计真实存在的像素。
    const bool avx2 = cpuHasAvx2();
    std::vector<uint8_t> rowLuma(static_cast<size_t>(w) * kDownsample);
    for (int y = 0; y < g.h; ++y) {
        const int sy0 = y * kDownsample;
        const int nRows = std::min(kDownsample, h - sy0);
        for (int r = 0; r < nRows; ++r) {
            const uint8_t* src = bgra + static_cast<size_t>(sy0 + r) * w * 4;
            uint8_t* dstRow = rowLuma.data() + static_cast<size_t>(r) * w;
            if (avx2) {
                scrollsimd::lumaRow(src, dstRow, w);
            } else {
                for (int x = 0; x < w; ++x) dstRow[x] = lumaOf(src + static_cast<size_t>(x) * 4);
            }
        }
        for (int x = 0; x < g.w; ++x) {
            const int sx0 = x * kDownsample;
            const int nCols = std::min(kDownsample, w - sx0);
            int sum = 0;
            for (int r = 0; r < nRows; ++r) {
                const uint8_t* line = rowLuma.data() + static_cast<size_t>(r) * w + sx0;
                for (int dx = 0; dx < nCols; ++dx) sum += line[dx];
            }
            const int cnt = nRows * nCols;
            g.lum[static_cast<size_t>(y) * g.w + x] = cnt ? static_cast<float>(sum) / cnt : 0.0f;
        }
    }
    std::vector<float> blur = g.lum;
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            float s = 0.0f;
            int c = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const int yy = std::min(g.h - 1, std::max(0, y + dy));
                    const int xx = std::min(g.w - 1, std::max(0, x + dx));
                    s += g.lum[static_cast<size_t>(yy) * g.w + xx];
                    ++c;
                }
            }
            blur[static_cast<size_t>(y) * g.w + x] = s / c;
        }
    }
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            auto at = [&](int yy, int xx) -> float {
                yy = std::min(g.h - 1, std::max(0, yy));
                xx = std::min(g.w - 1, std::max(0, xx));
                return blur[static_cast<size_t>(yy) * g.w + xx];
            };
            const float gx = at(y - 1, x + 1) + 2.0f * at(y, x + 1) + at(y + 1, x + 1)
                           - at(y - 1, x - 1) - 2.0f * at(y, x - 1) - at(y + 1, x - 1);
            const float gy = at(y + 1, x - 1) + 2.0f * at(y + 1, x) + at(y + 1, x + 1)
                           - at(y - 1, x - 1) - 2.0f * at(y - 1, x) - at(y - 1, x + 1);
            g.grad[static_cast<size_t>(y) * g.w + x] = std::sqrt(gx * gx + gy * gy);
        }
    }
    return g;
}

float ScrollStitcher::SimMap::atTile(int tile) const {
    if (tile < 0 || tile >= static_cast<int>(tiles.size()) || !tiles[tile].valid) return -1.0f;
    return tiles[tile].value;
}

float ScrollStitcher::SimMap::textureAt(int tile) const {
    if (tile < 0 || tile >= static_cast<int>(tiles.size())) return 0.0f;
    return tiles[tile].texture;
}

float ScrollStitcher::SimMap::atPoint(int x, int y) const {
    if (x < 0 || y < 0 || cols <= 0 || rows <= 0) return -1.0f;
    const int col = x / ScrollStitcher::kTileSize;
    const int row = y / ScrollStitcher::kTileSize;
    if (col >= cols || row >= rows) return -1.0f;
    return atTile(row * cols + col);
}

float ScrollStitcher::SimMap::mean() const {
    float sum = 0.0f, total = 0.0f;
    for (size_t i = 0; i < tiles.size(); ++i) {
        if (!tiles[i].valid) continue;
        const float weight = 0.1f + 0.9f * tiles[i].texture;
        sum += tiles[i].value * weight;
        total += weight;
    }
    return total > 0.0f ? sum / total : 0.0f;
}

// 分块 SSIM-like 相似度图（对应 region.rs 的 SimilarityMap::between + median_filtered）
ScrollStitcher::SimMap ScrollStitcher::buildSimMap(const GrayDown& reference,
                                                   const GrayDown& incoming,
                                                   int offset) const {
    SimMap map;
    map.cols = tileCols_;
    map.rows = tileRows_;
    const int n = tileCols_ * tileRows_;
    map.tiles.assign(static_cast<size_t>(n), TileSim{});
    const bool aligned = (offset % kDownsample == 0);
    const float displacement = -static_cast<float>(offset) / kDownsample;
    const int64_t whole = static_cast<int64_t>(std::floor(displacement));
    const float fraction = displacement - static_cast<float>(whole);
    const int64_t dy = whole;
    const int nextY = (fraction != 0.0f) ? 1 : 0;

    for (int tile = 0; tile < n; ++tile) {
        const int col = tile % tileCols_;
        const int row = tile / tileCols_;
        const int x0 = col * kTileSize, y0 = row * kTileSize;
        const int x1 = std::min(x0 + kTileSize, w_);
        const int y1 = std::min(y0 + kTileSize, h_);
        const int sx0 = x0 / kDownsample;
        const int sy0 = y0 / kDownsample;
        const int sx1 = (x1 + kDownsample - 1) / kDownsample;
        const int sy1 = (y1 + kDownsample - 1) / kDownsample;
        const int expected = (sx1 - sx0) * (sy1 - sy0);
        const int64_t left = std::max<int64_t>(sx0, 0);
        const int64_t right = std::min<int64_t>(std::min(sx1, incoming.w),
                                                static_cast<int64_t>(reference.w));
        const int64_t top = std::max<int64_t>(sy0, -dy);
        const int64_t bottom = std::min<int64_t>(std::min(sy1, incoming.h),
                                                 static_cast<int64_t>(reference.h) - dy - nextY);
        if (left >= right || top >= bottom) continue;
        const int width = static_cast<int>(right - left);
        const int sampleCount = width * static_cast<int>(bottom - top);
        if (sampleCount < std::max(4, (expected + 1) / 2)) continue;

        double refSum = 0.0, incSum = 0.0;
        for (int64_t y = top; y < bottom; ++y) {
            const size_t r = static_cast<size_t>(y + dy) * reference.w + static_cast<size_t>(left);
            const size_t rn = r + static_cast<size_t>(nextY) * reference.w;
            const size_t i = static_cast<size_t>(y) * incoming.w + static_cast<size_t>(left);
            for (int xx = 0; xx < width; ++xx) {
                const float rv = aligned ? reference.lum[r + xx]
                    : reference.lum[r + xx] * (1.0f - fraction) + reference.lum[rn + xx] * fraction;
                refSum += rv;
                incSum += incoming.lum[i + xx];
            }
        }
        const float count = static_cast<float>(sampleCount);
        const float meanRef = static_cast<float>(refSum / count);
        const float meanInc = static_cast<float>(incSum / count);
        double refVar = 0.0, incVar = 0.0, cov = 0.0, gradErr = 0.0, meanGrad = 0.0;
        for (int64_t y = top; y < bottom; ++y) {
            const size_t r = static_cast<size_t>(y + dy) * reference.w + static_cast<size_t>(left);
            const size_t rn = r + static_cast<size_t>(nextY) * reference.w;
            const size_t i = static_cast<size_t>(y) * incoming.w + static_cast<size_t>(left);
            for (int xx = 0; xx < width; ++xx) {
                const float rv = aligned ? reference.lum[r + xx]
                    : reference.lum[r + xx] * (1.0f - fraction) + reference.lum[rn + xx] * fraction;
                const float iv = incoming.lum[i + xx];
                const float rd = rv - meanRef;
                const float id = iv - meanInc;
                const float rg = aligned ? reference.grad[r + xx]
                    : reference.grad[r + xx] * (1.0f - fraction) + reference.grad[rn + xx] * fraction;
                const float ig = incoming.grad[i + xx];
                refVar += static_cast<double>(rd) * rd;
                incVar += static_cast<double>(id) * id;
                cov += static_cast<double>(rd) * id;
                gradErr += std::abs(rg - ig);
                meanGrad += std::max(rg, ig);
            }
        }
        refVar /= count; incVar /= count; cov /= count; gradErr /= count; meanGrad /= count;
        const double num = (2.0 * meanRef * meanInc + kSsimC1) * (2.0 * cov + kSsimC2);
        const double den = (static_cast<double>(meanRef) * meanRef +
                            static_cast<double>(meanInc) * meanInc + kSsimC1) * (refVar + incVar + kSsimC2);
        const float ssim = den > 1e-9 ? clamp01(static_cast<float>(num / den)) : 1.0f;
        const float gradSim = clamp01(1.0f - static_cast<float>(gradErr) / 64.0f);
        const float varMax = static_cast<float>(std::max(refVar, incVar));
        const float texture = clamp01((std::sqrt(varMax) / 32.0f +
                                       static_cast<float>(meanGrad) / 64.0f) * 0.5f);
        map.tiles[tile] = TileSim{0.7f * ssim + 0.3f * gradSim, texture, true};
    }

    // 3x3 中值滤波，只聚合 valid 邻居
    const std::vector<float> source = [&] {
        std::vector<float> v(static_cast<size_t>(n), 0.0f);
        for (int i = 0; i < n; ++i) v[i] = map.tiles[i].value;
        return v;
    }();
    for (int row = 0; row < tileRows_; ++row) {
        for (int col = 0; col < tileCols_; ++col) {
            const int idx = row * tileCols_ + col;
            if (!map.tiles[idx].valid) continue;
            float neighbors[9];
            int count = 0;
            for (int nr = std::max(0, row - 1); nr <= std::min(tileRows_ - 1, row + 1); ++nr) {
                for (int nc = std::max(0, col - 1); nc <= std::min(tileCols_ - 1, col + 1); ++nc) {
                    const int ni = nr * tileCols_ + nc;
                    if (map.tiles[ni].valid) neighbors[count++] = source[ni];
                }
            }
            if (count > 0) {
                std::sort(neighbors, neighbors + count);
                map.tiles[idx].value = neighbors[count / 2];
            }
        }
    }
    return map;
}

// 分块均衡的多尺度角点 + 256-bit BRIEF（对照 orb.rs：LEVELS=8 / SCALE_FACTOR=1.2）。
// 单尺度会把低对比黑块里的弱角点直接砍掉，整帧只剩几十个点；8 层金字塔让同一处内容
// 在合适尺度上都成为强角点，弱角点因此不会被一脚踢掉。
int ScrollStitcher::extractFeatures(const uint8_t* bgra, Feature* out, int maxOut) const {
    if (w_ < 32 || h_ < 32 || maxOut <= 0) return 0;
    constexpr int kLevels = 8;
    constexpr float kScale = 1.2f;
    constexpr int kBaseThreshold = 96;
    const bool avx2 = cpuHasAvx2();

    struct Level {
        int w = 0;
        int h = 0;
        std::vector<uint8_t> lum;
    };
    std::vector<Level> levels(static_cast<size_t>(kLevels));
    levels[0].w = w_;
    levels[0].h = h_;
    levels[0].lum.resize(static_cast<size_t>(w_) * h_);
    parallelFor(h_, [&](int y) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * rowBytes_;
        uint8_t* dst = levels[0].lum.data() + static_cast<size_t>(y) * w_;
        if (avx2) {
            scrollsimd::lumaRow(row, dst, w_);
        } else {
            for (int x = 0; x < w_; ++x) dst[x] = lumaOf(row + static_cast<size_t>(x) * 4);
        }
    });
    for (int level = 1; level < kLevels; ++level) {
        const Level& above = levels[static_cast<size_t>(level - 1)];
        Level& cur = levels[static_cast<size_t>(level)];
        cur.w = std::max(1, static_cast<int>(std::lround(above.w / kScale)));
        cur.h = std::max(1, static_cast<int>(std::lround(above.h / kScale)));
        if (cur.w < 24 || cur.h < 24) {
            cur.w = 0;
            cur.h = 0;
            continue;
        }
        cur.lum.resize(static_cast<size_t>(cur.w) * cur.h);
        // 采样坐标先算成表：内层不再每像素做两次 lround，取值与逐像素计算完全一致
        std::vector<int> sx(static_cast<size_t>(cur.w));
        std::vector<int> sy(static_cast<size_t>(cur.h));
        for (int x = 0; x < cur.w; ++x)
            sx[static_cast<size_t>(x)] =
                std::min(above.w - 1, static_cast<int>(std::lround((x + 0.5) * kScale)));
        for (int y = 0; y < cur.h; ++y)
            sy[static_cast<size_t>(y)] =
                std::min(above.h - 1, static_cast<int>(std::lround((y + 0.5) * kScale)));
        parallelFor(cur.h, [&](int y) {
            const uint8_t* src = above.lum.data() + static_cast<size_t>(sy[static_cast<size_t>(y)]) * above.w;
            uint8_t* dst = cur.lum.data() + static_cast<size_t>(y) * cur.w;
            for (int x = 0; x < cur.w; ++x) dst[x] = src[sx[static_cast<size_t>(x)]];
        });
    }

    struct Seed {
        int x;
        int y;
        int resp;
        int tile;
        int level;
        int lx;
        int ly;
    };
    // 扫描按「层 × 行段」切块并行：段起点与 margin 同奇偶，段内序列与串行完全一致，
    // 合并后 seeds 的顺序 = 原串行的 (层, ly, lx) 顺序，后续排序与配额结果不变。
    struct ScanChunk {
        int level;
        int y0;
        int y1;
        std::vector<Seed> seeds;
    };
    std::vector<ScanChunk> chunks;
    std::vector<std::vector<ScanChunk>> perLevel(static_cast<size_t>(kLevels));
    std::vector<std::vector<int>> fxTable(static_cast<size_t>(kLevels));
    std::vector<std::vector<int>> fyTable(static_cast<size_t>(kLevels));
    constexpr int kScanBlocks = 8;
    for (int level = 0; level < kLevels; ++level) {
        const Level& cur = levels[static_cast<size_t>(level)];
        if (cur.w <= 0) continue;
        const float scale = static_cast<float>(w_) / static_cast<float>(cur.w);
        const int margin = std::max(2, static_cast<int>(std::lround(kDescRadius / scale)));
        if (cur.w <= 2 * margin + 4 || cur.h <= 2 * margin + 4) continue;
        // 层坐标 → 原图坐标的映射先算成表：内层不再每点做两次 lround，取值与逐点计算完全一致
        fxTable[static_cast<size_t>(level)].resize(static_cast<size_t>(cur.w));
        for (int lx = 0; lx < cur.w; ++lx)
            fxTable[static_cast<size_t>(level)][static_cast<size_t>(lx)] =
                std::min(w_ - 1, static_cast<int>(std::lround(lx * scale)));
        fyTable[static_cast<size_t>(level)].resize(static_cast<size_t>(cur.h));
        for (int ly = 0; ly < cur.h; ++ly)
            fyTable[static_cast<size_t>(level)][static_cast<size_t>(ly)] =
                std::min(h_ - 1, static_cast<int>(std::lround(ly * scale)));
        const int steps = (cur.h - 2 * margin + 1) / 2;
        if (steps <= 0) continue;
        const int blocks = std::min(kScanBlocks, steps);
        for (int b = 0; b < blocks; ++b) {
            const int s0 = b * steps / blocks;
            const int s1 = (b + 1) * steps / blocks;
            if (s1 <= s0) continue;
            perLevel[static_cast<size_t>(level)].push_back(
                ScanChunk{level, margin + 2 * s0, margin + 2 * s1, {}});
        }
    }
    // 按「块序号外层、层内层」交错：静态连续分段后每个线程各拿到每层一块。第 0 层采样点数约是
    // 第 7 层的 13 倍，若按层主序排列，0 号线程会独吞整个第 0 层、其余线程提前空转。
    for (int b = 0; b < kScanBlocks; ++b)
        for (int level = 0; level < kLevels; ++level) {
            std::vector<ScanChunk>& v = perLevel[static_cast<size_t>(level)];
            if (static_cast<size_t>(b) < v.size()) chunks.push_back(std::move(v[static_cast<size_t>(b)]));
        }
    parallelFor(static_cast<int>(chunks.size()), [&](int i) {
        ScanChunk& c = chunks[static_cast<size_t>(i)];
        const Level& cur = levels[static_cast<size_t>(c.level)];
        const float scale = static_cast<float>(w_) / static_cast<float>(cur.w);
        // 粗层被平滑过，梯度整体变弱：按 1/scale 归一，避免只有第 0 层出点。
        const int threshold = std::max(20, static_cast<int>(kBaseThreshold / scale));
        const int margin = std::max(2, static_cast<int>(std::lround(kDescRadius / scale)));
        const std::vector<int>& fxOf = fxTable[static_cast<size_t>(c.level)];
        const std::vector<int>& fyOf = fyTable[static_cast<size_t>(c.level)];
        c.seeds.reserve(std::min<size_t>(32768,
            (static_cast<size_t>((c.y1 - c.y0) / 2 + 1)) * (static_cast<size_t>(cur.w / 2 + 1))));
        // 描述子窗口越界的采样点在选择阶段必然被丢弃：把范围直接收窄到合法区间，
        // 与原来逐点 continue 得到的采样集合完全一致（起始点按 +2 推进以保持原奇偶）。
        int lxBegin = margin;
        while (lxBegin < kDescRadius) lxBegin += 2;
        const int lxEnd = cur.w - std::max(margin, kDescRadius);
        const __m128i mask00ff = _mm_set1_epi16(0x00FF);
        const __m128i zero = _mm_setzero_si128();
        for (int ly = c.y0; ly < c.y1; ly += 2) {
            if (ly - kDescRadius < 0 || ly + kDescRadius >= cur.h) continue;
            const uint8_t* row = cur.lum.data() + static_cast<size_t>(ly) * cur.w;
            const uint8_t* up = row - cur.w;
            const uint8_t* down = row + cur.w;
            auto emit = [&](int lx, int resp) {
                const int fx = fxOf[static_cast<size_t>(lx)];
                const int fy = fyOf[static_cast<size_t>(ly)];
                const int tile = tileIndex(fx, fy);
                if (tile < 0) return;
                c.seeds.push_back(Seed{fx, fy, resp, tile, c.level, lx, ly});
            };
            int lx = lxBegin;
            // 采样步长 2：同一个 16 字节向量里，第 k 个采样点的邻域正好落在第 k 个 16 位字上
            // （低字节 = 左邻居/自身，从 lx+1 起的向量低字节 = 右邻居），无需任何解包或重排。
            for (; lx + 14 < lxEnd; lx += 16) {
                const __m128i uA = _mm_loadu_si128(reinterpret_cast<const __m128i*>(up + lx - 1));
                const __m128i rA = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + lx - 1));
                const __m128i dA = _mm_loadu_si128(reinterpret_cast<const __m128i*>(down + lx - 1));
                const __m128i uB = _mm_loadu_si128(reinterpret_cast<const __m128i*>(up + lx + 1));
                const __m128i rB = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + lx + 1));
                const __m128i dB = _mm_loadu_si128(reinterpret_cast<const __m128i*>(down + lx + 1));
                const __m128i uL = _mm_and_si128(uA, mask00ff);
                const __m128i rL = _mm_and_si128(rA, mask00ff);
                const __m128i dL = _mm_and_si128(dA, mask00ff);
                const __m128i uR = _mm_and_si128(uB, mask00ff);
                const __m128i rR = _mm_and_si128(rB, mask00ff);
                const __m128i dR = _mm_and_si128(dB, mask00ff);
                const __m128i uC = _mm_srli_epi16(uA, 8);
                const __m128i dC = _mm_srli_epi16(dA, 8);
                const __m128i gx = _mm_sub_epi16(
                    _mm_add_epi16(_mm_add_epi16(uL, _mm_slli_epi16(rL, 1)), dL),
                    _mm_add_epi16(_mm_add_epi16(uR, _mm_slli_epi16(rR, 1)), dR));
                const __m128i gy = _mm_sub_epi16(
                    _mm_add_epi16(_mm_add_epi16(dL, _mm_slli_epi16(dC, 1)), dR),
                    _mm_add_epi16(_mm_add_epi16(uL, _mm_slli_epi16(uC, 1)), uR));
                const __m128i resp = _mm_add_epi16(_mm_max_epi16(gx, _mm_sub_epi16(zero, gx)),
                                                   _mm_max_epi16(gy, _mm_sub_epi16(zero, gy)));
                __m128i hit = _mm_cmpgt_epi16(
                    resp, _mm_set1_epi16(static_cast<short>(threshold - 1)));
                hit = _mm_packs_epi16(hit, hit);
                const int bits = _mm_movemask_epi8(hit) & 0xFF;
                if (bits) {
                    short vals[8];
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(vals), resp);
                    for (int k = 0; k < 8; ++k)
                        if (bits & (1 << k)) emit(lx + 2 * k, static_cast<int>(vals[k]));
                }
            }
            for (; lx < lxEnd; lx += 2) {
                const int gx = static_cast<int>(up[lx - 1]) + 2 * row[lx - 1] + down[lx - 1]
                             - static_cast<int>(up[lx + 1]) - 2 * row[lx + 1] - down[lx + 1];
                const int gy = static_cast<int>(down[lx - 1]) + 2 * down[lx] + down[lx + 1]
                             - static_cast<int>(up[lx - 1]) - 2 * up[lx] - up[lx + 1];
                const int resp = std::abs(gx) + std::abs(gy);
                if (resp < threshold) continue;
                emit(lx, resp);
            }
        }
    });
    std::vector<Seed> seeds;
    seeds.reserve(4096);
    for (const ScanChunk& c : chunks)
        seeds.insert(seeds.end(), c.seeds.begin(), c.seeds.end());
    auto seedLess = [](const Seed& a, const Seed& b) {
        if (a.resp != b.resp) return a.resp > b.resp;
        if (a.x != b.x) return a.x < b.x;
        return a.y < b.y;
    };
    // 每个 tile 最终只留 kMaxFeaturesPerTile 个「通过边界检查」的点，所以每个 tile 只需保留按全序
    // 前 kMaxFeaturesPerTile 个合格点——其余点无论排第几都进不了输出。按此剪枝后再全局排序，
    // 与「排全部种子再线性扫」逐位一致，但排序规模从十几万降到 tile 数 × 配额。
    const int tileCount = tileCols_ * tileRows_;
    std::vector<int> tileStart(static_cast<size_t>(tileCount) + 1, 0);
    for (const Seed& s : seeds) ++tileStart[static_cast<size_t>(s.tile) + 1];
    for (int t = 0; t < tileCount; ++t)
        tileStart[static_cast<size_t>(t) + 1] += tileStart[static_cast<size_t>(t)];
    std::vector<int> byTile(static_cast<size_t>(tileStart[static_cast<size_t>(tileCount)]));
    {
        std::vector<int> cursor(tileStart.begin(), tileStart.end() - 1);
        for (size_t i = 0; i < seeds.size(); ++i)
            byTile[static_cast<size_t>(cursor[static_cast<size_t>(seeds[i].tile)]++)] =
                static_cast<int>(i);
    }
    auto seedIndexLess = [&](int a, int b) { return seedLess(seeds[static_cast<size_t>(a)],
                                                              seeds[static_cast<size_t>(b)]); };
    parallelFor(tileCount, [&](int t) {
        const int b = tileStart[static_cast<size_t>(t)];
        const int e = tileStart[static_cast<size_t>(t) + 1];
        const int k = std::min(e - b, kMaxFeaturesPerTile);
        if (k > 1)
            std::partial_sort(byTile.begin() + b, byTile.begin() + b + k, byTile.begin() + e,
                              seedIndexLess);
    });
    std::vector<int> kept;
    kept.reserve(std::min<size_t>(seeds.size(),
                                 static_cast<size_t>(tileCount) * kMaxFeaturesPerTile));
    for (int t = 0; t < tileCount; ++t) {
        const int b = tileStart[static_cast<size_t>(t)];
        const int e = tileStart[static_cast<size_t>(t) + 1];
        const int k = std::min(e - b, kMaxFeaturesPerTile);
        kept.insert(kept.end(), byTile.begin() + b, byTile.begin() + b + k);
    }
    std::sort(kept.begin(), kept.end(), seedIndexLess);
    std::vector<int> perTile(static_cast<size_t>(tileCount), 0);
    const std::array<BriefPair, 256>& bp = briefPairs();
    int n = 0;
    std::vector<int> chosen;
    chosen.reserve(static_cast<size_t>(maxOut));
    for (size_t ki = 0; ki < kept.size(); ++ki) {
        const Seed& s = seeds[static_cast<size_t>(kept[ki])];
        if (n >= maxOut) break;
        if (perTile[static_cast<size_t>(s.tile)] >= kMaxFeaturesPerTile) continue;
        const Level& cur = levels[static_cast<size_t>(s.level)];
        if (s.lx - kDescRadius < 0 || s.ly - kDescRadius < 0 ||
            s.lx + kDescRadius >= cur.w || s.ly + kDescRadius >= cur.h) continue;
        ++perTile[static_cast<size_t>(s.tile)];
        Feature& f = out[n];
        f.x = s.x;
        f.y = s.y;
        f.resp = s.resp;
        f.tile = s.tile;
        chosen.push_back(kept[ki]);
        ++n;
    }
    // 入选顺序已在上面按原串行规则定死，这里只把 256 位描述子的计算分摊到多核
    parallelFor(n, [&](int i) {
        const Seed& s = seeds[static_cast<size_t>(chosen[static_cast<size_t>(i)])];
        const Level& cur = levels[static_cast<size_t>(s.level)];
        Feature& f = out[i];
        f.desc[0] = f.desc[1] = f.desc[2] = f.desc[3] = 0;
        for (int b = 0; b < 256; ++b) {
            const BriefPair& q = bp[static_cast<size_t>(b)];
            const uint8_t a = cur.lum[static_cast<size_t>(s.ly + q.ay) * cur.w + (s.lx + q.ax)];
            const uint8_t c = cur.lum[static_cast<size_t>(s.ly + q.by) * cur.w + (s.lx + q.bx)];
            if (a < c) f.desc[b / 64] |= (uint64_t(1) << (b % 64));
        }
    });
    return n;
}

// 双向 mutual 匹配 + Lowe ratio + 反向唯一性 + cross-axis 过滤
std::vector<ScrollStitcher::Observation> ScrollStitcher::mutualObservations(
    const Feature* ref, int nRef, const Feature* inc, int nInc) const {
    std::vector<Observation> out;
    if (nRef < 2 || nInc < 2) return out;
    // 256-bit 描述子的汉明距离，按 1/4 折算到 Rust 的 0..64 尺度。
    // 四个字一起算、每次比较只判一次 CPU 能力，避免逐字重复探测。
    // 注：参考实现的 AVX2 nibble 查表版在本机实测 21ms，比这里的 POPCNT 版（12.6ms）慢一倍，
    // 256 位描述子上 nibble 查表要额外做 store+横向求和，故不采用。
    const bool popcnt = cpuHasPopcnt();
    auto dist = [popcnt](const Feature& a, const Feature& b) -> float {
        int d = 0;
        if (popcnt) {
            d = static_cast<int>(__popcnt64(a.desc[0] ^ b.desc[0]) +
                                 __popcnt64(a.desc[1] ^ b.desc[1]) +
                                 __popcnt64(a.desc[2] ^ b.desc[2]) +
                                 __popcnt64(a.desc[3] ^ b.desc[3]));
        } else {
            for (int i = 0; i < 4; ++i)
                d += static_cast<int>(std::bitset<64>(a.desc[i] ^ b.desc[i]).count());
        }
        return static_cast<float>(d) * 0.25f;
    };
    struct FM { int idx; float d1, d2; };
    std::vector<FM> fwd(static_cast<size_t>(nRef), FM{-1, kInfDist, kInfDist});
    // 每个 ref 的最近二邻居互相独立：按 ref 分块并行，结果与串行逐位一致（对照 estimator.rs:139）
    parallelFor(nRef, [&](int i) {
        int b1 = -1, b2 = -1;
        float d1 = kInfDist, d2 = kInfDist;
        for (int j = 0; j < nInc; ++j) {
            const float d = dist(ref[i], inc[j]);
            if (d < d1) { d2 = d1; b2 = b1; d1 = d; b1 = j; }
            else if (d < d2) { d2 = d; b2 = j; }
        }
        if (b1 >= 0 && b2 >= 0 && d1 <= kMaxHammingF && d1 < kLoweRatio * d2)
            fwd[i] = FM{b1, d1, d2};
    });
    std::vector<float> bestD(nInc, kInfDist), secondD(nInc, kInfDist);
    for (int i = 0; i < nRef; ++i) {
        if (fwd[i].idx < 0) continue;
        const int j = fwd[i].idx;
        const float d = fwd[i].d1;
        if (d < bestD[j]) { secondD[j] = bestD[j]; bestD[j] = d; }
        else if (d < secondD[j]) { secondD[j] = d; }
    }
    for (int i = 0; i < nRef; ++i) {
        FM& m = fwd[i];
        if (m.idx < 0) continue;
        if (m.d1 != bestD[m.idx] || !(bestD[m.idx] < kLoweRatio * secondD[m.idx]))
            m.idx = -1;
    }
    for (int i = 0; i < nRef; ++i) {
        FM& m = fwd[i];
        if (m.idx < 0) continue;
        bool rejected = false;
        if (m.d1 > 0.0f) {
            for (int k = 0; k < nRef && !rejected; ++k) {
                if (k == i) continue;
                const float d = dist(ref[k], inc[m.idx]);
                if (!(m.d1 < kLoweRatio * d)) rejected = true;
            }
        }
        if (rejected) { m.idx = -1; continue; }
        const Feature& a = ref[i];
        const Feature& b = inc[m.idx];
        const int dx = b.x - a.x, dy = b.y - a.y;
        if (std::abs(dx) > kMaxCrossAxisDelta) { m.idx = -1; continue; }
        Observation o;
        o.distance = m.d1;
        o.refTile = a.tile;
        o.refX = a.x; o.refY = a.y;
        o.incX = b.x; o.incY = b.y;
        o.dx = dx; o.dy = dy;
        out.push_back(o);
    }
    return out;
}

std::vector<int> ScrollStitcher::candidateOffsets(const std::vector<Observation>& obs,
                                                  int maximumShift) const {
    std::vector<std::pair<int, float>> exact;
    for (const Observation& o : obs) {
        const int primary = o.dy;
        const int off = (std::abs(primary) < 2) ? 0 : primary;
        if (std::abs(off) > maximumShift) continue;
        const float weight = clampRange(1.0f - o.distance / kMaxHammingF, 0.05f, 1.0f);
        bool found = false;
        for (auto& e : exact) {
            if (e.first == off) { e.second += weight; found = true; break; }
        }
        if (!found) exact.push_back(std::make_pair(off, weight));
    }
    struct Mode { int off; float support; };
    std::vector<Mode> modes;
    modes.reserve(exact.size());
    for (const auto& e : exact) {
        float support = 0.0f;
        for (const auto& f : exact) {
            if (f.first >= e.first - kInlierTolerance && f.first <= e.first + kInlierTolerance)
                support += f.second;
        }
        modes.push_back(Mode{e.first, support});
    }
    std::sort(modes.begin(), modes.end(), [](const Mode& a, const Mode& b) {
        if (a.support != b.support) return a.support > b.support;
        if (std::abs(a.off) != std::abs(b.off)) return std::abs(a.off) < std::abs(b.off);
        return a.off < b.off;
    });
    std::vector<int> selected;
    selected.push_back(0);
    for (const Mode& m : modes) {
        if (static_cast<int>(selected.size()) >= kMaxCandidates) break;
        bool ok = true;
        for (int s : selected) {
            if (std::abs(s - m.off) <= kInlierTolerance) { ok = false; break; }
        }
        if (ok) selected.push_back(m.off);
    }
    return selected;
}

ScrollStitcher::Candidate ScrollStitcher::scoreCandidate(
    int offset, const std::vector<Observation>& obs,
    const SimMap& direct, const SimMap& zero, const SimMap& compensated) const {
    const int tiles = tileCols_ * tileRows_;
    std::vector<float> eligible(static_cast<size_t>(tiles), 0.0f);
    std::vector<float> inlier(static_cast<size_t>(tiles), 0.0f);
    int rawInliers = 0;
    for (const Observation& o : obs) {
        float dr = direct.atPoint(o.refX, o.refY);
        if (dr < 0.0f) dr = 0.5f;
        float di = direct.atPoint(o.incX, o.incY);
        if (di < 0.0f) di = dr;
        const float directSim = 0.5f * (dr + di);
        const float pairEvidence = (offset == 0) ? directSim : (1.0f - directSim);
        const float descQuality = clampRange(1.0f - o.distance / kMaxHammingF, 0.05f, 1.0f);
        const float weight = descQuality * (0.1f + 0.9f * pairEvidence);
        if (o.refTile >= 0 && o.refTile < tiles) eligible[o.refTile] += weight;
        if (std::abs(o.dy - offset) <= kInlierTolerance) {
            if (o.refTile >= 0 && o.refTile < tiles) inlier[o.refTile] += weight;
            ++rawInliers;
        }
    }
    float eligibleSupport = 0.0f, weightedSupport = 0.0f;
    int inlierTiles = 0;
    for (int t = 0; t < tiles; ++t) {
        eligibleSupport += std::min(1.0f, eligible[t]);
        weightedSupport += std::min(1.0f, inlier[t]);
        if (inlier[t] >= 0.05f) ++inlierTiles;
    }
    const float share = eligibleSupport > 0.0f ? clamp01(weightedSupport / eligibleSupport) : 0.0f;
    const float coverage = clamp01(static_cast<float>(inlierTiles) / 12.0f);

    // alignment_errors：按候选误差排序，仅保留累计权重 75% 的样本
    struct S { float candErr, zeroErr, weight; };
    std::vector<S> samples;
    samples.reserve(tiles);
    for (int t = 0; t < tiles; ++t) {
        const float ds = direct.atTile(t);
        const float zs = zero.atTile(t);
        const float cs = compensated.atTile(t);
        if (ds < 0.0f || zs < 0.0f || cs < 0.0f) continue;
        const float pairEvidence = (offset == 0) ? ds : (1.0f - ds);
        const float texture = std::max(direct.textureAt(t), compensated.textureAt(t));
        if (texture < 0.05f) continue;
        const float w = (0.1f + 0.9f * pairEvidence) * (0.1f + 0.9f * texture);
        samples.push_back(S{1.0f - cs, 1.0f - zs, w});
    }
    float zeroError = 1.0f, alignError = 1.0f;
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end(),
                  [](const S& a, const S& b) { return a.candErr < b.candErr; });
        float totalW = 0.0f;
        for (const S& s : samples) totalW += s.weight;
        const float retained = totalW * 0.75f;
        float used = 0.0f, ze = 0.0f, ce = 0.0f;
        for (const S& s : samples) {
            const float u = std::min(s.weight, std::max(0.0f, retained - used));
            if (u <= 0.0f) break;
            ce += s.candErr * u;
            ze += s.zeroErr * u;
            used += u;
        }
        if (used > 0.0f) { zeroError = ze / used; alignError = ce / used; }
    }
    const float residualGain = (offset == 0 || zeroError <= 1e-6f)
        ? 0.0f : clamp01((zeroError - alignError) / zeroError);

    Candidate c;
    c.offset = offset;
    c.weightedInlierShare = share;
    c.spatialCoverage = coverage;
    c.residualGain = residualGain;
    c.alignmentError = alignError;
    c.rawInliers = rawInliers;
    c.inlierTiles = inlierTiles;
    c.score = 0.6f * share + 0.25f * residualGain + 0.15f * coverage;
    return c;
}

// ==================== 像素注册通道 ====================
// 1:1 对照 snow-shot registration.rs / search.rs / full_overlap.rs。
// 与 ORB 特征通道平行：每帧都跑；Verified 直接采纳（不受 inliers/tiles 门槛约束），
// Ambiguous 整帧拒绝。核验用原生像素逐点绝对残差，不用降采样 SSIM。

void ScrollStitcher::buildRegView(const uint8_t* bgra, RegView& v) const {
    v.pixels = bgra;
    v.width = w_;
    v.height = h_;
    v.columns = std::min(kRegColumns, w_);
    v.samples.assign(static_cast<size_t>(h_) * v.columns * 3, 0);
    for (int y = 0; y < h_; ++y) {
        uint8_t* row = v.samples.data() + static_cast<size_t>(y) * v.columns * 3;
        for (int i = 0; i < v.columns; ++i) {
            const int x = ((2 * i + 1) * w_) / (2 * v.columns);
            const uint8_t* p = bgra + static_cast<size_t>(y) * rowBytes_ +
                               static_cast<size_t>(x) * 4;
            row[i * 3 + 0] = p[0];
            row[i * 3 + 1] = p[1];
            row[i * 3 + 2] = p[2];
        }
    }
}

void ScrollStitcher::regNative(const RegView& v, int y, int x, int16_t out[3]) const {
    const uint8_t* p = v.pixels + static_cast<size_t>(y) * rowBytes_ +
                       static_cast<size_t>(x) * 4;
    out[0] = p[0];
    out[1] = p[1];
    out[2] = p[2];
}

void ScrollStitcher::regSample(const RegView& v, int y, int idx, int16_t out[3]) const {
    const uint8_t* p = v.samples.data() +
                       (static_cast<size_t>(y) * v.columns + static_cast<size_t>(idx)) * 3;
    out[0] = p[0];
    out[1] = p[1];
    out[2] = p[2];
}

void ScrollStitcher::regSignal(const RegView& v, int y, int x, bool native, bool gradient,
                               int16_t out[3]) const {
    if (native) regNative(v, y, x, out);
    else regSample(v, y, x, out);
    if (!gradient) return;
    int16_t prev[3];
    if (native) regNative(v, y - 1, x, prev);
    else regSample(v, y - 1, x, prev);
    out[0] = static_cast<int16_t>(out[0] - prev[0]);
    out[1] = static_cast<int16_t>(out[1] - prev[1]);
    out[2] = static_cast<int16_t>(out[2] - prev[2]);
}

uint32_t ScrollStitcher::regDistance(const int16_t a[3], const int16_t b[3],
                                     const int16_t bias[3], bool gradient) {
    if (gradient || (bias[0] == 0 && bias[1] == 0 && bias[2] == 0)) {
        return static_cast<uint32_t>(std::abs(static_cast<int>(a[0]) - b[0]))
             + static_cast<uint32_t>(std::abs(static_cast<int>(a[1]) - b[1]))
             + static_cast<uint32_t>(std::abs(static_cast<int>(a[2]) - b[2]));
    }
    uint32_t sum = 0;
    for (int c = 0; c < 3; ++c) {
        int av = static_cast<int>(a[c]) + bias[c];
        av = av < 0 ? 0 : (av > 255 ? 255 : av);
        sum += static_cast<uint32_t>(std::abs(av - static_cast<int>(b[c])));
    }
    return sum;
}

// 行内小片段的轴向梯度哈希：没有角点的纯黑区域也能靠亮带提出候选位移。
uint64_t ScrollStitcher::regSignature(const RegView& v, int y, int colBegin, int colEnd) const {
    uint64_t signature = 0;
    for (int x = colBegin; x < colEnd; x += 2) {
        int16_t base[3];
        regSample(v, y, x, base);
        for (int dy = 1; dy <= 5; dy += 2) {
            int16_t next[3];
            regSample(v, y + dy, x, next);
            for (int c = 0; c < 3; ++c) {
                const int grad = static_cast<int>(next[c]) - static_cast<int>(base[c]);
                signature = signature * 16777619ull ^
                            static_cast<uint64_t>(static_cast<int64_t>(grad));
            }
        }
    }
    return signature;
}

std::vector<int> ScrollStitcher::regPixelProposals(const RegView& a, const RegView& b,
                                                   int limit) const {
    std::vector<int> out;
    if (limit <= 0 || b.height <= 5) return out;
    std::vector<float> votes(static_cast<size_t>(2 * limit + 1), 0.0f);
    const int lanes = std::min(kRegLanes, a.columns);
    const int rows = b.height - 5;
    const int voteStride = std::max(1, rows / 32);
    std::vector<uint64_t> signatures(static_cast<size_t>(rows), 0);
    for (int lane = 0; lane < lanes; ++lane) {
        const int colBegin = lane * a.columns / lanes;
        const int colEnd = (lane + 1) * a.columns / lanes;
        for (int y = 0; y < rows; ++y)
            signatures[static_cast<size_t>(y)] = regSignature(a, y, colBegin, colEnd);
        for (int y = 0; y < rows; y += voteStride) {
            const uint64_t signature = regSignature(b, y, colBegin, colEnd);
            if (signature == 0) continue;
            const int start = std::max(0, y - limit);
            const int end = std::min(rows, y + limit + 1);
            int n = 0;
            for (int r = start; r < end; ++r)
                if (signatures[static_cast<size_t>(r)] == signature) ++n;
            if (n == 0) continue;
            const float share = 1.0f / static_cast<float>(n);
            for (int r = start; r < end; ++r) {
                if (signatures[static_cast<size_t>(r)] != signature) continue;
                const int index = y + limit - r;
                votes[static_cast<size_t>(index)] += share;
            }
        }
    }
    std::vector<int> order;
    for (int i = 0; i <= 2 * limit; ++i) if (votes[static_cast<size_t>(i)] > 0.0f) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](int x, int y) {
        const float vx = votes[static_cast<size_t>(x)];
        const float vy = votes[static_cast<size_t>(y)];
        if (vx != vy) return vx > vy;
        return x < y;
    });
    const int take = std::min(static_cast<int>(order.size()), kMaxCandidates);
    for (int i = 0; i < take; ++i) out.push_back(order[static_cast<size_t>(i)] - limit);
    return out;
}

// 拟合常数曝光偏差：合成参考帧与真实帧之间可能存在整体亮度差。
void ScrollStitcher::regExposure(const RegView& a, const RegView& b, int d,
                                 int16_t bias[3]) const {
    bias[0] = bias[1] = bias[2] = 0;
    const int start = d > 0 ? d : 0;
    const int end = b.height - (d < 0 ? -d : 0);
    const int length = end - start;
    if (length <= 0 || b.columns <= 0) return;
    std::vector<uint16_t> counts(3 * 511, 0);
    const int step = std::max(1, length / 32);
    for (int y = start; y < end; y += step) {
        for (int x = 0; x < b.columns; x += 4) {
            int16_t ra[3], ib[3];
            regSample(a, y - d, x, ra);
            regSample(b, y, x, ib);
            for (int c = 0; c < 3; ++c) {
                if (ra[c] != ib[c] || (ra[c] != 0 && ra[c] != 255))
                    ++counts[static_cast<size_t>(c) * 511 + static_cast<size_t>(255 + ib[c] - ra[c])];
            }
        }
    }
    for (int c = 0; c < 3; ++c) {
        int mode = 255;
        for (int i = 0; i < 511; ++i) {
            const uint16_t count = counts[static_cast<size_t>(c) * 511 + static_cast<size_t>(i)];
            const uint16_t best = counts[static_cast<size_t>(c) * 511 + static_cast<size_t>(mode)];
            if (count > best || (count == best && std::abs(i - 255) < std::abs(mode - 255)))
                mode = i;
        }
        bias[c] = static_cast<int16_t>(mode - 255);
    }
}

ScrollStitcher::RegFit ScrollStitcher::regFit(const RegView& ref, const RegView& raw,
                                              const RegView& inc, int d,
                                              const int16_t bias[3], bool gradient,
                                              bool native) const {
    RegFit fit;
    const int height = inc.height;
    const int width = inc.width;
    const int count = native ? std::min(width, kRegVerifyColumns) : inc.columns;
    const int stride = native ? (height + kRegVerifyRows - 1) / kRegVerifyRows
                              : std::max(1, height / 256);
    const int gridRows = std::max(1, (height + stride - 1) / stride);
    fit.overlap.rows.assign(static_cast<size_t>(gridRows), {});
    if (count <= 0) return fit;

    // 核验网格的横向抽样相位逐行变化：与固定提案网格对齐的周期图案也必须解释这些原生像素。
    auto verificationColumn = [](int y, int x, int width) {
        if (width <= kRegVerifyColumns) return x;
        const uint32_t phase = ((static_cast<uint32_t>(y) * 0x9e3779b9u) ^
                                (static_cast<uint32_t>(x) * 0x85ebca6bu)) >> 24;
        const uint64_t position = (256ull * static_cast<uint64_t>(x) + phase) *
                                  static_cast<uint64_t>(width);
        return static_cast<int>(position / (256ull * kRegVerifyColumns));
    };

    const int overlapStart = d > 0 ? d : 0;
    const int overlapEnd = height - (d < 0 ? -d : 0);
    const int overlapLength = overlapEnd - overlapStart;
    if (overlapLength <= 0) return fit;

    uint64_t stripe[kRegLanes] = {};
    uint64_t bandGain[kRegLanes] = {};
    int64_t gain[kRegLanes * kRegLanes] = {};
    int64_t crossGain[kRegLanes * kRegLanes] = {};
    uint64_t occupied = 0;
    uint64_t absolute = 0;
    uint64_t worstRow = 0;
    uint64_t observedError = 0;
    uint64_t samples = 0;

    const int firstRow = overlapStart / stride;
    const int lastRow = std::min(gridRows, (overlapEnd + stride - 1) / stride);
    for (int row = firstRow; row < lastRow; ++row) {
        const int start = row * stride;
        int y = start;
        if (native) {
            const int span = std::min(stride, height - start);
            if (span <= 0) continue;
            const int phase = static_cast<int>(
                ((static_cast<uint32_t>(row) * 0x9e3779b9u) >> 16) %
                static_cast<uint32_t>(span));
            y = start + phase;
        }
        if (y < overlapStart || y >= overlapEnd) continue;
        const int r = y - d;
        if (gradient && (y == 0 || r == 0)) continue;
        const int band = (y - overlapStart) * kRegLanes / overlapLength;
        uint64_t rowError = 0;
        for (int lane = 0; lane < kRegLanes; ++lane) {
            const int xs0 = lane * count / kRegLanes;
            const int xs1 = (lane + 1) * count / kRegLanes;
            int tile = (y * kRegLanes / height) * kRegLanes + lane;
            if (tile < 0 || tile >= kRegLanes * kRegLanes) tile = 0;
            uint32_t aligned = 0;
            uint32_t targetChange = 0;
            uint32_t sourceChange = 0;
            int16_t last[3] = {0, 0, 0};
            bool hasLast = false;
            for (int x = xs0; x < xs1; ++x) {
                const int xx = native ? verificationColumn(y, x, width) : x;
                int16_t next[3], movedRef[3], stationaryRef[3];
                int16_t rawTarget[3], rawSource[3], incSource[3];
                regSignal(inc, y, xx, native, gradient, next);
                regSignal(ref, r, xx, native, gradient, movedRef);
                regSignal(ref, y, xx, native, gradient, stationaryRef);
                const uint32_t moved = regDistance(movedRef, next, bias, gradient);
                const uint32_t stationary = regDistance(stationaryRef, next, bias, gradient);
                const int64_t advantage = static_cast<int64_t>(stationary) - moved;
                gain[tile] += advantage;
                if (hasLast && (last[0] != next[0] || last[1] != next[1] || last[2] != next[2]))
                    crossGain[tile] += advantage;
                last[0] = next[0];
                last[1] = next[1];
                last[2] = next[2];
                hasLast = true;
                aligned += moved;
                regSignal(raw, y, xx, native, gradient, rawTarget);
                targetChange += regDistance(rawTarget, next, bias, gradient);
                regSignal(raw, r, xx, native, gradient, rawSource);
                regSignal(inc, r, xx, native, gradient, incSource);
                sourceChange += regDistance(rawSource, incSource, bias, gradient);
            }
            const uint32_t change = std::min(sourceChange, targetChange);
            fit.overlap.rows[static_cast<size_t>(row)][static_cast<size_t>(lane)] =
                RegResidual{aligned, change};
            rowError += aligned;
            if (change != 0) {
                samples += static_cast<uint64_t>(xs1 - xs0);
                observedError += aligned;
                const uint64_t loss = std::min(aligned, change);
                stripe[band] += loss;
                bandGain[band] += static_cast<uint64_t>(change) - loss;
                if (aligned < change) occupied |= (uint64_t(1) << tile);
            }
        }
        absolute += rowError;
        if (rowError > worstRow) worstRow = rowError;
    }

    uint64_t residual = 0;
    uint64_t explained = 0;
    uint64_t maxStripe = 0;
    for (int i = 0; i < kRegLanes; ++i) {
        residual += stripe[i];
        explained += bandGain[i];
        maxStripe = std::max(maxStripe, stripe[i]);
    }
    const uint64_t budget = residual + explained;
    fit.overlap.loss = budget == 0
        ? 1.0f : static_cast<float>(residual) / static_cast<float>(budget);
    fit.overlap.lowerLoss = static_cast<float>(residual - maxStripe) /
                            static_cast<float>(std::max<uint64_t>(budget, 1));
    fit.overlap.absolute = absolute;
    fit.overlap.worstRow = worstRow;
    const uint64_t minimumBandGain =
        std::max<uint64_t>((explained + 4 * kRegLanes - 1) / (4 * kRegLanes), 1);
    for (int i = 0; i < kRegLanes; ++i)
        if (bandGain[i] >= minimumBandGain) ++fit.supportedBands;
    fit.error = samples == 0
        ? 1.0f
        : static_cast<float>(observedError) / (765.0f * static_cast<float>(samples));
    int64_t gainSign = 0;
    int64_t crossSign = 0;
    for (int i = 0; i < kRegLanes * kRegLanes; ++i) {
        gainSign += (gain[i] > 0) - (gain[i] < 0);
        crossSign += (crossGain[i] > 0) - (crossGain[i] < 0);
    }
    fit.dominant = gainSign > 0 && crossSign >= 0;
    int blocks = 0;
    for (uint64_t bits = occupied; bits != 0; bits &= (bits - 1)) ++blocks;
    fit.blocks = blocks;
    return fit;
}

// 原生像素全重叠残差（full_overlap.rs）：短交集落进重绘区时用它裁决。
ScrollStitcher::RegOverlap ScrollStitcher::regFullOverlap(const RegView& ref, const RegView& raw,
                                                          const RegView& inc, int d,
                                                          const int16_t bias[3]) const {
    RegOverlap out;
    const int height = inc.height;
    out.rows.assign(static_cast<size_t>(height), {});
    const int overlapStart = d > 0 ? d : 0;
    const int overlapEnd = height - (d < 0 ? -d : 0);
    const int overlapLength = overlapEnd - overlapStart;
    if (overlapLength <= 0 || inc.width <= 0) return out;
    // change 行覆盖整帧：偏移 d 下会取到 r = y-d < overlapStart 的行（对照 full_overlap.rs）。
    std::vector<std::array<uint32_t, kRegLanes>> changeRows(static_cast<size_t>(height));
    for (int y = 0; y < height; ++y) {
        for (int lane = 0; lane < kRegLanes; ++lane) {
            const int x0 = lane * inc.width / kRegLanes;
            const int x1 = (lane + 1) * inc.width / kRegLanes;
            uint32_t sum = 0;
            for (int x = x0; x < x1; ++x) {
                int16_t a[3], b[3];
                regNative(raw, y, x, a);
                regNative(inc, y, x, b);
                sum += regDistance(a, b, bias, false);
            }
            changeRows[static_cast<size_t>(y)][static_cast<size_t>(lane)] = sum;
        }
    }
    uint32_t stripe[kRegLanes] = {};
    uint64_t budget = 0;
    uint64_t absolute = 0;
    uint64_t worstRow = 0;
    for (int y = overlapStart; y < overlapEnd; ++y) {
        const int r = y - d;
        const int band = (y - overlapStart) * kRegLanes / overlapLength;
        uint64_t rowError = 0;
        for (int lane = 0; lane < kRegLanes; ++lane) {
            const int x0 = lane * inc.width / kRegLanes;
            const int x1 = (lane + 1) * inc.width / kRegLanes;
            uint32_t aligned = 0;
            for (int x = x0; x < x1; ++x) {
                int16_t a[3], b[3];
                regNative(ref, r, x, a);
                regNative(inc, y, x, b);
                aligned += regDistance(a, b, bias, false);
            }
            const uint32_t change = std::min(changeRows[static_cast<size_t>(y)][static_cast<size_t>(lane)],
                                             changeRows[static_cast<size_t>(r)][static_cast<size_t>(lane)]);
            out.rows[static_cast<size_t>(y)][static_cast<size_t>(lane)] =
                RegResidual{aligned, change};
            stripe[band] += std::min(aligned, change);
            budget += change;
            rowError += aligned;
        }
        absolute += rowError;
        if (rowError > worstRow) worstRow = rowError;
    }
    uint64_t residual = 0;
    uint64_t maxStripe = 0;
    for (int i = 0; i < kRegLanes; ++i) {
        residual += stripe[i];
        maxStripe = std::max(maxStripe, static_cast<uint64_t>(stripe[i]));
    }
    out.loss = budget == 0 ? 1.0f : static_cast<float>(residual) / static_cast<float>(budget);
    out.lowerLoss = static_cast<float>(residual - maxStripe) /
                    static_cast<float>(std::max<uint64_t>(budget, 1));
    out.absolute = absolute;
    out.worstRow = worstRow;
    return out;
}

bool ScrollStitcher::regRepeatsAt(const RegView& v, int shift) const {
    if (shift <= 0 || shift > v.height / 2) return false;
    const int rows = v.height - shift;
    for (int y = 0; y < rows; ++y) {
        if (std::memcmp(v.samples.data() + static_cast<size_t>(y) * v.columns * 3,
                        v.samples.data() + static_cast<size_t>(y + shift) * v.columns * 3,
                        static_cast<size_t>(v.columns) * 3) != 0)
            return false;
    }
    for (int y = 0; y < rows; ++y) {
        const uint8_t* a = v.pixels + static_cast<size_t>(y) * rowBytes_;
        const uint8_t* b = v.pixels + static_cast<size_t>(y + shift) * rowBytes_;
        if (!visibleRowEqual(a, b, w_)) return false;
    }
    return true;
}

std::vector<int> ScrollStitcher::regCandidateShifts(const std::vector<int>& pixels,
                                                    const std::vector<int>& features,
                                                    int limit) const {
    std::vector<int> offsets = pixels;
    for (int d : features) {
        if (d == 0) continue;
        const int lo = std::max(d - kInlierTolerance, -limit);
        const int hi = std::min(d + kInlierTolerance, limit);
        for (int value = lo; value <= hi; ++value) offsets.push_back(value);
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    offsets.erase(std::remove(offsets.begin(), offsets.end(), 0), offsets.end());
    return offsets;
}

float ScrollStitcher::RegOverlap::preference(const RegOverlap& other) const {
    uint64_t better = 0;
    uint64_t worse = 0;
    const size_t n = std::min(rows.size(), other.rows.size());
    for (size_t i = 0; i < n; ++i) {
        for (int lane = 0; lane < kRegLanes; ++lane) {
            const RegResidual& a = rows[i][static_cast<size_t>(lane)];
            const RegResidual& b = other.rows[i][static_cast<size_t>(lane)];
            const uint32_t change = std::min(a.change, b.change);
            better += std::min(change, b.aligned > a.aligned ? b.aligned - a.aligned : 0u);
            worse += std::min(change, a.aligned > b.aligned ? a.aligned - b.aligned : 0u);
        }
    }
    if (better == worse) return 0.0f;
    return static_cast<float>(static_cast<double>(better) - static_cast<double>(worse)) /
           static_cast<float>(std::max(better, worse));
}

float ScrollStitcher::RegOverlap::separatePreference(const RegOverlap& other) const {
    if (other.lowerLoss > loss) return 1.0f - loss / other.lowerLoss;
    if (lowerLoss > other.loss) return other.loss / lowerLoss - 1.0f;
    if (absolute == 0 && other.absolute > other.worstRow) return 1.0f;
    if (other.absolute == 0 && absolute > worstRow) return -1.0f;
    return 0.0f;
}

float ScrollStitcher::RegOverlap::compare(const RegOverlap& other, float threshold) const {
    const float margin = preference(other);
    if (std::abs(margin) >= threshold) return margin;
    return separatePreference(other);
}

float ScrollStitcher::regCompare(RegOffsetFit& a, RegOffsetFit& b, const RegView& ref,
                                 const RegView& raw, const RegView& inc, float threshold) const {
    const float absolute = a.proposal.overlap.separatePreference(b.proposal.overlap);
    if (std::abs(absolute) >= threshold) return absolute;
    if (!a.gradientReady) {
        a.gradient = regFit(ref, raw, inc, a.offset, a.bias, true, false);
        a.gradientReady = true;
    }
    if (!b.gradientReady) {
        b.gradient = regFit(ref, raw, inc, b.offset, b.bias, true, false);
        b.gradientReady = true;
    }
    if (a.gradient.blocks >= kMinInlierTiles && b.gradient.blocks >= kMinInlierTiles) {
        const float gradient = a.gradient.overlap.separatePreference(b.gradient.overlap);
        if (std::abs(gradient) >= threshold) return gradient;
    }
    const float shared = a.proposal.overlap.preference(b.proposal.overlap);
    if (std::abs(shared) >= threshold) return shared;
    if (!a.fullReady) {
        a.full = regFullOverlap(ref, raw, inc, a.offset, a.bias);
        a.fullReady = true;
        ++regFullComparisons_;
    }
    if (!b.fullReady) {
        b.full = regFullOverlap(ref, raw, inc, b.offset, b.bias);
        b.fullReady = true;
        ++regFullComparisons_;
    }
    const float native = a.full.compare(b.full, threshold);
    if (std::abs(native) >= threshold) return native;
    return a.gradient.overlap.preference(b.gradient.overlap);
}

ScrollStitcher::RegResult ScrollStitcher::regRegister(const RegView& ref, const RegView& raw,
                                                      const RegView& inc,
                                                      const std::vector<int>& features,
                                                      int limit, float threshold,
                                                      std::vector<int>* outTested) {
    RegResult result;
    const std::vector<int> pixelOffsets = regPixelProposals(ref, inc, limit);
    const std::vector<int> active = regCandidateShifts(pixelOffsets, features, limit);
    if (outTested) *outTested = active;
    if (active.empty()) return result;

    std::vector<RegOffsetFit> fits;
    fits.reserve(active.size());
    // 每个候选位移的曝光拟合 + 提案残差互相独立：按候选并行，再按原顺序收集（对照 estimator.rs:1382）
    {
        std::vector<RegOffsetFit> computed(active.size());
        std::vector<char> keep(active.size(), 0);
        parallelFor(static_cast<int>(active.size()), [&](int i) {
            const int d = active[static_cast<size_t>(i)];
            RegOffsetFit fit;
            fit.offset = d;
            regExposure(ref, inc, d, fit.bias);
            fit.proposal = regFit(ref, raw, inc, d, fit.bias, false, false);
            if (fit.proposal.blocks < kMinInlierTiles ||
                1.0f - fit.proposal.overlap.loss < kMinResidualGain) return;
            computed[static_cast<size_t>(i)] = std::move(fit);
            keep[static_cast<size_t>(i)] = 1;
        });
        for (size_t i = 0; i < active.size(); ++i)
            if (keep[i]) fits.push_back(std::move(computed[i]));
    }
    bool anyEligible = false;
    for (const RegOffsetFit& fit : fits) {
        if (1.0f - fit.proposal.overlap.loss >= threshold) { anyEligible = true; break; }
    }
    if (!anyEligible) return result;

    std::sort(fits.begin(), fits.end(), [](const RegOffsetFit& a, const RegOffsetFit& b) {
        if (a.proposal.overlap.loss != b.proposal.overlap.loss)
            return a.proposal.overlap.loss < b.proposal.overlap.loss;
        return a.offset < b.offset;
    });
    size_t bestIndex = 0;
    for (size_t i = 1; i < fits.size(); ++i) {
        if (1.0f - fits[i].proposal.overlap.loss < threshold) continue;
        if (regCompare(fits[i], fits[bestIndex], ref, raw, inc, threshold) >= threshold)
            bestIndex = i;
    }
    RegOffsetFit& best = fits[bestIndex];
    if (!best.gradientReady) {
        best.gradient = regFit(ref, raw, inc, best.offset, best.bias, true, false);
        best.gradientReady = true;
    }
    if (!best.proposal.dominant && !best.gradient.dominant) return result;

    float confidence = 1.0f - best.proposal.overlap.loss;

    // 先用更宽的独立网格核验选中的位移：核验通过就直接采纳。
    // 只有核验不通过时，才去判断"是不是两个位置证据打平"（此时才该宁可不拼）。
    if (!best.verifyReady) {
        const RegFit verifyFit = regFit(ref, raw, inc, best.offset, best.bias, false, true);
        const float verifyConfidence = 1.0f - verifyFit.overlap.loss;
        bool ok = verifyFit.blocks >= kMinInlierTiles &&
                  verifyFit.supportedBands >= kRegMinBands &&
                  verifyConfidence >= threshold;
        if (ok && !verifyFit.dominant) {
            const RegFit gradientFit = regFit(ref, raw, inc, best.offset, best.bias, true, true);
            ok = gradientFit.dominant;
        }
        best.verified = ok;
        best.verifyConfidence = verifyConfidence;
        best.verifyError = verifyFit.error;
        best.verifyBlocks = verifyFit.blocks;
        best.verifyReady = true;
    }
    if (best.verified) {
        result.state = RegState::Verified;
        result.offset = best.offset;
        result.confidence = std::min(confidence, best.verifyConfidence);
        result.error = best.verifyError;
        result.blocks = best.verifyBlocks;
        return result;
    }

    std::vector<int> ambiguous;
    std::map<int, bool> repeats;
    for (size_t i = 0; i < fits.size(); ++i) {
        if (i == bestIndex) continue;
        RegOffsetFit& other = fits[i];
        const int delta = std::abs(best.offset - other.offset);
        // 同一个运动的相邻精修值（≤4px）不是"另一个位置"，交给 ±2 精修去裁决。
        if (delta <= 2 * kInlierTolerance) continue;
        auto cached = repeats.find(delta);
        if (cached == repeats.end()) {
            const bool repeat = regRepeatsAt(ref, delta) || regRepeatsAt(inc, delta);
            cached = repeats.emplace(delta, repeat).first;
        }
        if (cached->second) {
            ambiguous.push_back(other.offset);
        } else if (1.0f - other.proposal.overlap.loss >= threshold) {
            const float separation = regCompare(best, other, ref, raw, inc, threshold);
            confidence = std::min(confidence, std::max(0.0f, separation));
            if (std::abs(separation) < threshold) ambiguous.push_back(other.offset);
        }
    }
    if (!ambiguous.empty()) {
        ambiguous.push_back(best.offset);
        result.state = RegState::Ambiguous;
        result.aliases = ambiguous;
        return result;
    }
    return result;
}

// 像素级 ±2 精修：特征通道给的位移只到"众数"，这里用原生像素把它对齐到 ±1 像素。
int ScrollStitcher::refineMotionOffset(const uint8_t* reference, const uint8_t* incoming,
                                      int strongest, int maximumShift,
                                      const std::vector<Observation>& obs,
                                      float* precisionError) const {
    constexpr int kRadius = 4;
    constexpr int kOffsets = 2 * kInlierTolerance + 1;
    *precisionError = 1.0f;
    std::vector<int> offsets;
    for (int o = strongest - kInlierTolerance; o <= strongest + kInlierTolerance; ++o)
        if (std::abs(o) <= maximumShift) offsets.push_back(o);
    if (offsets.empty()) return strongest;

    std::vector<const Observation*> inliers;
    for (const Observation& o : obs)
        if (std::abs(o.dy - strongest) <= kInlierTolerance) inliers.push_back(&o);
    if (inliers.empty()) return strongest;
    std::sort(inliers.begin(), inliers.end(),
              [](const Observation* a, const Observation* b) {
                  if (a->refTile != b->refTile) return a->refTile < b->refTile;
                  return a->distance < b->distance;
              });

    auto lumaAt = [&](const uint8_t* frame, int x, int y) {
        return static_cast<int>(lumaOf(frame + static_cast<size_t>(y) * rowBytes_ +
                                       static_cast<size_t>(x) * 4));
    };
    auto lumaGradient = [&](const uint8_t* frame, int x, int y) {
        return std::abs(lumaAt(frame, x + 1, y) - lumaAt(frame, x - 1, y)) +
               std::abs(lumaAt(frame, x, y + 1) - lumaAt(frame, x, y - 1));
    };

    const int border = kRadius + 1;
    std::vector<std::array<double, kOffsets>> tileErrors;
    for (size_t i = 0; i < inliers.size();) {
        size_t j = i;
        while (j < inliers.size() && inliers[j]->refTile == inliers[i]->refTile) ++j;
        uint64_t sums[kOffsets] = {};
        uint32_t samples = 0;
        int used = 0;
        for (size_t k = i; k < j && used < 2; ++k, ++used) {
            const int x = inliers[k]->incX;
            const int y = inliers[k]->incY;
            if (x < border || y < border || x >= w_ - border || y >= h_ - border) continue;
            if (y - offsets.back() < border || y - offsets.front() >= h_ - border) continue;
            for (int dy = -kRadius; dy <= kRadius; dy += 2) {
                for (int dx = -kRadius; dx <= kRadius; dx += 2) {
                    const int px = x + dx;
                    const int py = y + dy;
                    const int incomingGradient = lumaGradient(incoming, px, py);
                    if (incomingGradient < 16) continue;
                    const int incomingValue = lumaAt(incoming, px, py);
                    for (int oi = 0; oi < static_cast<int>(offsets.size()); ++oi) {
                        const int ry = py - offsets[static_cast<size_t>(oi)];
                        const int value = lumaAt(reference, px, ry);
                        const int gradient = lumaGradient(reference, px, ry);
                        const int error = std::min(255, std::abs(value - incomingValue) +
                                                        std::abs(gradient - incomingGradient) / 2);
                        sums[oi] += static_cast<uint64_t>(error);
                    }
                    ++samples;
                }
            }
        }
        if (samples >= 4) {
            std::array<double, kOffsets> errors{};
            for (int oi = 0; oi < kOffsets; ++oi)
                errors[static_cast<size_t>(oi)] = static_cast<double>(sums[oi]) /
                    (static_cast<double>(samples) * 255.0);
            tileErrors.push_back(errors);
        }
        i = j;
    }
    if (static_cast<int>(tileErrors.size()) < kMinInlierTiles) return strongest;

    const size_t retained = (tileErrors.size() * 3 + 3) / 4;
    int chosen = strongest;
    double chosenError = 0.0;
    for (int oi = 0; oi < static_cast<int>(offsets.size()); ++oi) {
        std::vector<double> errors;
        errors.reserve(tileErrors.size());
        for (const auto& row : tileErrors) errors.push_back(row[static_cast<size_t>(oi)]);
        std::sort(errors.begin(), errors.end());
        double sum = 0.0;
        for (size_t k = 0; k < retained; ++k) sum += errors[k];
        const double error = sum / static_cast<double>(retained);
        const int offset = offsets[static_cast<size_t>(oi)];
        if (oi == 0 || error < chosenError ||
            (error == chosenError &&
             std::abs(offset - strongest) < std::abs(chosen - strongest))) {
            chosen = offset;
            chosenError = error;
        }
    }
    *precisionError = static_cast<float>(chosenError);
    return chosen;
}

ScrollStitcher::Estimate ScrollStitcher::estimateMotion(const uint8_t* reference,
                                                        const uint8_t* previousRaw,
                                                        const uint8_t* incoming) {
    Estimate est;
    if (identicalInterior(reference, incoming)) {
        est.outcome = Outcome::NoMotion;
        est.confidence = 1.0f;
        est.directSimilarity = 1.0f;
        sceneCutStreak_ = 0;
        return est;
    }
    const int baseMaxShift = baseMaxMotionShift(h_);
    const int maximumShift = extendedMaxMotionShift(h_);
    const float regThresh = std::max(kMinConfidence, kMinResidualGain);

    // —— 快路径：先跑轻量 64 列像素注册通道（无需先提 2500 个 ORB 特征 + 暴力匹配）——
    // 常规滚动帧直接 Verified 返回，单帧耗时由 ~30ms 降至 ~5~8ms，大幅提升手动快滚吞吐；
    // 若遇重复条纹/低纹理/大面积动画未能独自 Verified，再走完整 ORB 特征通道 + 联合注册。
    RegView refView, rawView, incView;
    buildRegView(reference, refView);
    buildRegView(previousRaw, rawView);
    buildRegView(incoming, incView);
    regFullComparisons_ = 0;
    const std::vector<int> emptyFeats;
    std::vector<int> fastTested;
    RegResult reg = regRegister(refView, rawView, incView, emptyFeats, maximumShift, regThresh, &fastTested);
    if (reg.state == RegState::Verified &&
        (std::abs(reg.offset) <= baseMaxShift || reg.confidence >= kExtendedMotionConfidence)) {
        est.outcome = Outcome::Motion;
        est.offset = reg.offset;
        est.confidence = reg.confidence;
        sceneCutStreak_ = 0;
        return est;
    }

    GrayDown grays[3];
    const uint8_t* graySrc[3] = {reference, incoming, previousRaw};
    parallelFor(3, [&](int i) { grays[i] = makeGrayDown(graySrc[i], w_, h_); });
    const GrayDown& refG = grays[0];
    const GrayDown& incG = grays[1];
    const GrayDown& prevG = grays[2];
    const SimMap direct = buildSimMap(prevG, incG, 0);
    est.directSimilarity = direct.mean();
    const SimMap zero = visiblePixelsEqual(reference, previousRaw)
        ? direct : buildSimMap(refG, incG, 0);

    if (!refFeaturesValid_) {
        featA_.resize(kMaxFeatures);
        const int nRef = extractFeatures(reference, featA_.data(), kMaxFeatures);
        featA_.resize(nRef);
        cachedRefFeatures_ = featA_;
        refFeaturesValid_ = true;
    }
    featB_.resize(kMaxFeatures);
    const int nInc = extractFeatures(incoming, featB_.data(), kMaxFeatures);
    featB_.resize(nInc);
    obsScratch_ = mutualObservations(cachedRefFeatures_.data(),
                                     static_cast<int>(cachedRefFeatures_.size()),
                                     featB_.data(), nInc);

    const std::vector<int> candidates = candidateOffsets(obsScratch_, maximumShift);
    bool hasNewCandidate = false;
    for (int off : candidates) {
        if (off != 0 && std::find(fastTested.begin(), fastTested.end(), off) == fastTested.end()) {
            hasNewCandidate = true;
            break;
        }
    }
    if (hasNewCandidate) {
        reg = regRegister(refView, rawView, incView, candidates, maximumShift, regThresh);
    }
    // 注册通道判"两处证据打平"时不整帧否决：那会让参考帧停摆、累积位移越过
    // kMaxMotionRatio 之后再也接不回来（这正是"滚快就永久拼不上"的成因）。
    // 打平交给特征通道的 margin/置信度门槛去裁，它本来就会拒绝证据不足的位移。
    if (obsScratch_.empty() && reg.state == RegState::Unavailable) {
        est.outcome = Outcome::Indeterminate;
        sceneCutStreak_ = (est.directSimilarity < 0.5f) ? (sceneCutStreak_ + 1) : 0;
        return est;
    }
    if (reg.state == RegState::Verified &&
        (std::abs(reg.offset) <= baseMaxShift || reg.confidence >= kExtendedMotionConfidence)) {
        // 注册通道核验通过：直接采纳，不受 raw_inliers / inlier_tiles 门槛约束。
        est.outcome = Outcome::Motion;
        est.offset = reg.offset;
        est.confidence = reg.confidence;
        sceneCutStreak_ = 0;
        return est;
    }

    std::vector<Candidate> scored;
    scored.reserve(candidates.size());
    for (int off : candidates) {
        const SimMap comp = (off == 0) ? zero : buildSimMap(refG, incG, off);
        scored.push_back(scoreCandidate(off, obsScratch_, direct, zero, comp));
    }
    if (scored.empty()) {
        est.outcome = Outcome::Indeterminate;
        return est;
    }
    std::sort(scored.begin(), scored.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        if (std::abs(a.offset) != std::abs(b.offset)) return std::abs(a.offset) < std::abs(b.offset);
        return a.offset < b.offset;
    });

    // 像素级 ±2 精修：把特征通道的众数位移对齐到 ±1 像素（对照 refine_motion_offset）。
    if (scored[0].offset != 0) {
        const int strongest = scored[0].offset;
        float preciseError = 1.0f;
        const int refined = refineMotionOffset(reference, incoming, strongest, maximumShift,
                                               obsScratch_, &preciseError);
        if (refined != strongest) {
            size_t found = scored.size();
            for (size_t i = 0; i < scored.size(); ++i) {
                if (scored[i].offset == refined) { found = i; break; }
            }
            Candidate moved;
            if (found < scored.size()) {
                moved = scored[found];
                scored.erase(scored.begin() + static_cast<std::ptrdiff_t>(found));
            } else {
                const SimMap comp = buildSimMap(refG, incG, refined);
                moved = scoreCandidate(refined, obsScratch_, direct, zero, comp);
            }
            scored.insert(scored.begin(), moved);
        }
    }

    const Candidate best = scored[0];
    float second = 0.0f;
    for (size_t i = 1; i < scored.size(); ++i) {
        if (std::abs(scored[i].offset - best.offset) > kInlierTolerance) {
            second = scored[i].score;
            break;
        }
    }
    const float margin = best.score > 1e-6f
        ? clamp01((best.score - second) / best.score) : 0.0f;
    est.confidence = clamp01(0.40f * best.weightedInlierShare
                           + 0.25f * best.spatialCoverage
                           + 0.20f * best.residualGain
                           + 0.15f * margin);
    if (best.offset == 0) {
        est.outcome = Outcome::NoMotion;
        sceneCutStreak_ = 0;
        return est;
    }
    const bool support = best.rawInliers >= kMinInlierMatches
                      && best.inlierTiles >= kMinInlierTiles
                      && best.residualGain >= kMinResidualGain;
    const float minConf = (std::abs(best.offset) > baseMaxShift) ? kExtendedMotionConfidence : kMinConfidence;
    if (support && est.confidence >= minConf) {
        est.outcome = Outcome::Motion;
        est.offset = best.offset;
        sceneCutStreak_ = 0;
        return est;
    }
    est.outcome = Outcome::Indeterminate;
    // 场景切换：直接相似度低，且所有候选都解释不了画面（对照 estimator.rs:1480-1483）
    bool allPoor = true;
    for (const Candidate& c : scored) {
        if (c.alignmentError <= 0.6f) { allPoor = false; break; }
    }
    sceneCutStreak_ = (est.directSimilarity < 0.5f && allPoor) ? (sceneCutStreak_ + 1) : 0;
    return est;
}

int ScrollStitcher::bandHeight(int viewportHeight, int shift) {
    const int q = viewportHeight / 4 + shift;
    const int band = std::max(viewportHeight / 2, q);
    if (band > viewportHeight) return -1;
    return band;
}

ScrollStitcher::Transition ScrollStitcher::transitionOf(int offset) const {
    const int64_t candidate = statePos_ - static_cast<int64_t>(offset);
    Transition tr;
    if (candidate < 0) {
        const int64_t growth = -candidate;
        tr.next = ViewportState{0, maxPosition_ + growth};
        tr.branch = Branch::Prepend;
        tr.growth = static_cast<int>(growth);
    } else if (candidate > maxPosition_) {
        const int64_t growth = candidate - maxPosition_;
        tr.next = ViewportState{candidate, candidate};
        tr.branch = Branch::Append;
        tr.growth = static_cast<int>(growth);
    } else {
        tr.next = ViewportState{candidate, maxPosition_};
        tr.branch = Branch::Contained;
        tr.growth = 0;
    }
    return tr;
}

void ScrollStitcher::prepareComparisonReference() {
    if (refMode_ == RefMode::Synthetic) return;
    if (loadedWindow_ == statePos_) return;
    const int start = static_cast<int>(statePos_);
    if (start < 0 || start + h_ > canvasH_) return;
    std::memcpy(syntheticRef_.data(),
                canvas_.data() + static_cast<size_t>(start) * rowBytes_,
                static_cast<size_t>(h_) * rowBytes_);
    loadedWindow_ = statePos_;
    refFeaturesValid_ = false;
}

bool ScrollStitcher::visiblePixelsEqual(const uint8_t* a, const uint8_t* b) const {
    for (int y = 0; y < h_; ++y) {
        if (!visibleRowEqual(a + static_cast<size_t>(y) * rowBytes_,
                             b + static_cast<size_t>(y) * rowBytes_, w_)) return false;
    }
    return true;
}

bool ScrollStitcher::identicalInterior(const uint8_t* a, const uint8_t* b) const {
    if (w_ < 3 || h_ < 3) return false;
    for (int y = 1; y < h_ - 1; ++y) {
        if (!visibleRowEqual(a + static_cast<size_t>(y) * rowBytes_ + 4,
                             b + static_cast<size_t>(y) * rowBytes_ + 4, w_ - 2)) return false;
    }
    return true;
}

bool ScrollStitcher::tailMatchesRows(const uint8_t* frame, int start, int end) const {
    if (start < 0 || end > h_ || start >= end) return false;
    const int rows = end - start;
    if (canvasH_ < rows) return false;
    const uint8_t* tail = canvas_.data() + static_cast<size_t>(canvasH_ - rows) * rowBytes_;
    const uint8_t* src = frame + static_cast<size_t>(start) * rowBytes_;
    for (int r = 0; r < rows; ++r) {
        if (!visibleRowEqual(tail + static_cast<size_t>(r) * rowBytes_,
                             src + static_cast<size_t>(r) * rowBytes_, w_)) return false;
    }
    return true;
}

void ScrollStitcher::truncateEnd(int newExtent) {
    if (newExtent < 0 || newExtent >= canvasH_) return;
    canvas_.resize(static_cast<size_t>(newExtent) * rowBytes_);
    canvasH_ = newExtent;
    dirtyFromRow_ = std::min(dirtyFromRow_, canvasH_);
}

void ScrollStitcher::truncateStart(int span) {
    if (span <= 0 || span >= canvasH_) return;
    const size_t remain = static_cast<size_t>(canvasH_ - span) * rowBytes_;
    std::memmove(canvas_.data(), canvas_.data() + static_cast<size_t>(span) * rowBytes_, remain);
    canvas_.resize(remain);
    canvasH_ -= span;
    dirtyFromRow_ = 0;
}

void ScrollStitcher::appendBand(const uint8_t* frame, int start, int end) {
    if (start < 0 || end > h_ || start >= end) return;
    const int add = end - start;
    const int oldH = canvasH_;
    canvas_.resize(static_cast<size_t>(oldH + add) * rowBytes_);
    std::memcpy(canvas_.data() + static_cast<size_t>(oldH) * rowBytes_,
                frame + static_cast<size_t>(start) * rowBytes_,
                static_cast<size_t>(add) * rowBytes_);
    canvasH_ = oldH + add;
    dirtyFromRow_ = std::min(dirtyFromRow_, oldH);
    full_ = (canvasH_ >= maxRows_);
}

void ScrollStitcher::prependBand(const uint8_t* frame, int start, int end) {
    if (start < 0 || end > h_ || start >= end) return;
    const int add = end - start;
    const size_t oldBytes = static_cast<size_t>(canvasH_) * rowBytes_;
    std::vector<uint8_t> nb(static_cast<size_t>(canvasH_ + add) * rowBytes_);
    std::memcpy(nb.data(), frame + static_cast<size_t>(start) * rowBytes_,
                static_cast<size_t>(add) * rowBytes_);
    std::memcpy(nb.data() + static_cast<size_t>(add) * rowBytes_, canvas_.data(), oldBytes);
    canvas_.swap(nb);
    canvasH_ += add;
    dirtyFromRow_ = 0;
    full_ = (canvasH_ >= maxRows_);
}

void ScrollStitcher::synthesizeAppend(std::vector<uint8_t>& ref, const uint8_t* incoming,
                                      int w, int h, int shift) {
    const int band = bandHeight(h, shift);
    if (band < 0) return;
    const int keep = h - band;
    const size_t rb = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> out(static_cast<size_t>(h) * rb);
    std::memcpy(out.data(), ref.data() + static_cast<size_t>(shift) * rb,
                static_cast<size_t>(keep) * rb);
    std::memcpy(out.data() + static_cast<size_t>(keep) * rb,
                incoming + static_cast<size_t>(h - band) * rb,
                static_cast<size_t>(band) * rb);
    ref.swap(out);
}

void ScrollStitcher::synthesizePrepend(std::vector<uint8_t>& ref, const uint8_t* incoming,
                                       int w, int h, int shift) {
    const int band = bandHeight(h, shift);
    if (band < 0) return;
    const int keep = h - band;
    const int refStart = band - shift;
    if (refStart < 0 || refStart + keep > h) return;
    const size_t rb = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> out(static_cast<size_t>(h) * rb);
    std::memcpy(out.data(), incoming, static_cast<size_t>(band) * rb);
    std::memcpy(out.data() + static_cast<size_t>(band) * rb,
                ref.data() + static_cast<size_t>(refStart) * rb,
                static_cast<size_t>(keep) * rb);
    ref.swap(out);
}

bool ScrollStitcher::feedFrame(const uint32_t* bgraTopDown, bool scrolling) {
    if (w_ <= 0 || h_ <= 0 || !bgraTopDown) return false;
    const uint8_t* inc = reinterpret_cast<const uint8_t*>(bgraTopDown);
    const size_t frameBytes = static_cast<size_t>(h_) * rowBytes_;

    if (first_) {
        first_ = false;
        canvas_.assign(frameBytes, 0);
        std::memcpy(canvas_.data(), inc, frameBytes);
        std::memcpy(previousRaw_.data(), inc, frameBytes);
        std::memcpy(syntheticRef_.data(), inc, frameBytes);
        canvasH_ = h_;
        statePos_ = 0;
        maxPosition_ = 0;
        refMode_ = RefMode::Synthetic;
        loadedWindow_ = -1;
        dirtyFromRow_ = 0;
        tailRefreshed_ = true;
        refFeaturesValid_ = false;
        return true;
    }
    if (full_) return false;

    // Skip：逐像素相同的重复帧不估计、不推进 previous_raw（snow-shot process 的 Skip 分支）
    if (visiblePixelsEqual(previousRaw_.data(), inc)) {
        stuckSinceMs_ = 0;   // 画面根本没变不算漏拼（页面滚到底就是这个状态）
        return false;
    }

    prepareComparisonReference();
    const Estimate est = estimateMotion(syntheticRef_.data(), previousRaw_.data(), inc);
    const int maximumShift = extendedMaxMotionShift(h_);
    int offset = 0;
    if (est.outcome == Outcome::Motion && est.offset != 0 &&
        std::abs(est.offset) <= maximumShift) {
        offset = est.offset;
    }

    // NoMovement / Indeterminate：画布一个像素不动，参考帧也不动；只推进 previous_raw。
    // 下一帧仍与同一个参考比对，累积位移不会丢，因此不会漏段。
    std::memcpy(previousRaw_.data(), inc, frameBytes);
    if (offset == 0) {
        if (est.outcome == Outcome::NoMotion) {
            indeterminateStreak_ = 0;
        } else if (est.directSimilarity >= 0.5f) {
            // 画面还是同一页面、只是位移估不出来（快速滚动 / 运动模糊 / 小幅波动），
            // 连续 2 次、且此刻用户确实还在滚动时才告警（否则是页面自带动画在动，不该报）。
            if (indeterminateStreak_ < 3) ++indeterminateStreak_;
        } else {
            indeterminateStreak_ = 0;   // 整页换掉的情况交给 sceneCutStreak_ 判定
        }
        lost_ = (sceneCutStreak_ >= 3) || (indeterminateStreak_ >= 2);
        if (lost_ && scrolling) syncLost_ = true;   // 粘滞：只在真正重新拼上后才清除
        // 真漏拼的直接判据：用户此刻仍在滚动、画面确实在变，画布却一个像素都没增长，
        // 且这种状态已持续 kStuckMs。不看估计器自报家门（候选里永远含 0，快滚时 0 反而胜出）。
        if (scrolling) {
            const uint64_t now = GetTickCount64();
            if (stuckSinceMs_ == 0) {
                stuckSinceMs_ = now;
            } else if (now - stuckSinceMs_ >= kStuckMs) {
                syncLost_ = true;
            }
        } else {
            stuckSinceMs_ = 0;
        }
        ++noMotionStreak_;
        return false;
    }
    indeterminateStreak_ = 0;
    lost_ = false;
    noMotionStreak_ = 0;
    loadedWindow_ = -1;

    const Transition tr = transitionOf(offset);
    if (tr.branch != Branch::Contained && canvasH_ + tr.growth > maxRows_) {
        full_ = true;
        return false;
    }
    switch (tr.branch) {
    case Branch::Append: {
        const int band = bandHeight(h_, tr.growth);
        if (band < 0) return false;
        const int overlap = band - tr.growth;
        const int repaintStart = h_ - band;
        const int addedStart = h_ - tr.growth;
        const int copyFrom = tailMatchesRows(inc, repaintStart, addedStart)
            ? addedStart : (truncateEnd(canvasH_ - overlap), repaintStart);
        appendBand(inc, copyFrom, h_);
        synthesizeAppend(syntheticRef_, inc, w_, h_, std::abs(offset));
        refMode_ = RefMode::Synthetic;
        break;
    }
    case Branch::Prepend: {
        const int band = bandHeight(h_, tr.growth);
        if (band < 0) return false;
        truncateStart(band - tr.growth);
        prependBand(inc, 0, band);
        synthesizePrepend(syntheticRef_, inc, w_, h_, std::abs(offset));
        refMode_ = RefMode::Synthetic;
        break;
    }
    case Branch::Contained:
        refMode_ = RefMode::CanvasWindow;
        break;
    default:
        return false;
    }
    statePos_ = tr.next.position;
    maxPosition_ = tr.next.maxPosition;
    refFeaturesValid_ = false;
    tailRefreshed_ = false;
    full_ = (canvasH_ >= maxRows_);
    syncLost_ = false;   // 真正拼上了才解除粘滞告警
    stuckSinceMs_ = 0;
    return true;
}

bool ScrollStitcher::refreshTail(const uint32_t*) {
    // snow-shot 内核没有停稳重绘机制：Indeterminate 时合成参考帧保持不变，
    // 下一帧仍与同一参考比对，快速滚动的模糊帧不会被二次写入画布。
    return false;
}

void ScrollStitcher::finish() {
    // snow-shot 的 finish 只 materialize 画布；尾部 band 在每次 Accepted 时已补齐。
}

ImageBuffer ScrollStitcher::snapshotImage() const {
    ImageBuffer out;
    if (canvas_.empty() || w_ <= 0 || canvasH_ <= 0) return out;
    out.width = w_;
    out.height = canvasH_;
    const size_t bytes = static_cast<size_t>(canvasH_) * rowBytes_;
    out.pixels.resize(bytes);
    std::memcpy(out.pixels.data(), canvas_.data(), bytes);
    for (size_t i = 3; i < bytes; i += 4) out.pixels[i] = 255;
    return out;
}

// ==================== ScrollCaptureSession ====================

namespace {
ScrollCaptureSession* gActiveScrollSession = nullptr;
} // namespace

LRESULT CALLBACK ScrollCaptureSession::wheelHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && wp == WM_MOUSEWHEEL && gActiveScrollSession && gActiveScrollSession->active_) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        int delta = static_cast<short>(HIWORD(ms->mouseData));
        if (delta != 0) {
            auto* self = gActiveScrollSession;
            self->lastWheelMs_ = GetTickCount64();   // 用户此刻确实在滚（不被任何静止逻辑清零）
            // 方向反转时立即丢弃旧方向残余，避免净值抵消误判方向（借鉴 SnapCut ScrollWheelMotionTracker）
            if (self->pendingWheelDelta_ != 0 && ((self->pendingWheelDelta_ > 0) != (delta > 0))) {
                self->pendingWheelDelta_ = delta;
            } else {
                self->pendingWheelDelta_ = std::clamp(self->pendingWheelDelta_ + delta, -4800, 4800);
            }
            // 若已处于 45ms 静默降频态，立刻异步唤醒 16ms 高频采集，消除停顿后再滚动的首帧盲区
            if (self->barHwnd_ && !self->hoverActive_ && self->quietTicks_ >= kQuietSlowAfter &&
                !self->wheelWakePosted_.exchange(true, std::memory_order_acq_rel)) {
                PostMessageW(self->barHwnd_, WM_SCROLL_WHEEL_WAKE, 0, 0);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void ScrollCaptureSession::installWheelHook(bool enable) {
    if (enable) {
        gActiveScrollSession = this;
        if (!wheelHook_) {
            wheelHook_ = SetWindowsHookExW(WH_MOUSE_LL, wheelHookProc, hInst_, 0);
        }
    } else {
        if (wheelHook_) {
            UnhookWindowsHookEx(wheelHook_);
            wheelHook_ = nullptr;
        }
        if (gActiveScrollSession == this) {
            gActiveScrollSession = nullptr;
        }
    }
}

void ScrollCaptureSession::stopAutoScroll() {
    autoScroll_ = false;
    autoRecovering_ = false;
    autoStepsSinceFrame_ = 0;
    autoStationaryDelta_ = 0;
    autoStationarySinceMs_ = 0;
    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerAutoScroll);
    }
}

HWND ScrollCaptureSession::createAuxWindow(DWORD exStyle, int x, int y, int w, int h) {
    HWND wnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | exStyle,
        kScrollClass, L"YGShot Scroll",
        WS_POPUP,
        x, y, w, h,
        nullptr, nullptr, hInst_, this);
    if (wnd) {
        // WDA_EXCLUDEFROMCAPTURE (0x11) 是 WGC 排除自身 UI 的关键；
        // GDI 通道另由纯 SRCCOPY（不带 CAPTUREBLT）排除分层窗口。
        if (!SetWindowDisplayAffinity(wnd, 0x11)) wdaExclusionOk_ = false;
        if (exStyle & WS_EX_LAYERED) {
            SetLayeredWindowAttributes(wnd, 0, 255, LWA_ALPHA);
        }
    }
    return wnd;
}

void ScrollCaptureSession::setHotkeys(bool enable) {
    if (!barHwnd_) return;
    if (enable) {
        RegisterHotKey(barHwnd_, kHkCancel, 0, VK_ESCAPE);
        RegisterHotKey(barHwnd_, kHkDone, 0, VK_RETURN);
    } else {
        UnregisterHotKey(barHwnd_, kHkCancel);
        UnregisterHotKey(barHwnd_, kHkDone);
    }
}

bool ScrollCaptureSession::start(HINSTANCE hInst, HWND ownerMsgHwnd, RECT screenRect, ScrollCallbacks cb) {
    cancel();
    int w = rectW(screenRect);
    int h = rectH(screenRect);
    if (w < 32 || h < 32) return false;

    hInst_ = hInst;
    ownerMsgHwnd_ = ownerMsgHwnd;
    cb_ = std::move(cb);
    screenRc_ = screenRect;
    dpi_ = getDpiScaleForPoint(POINT{ (screenRect.left + screenRect.right) / 2,
                                      (screenRect.top + screenRect.bottom) / 2 });
    hoverBtn_ = downBtn_ = -1;
    quietTicks_ = 0;
    hoverActive_ = false;
    hoverSourceTop_ = -1;
    hoverPixels_.clear();
    autoScroll_ = false;
    autoStepsSinceFrame_ = 0;
    autoStationaryDelta_ = 0;
    autoStationarySinceMs_ = 0;
    lastAutoTickMs_ = 0;
    autoSignedWheelSent_ = 0;
    autoRecoverRounds_ = 0;
    autoRecoverStepsInRound_ = 0;
    autoRecoverBaseRows_ = 0;
    autoRecovering_ = false;
    pendingWheelDelta_ = 0;
    lastWheelMs_ = 0;
    pxPerWheelDelta_ = std::clamp(static_cast<double>(h) / (6.0 * 120.0), 0.25, 2.5);
    pxPerWheelCalibrated_ = false;
    ocrBusy_ = false;
    readingOcr_ = false;
    ocrSeq_++;

    if (!stitcher_.init(w, h)) {
        cancel();
        return false;
    }
    startStitcher();   // 失败时 stitchAsync_ 保持 false，后续走同步降级路径

    // 创建复用的 32bpp 自顶向下抓取 DIB
    HDC scr = GetDC(nullptr);
    shotDc_ = CreateCompatibleDC(scr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    shotBmp_ = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, scr);
    if (!shotDc_ || !shotBmp_ || !bits) {
        cancel();
        return false;
    }
    shotOldBmp_ = SelectObject(shotDc_, shotBmp_);
    shotBits_ = static_cast<uint32_t*>(bits);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kScrollClass;
    RegisterClassExW(&wc);

    MONITORINFO mi{ sizeof(mi) };
    const HMONITOR captureMonitor = MonitorFromRect(&screenRc_, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(captureMonitor, &mi);
    const RECT& mon = mi.rcMonitor;

    const int borderT = std::max(px(2.5f), 2);
    const int gap = borderT + px(6.0f);

    active_ = true;
    wdaExclusionOk_ = true;
    wgcPausedForHover_ = false;

    // 1) 镂空边框窗（完全鼠标穿透，滚轮直达底层应用）
    frameHwnd_ = createAuxWindow(WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                 screenRc_.left - borderT, screenRc_.top - borderT,
                                 w + 2 * borderT, h + 2 * borderT);
    if (frameHwnd_) {
        HRGN outer = CreateRectRgn(0, 0, w + 2 * borderT, h + 2 * borderT);
        HRGN inner = CreateRectRgn(borderT, borderT, borderT + w, borderT + h);
        CombineRgn(outer, outer, inner, RGN_DIFF);
        DeleteObject(inner);
        SetWindowRgn(frameHwnd_, outer, FALSE);
    }

    // 2) 实时长图缩略图预览条：优先选区右侧，放不下则左侧，最后 clamp 到屏幕内
    //    （snow-shot scrollingThumbnailPosition 等价：选区占满屏幕时预览被压进选区内部，而不是丢弃）
    tw_ = std::min(std::clamp(w / 5, px(96.0f), px(180.0f)), w);
    const int margin = px(8.0f);
    const int monL = static_cast<int>(mon.left), monR = static_cast<int>(mon.right);
    const int monT = static_cast<int>(mon.top), monB = static_cast<int>(mon.bottom);
    const int vh = std::min(h, monB - monT - 2 * margin);
    if (tw_ > 0 && vh > 0) {
        const int maxX = std::max(monL + margin, monR - margin - tw_);
        const int maxY = std::max(monT + margin, monB - margin - vh);
        const int right = static_cast<int>(screenRc_.right) + gap;
        const int left = static_cast<int>(screenRc_.left) - gap - tw_;
        const int vx = std::clamp(right <= maxX ? right : left, monL + margin, maxX);
        const int vy = std::clamp(static_cast<int>(screenRc_.top), monT + margin, maxY);
        tcap_ = static_cast<int>((static_cast<int64_t>(stitcher_.maxRows()) * tw_) / w) + 2;
        trows_ = 0;
        thumb_.assign(static_cast<size_t>(tcap_) * static_cast<size_t>(tw_), 0);
        // 保留 snow-shot 的全屏内嵌定位；去掉鼠标穿透，用于触发 hover 大图预览。
        viewHwnd_ = createAuxWindow(WS_EX_LAYERED, vx, vy, tw_, vh);
        if (!viewHwnd_) {
            tw_ = 0;
            thumb_.clear();
        }
    } else {
        tw_ = 0;
    }

    // 3) 底部置顶不抢焦点控制条
    barW_ = px(185.0f) + BtCount * px(34.0f) + px(14.0f);
    barH_ = px(38.0f);
    int bx = std::clamp<int>(screenRc_.right - barW_, mon.left + 6, std::max<int>(mon.left + 6, mon.right - barW_ - 6));
    int by = screenRc_.bottom + gap;
    if (by + barH_ > mon.bottom - 6) {
        by = (screenRc_.top - gap - barH_ >= mon.top + 6)
           ? (screenRc_.top - gap - barH_)
           : (screenRc_.bottom - barH_ - px(6.0f));
    }
    // 控制条也必须是分层窗口，否则纯 SRCCOPY 的 GDI 抓帧仍会把它抓进长图。
    barHwnd_ = createAuxWindow(WS_EX_LAYERED, bx, by, barW_, barH_);
    if (!barHwnd_) {
        cancel();
        return false;
    }

    int cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(barHwnd_, 33, &cornerPref, sizeof(cornerPref));
    setHotkeys(true);
    installWheelHook(true);

    for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
        if (wnd) ShowWindow(wnd, SW_SHOWNOACTIVATE);
    }
    DwmFlush();

    // SetWindowDisplayAffinity 若在窗口完成首次合成之前调用，部分系统/驱动会返回成功，
    // 但不落到该窗口的合成属性上，WGC 仍会把自身浮窗抓进长图。这里在显示后再设一次并读回校验。
    // 诊断信息写入 %TEMP%\ygshot_wda.txt，用于确认排除是否真的生效（排查完即删）。
    {
        wchar_t tmpDir[MAX_PATH]{};
        FILE* fp = nullptr;
        if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
            const std::wstring path = std::wstring(tmpDir) + L"ygshot_wda.txt";
            if (_wfopen_s(&fp, path.c_str(), L"a") != 0) fp = nullptr;
        }
        bool allExcluded = true;
        for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
            if (!wnd) continue;
            SetWindowDisplayAffinity(wnd, 0x11);
            DWORD affinity = 0;
            const BOOL got = GetWindowDisplayAffinity(wnd, &affinity);
            if (!got || affinity != 0x11) allExcluded = false;
            if (fp) fwprintf(fp, L"hwnd=%p got=%d affinity=0x%lx\n", wnd, got ? 1 : 0, affinity);
        }
        // createAuxWindow 里那次是在显示前设的，失败不代表现在失败；以显示后的读回结果为准。
        wdaExclusionOk_ = allExcluded;
        if (fp) {
            fwprintf(fp, L"wdaOk=%d view=%p tw=%d\n", wdaExclusionOk_ ? 1 : 0, viewHwnd_, tw_);
            fclose(fp);
        }
    }

    // 长截图优先使用完整 WGC 后台管线；WDA 或 WGC 不可用时保留 DXGI/GDI 降级。
    if (captureMonitor && wdaExclusionOk_) {
        const RECT cropInMonitor{
            screenRc_.left - mon.left, screenRc_.top - mon.top,
            screenRc_.right - mon.left, screenRc_.bottom - mon.top
        };
        auto capturer = std::make_unique<WgcMonitorCapturer>();
        std::wstring wgcError;
        if (capturer->init(captureMonitor, cropInMonitor, false, &wgcError)) {
            wgcMonitor_ = std::move(capturer);
        }
    }
    // 诊断：确认 WGC 后台管线是否真的启用了（启用后抓帧不占 UI 线程）
    {
        wchar_t tmpDir[MAX_PATH]{};
        FILE* fp = nullptr;
        if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
            const std::wstring path = std::wstring(tmpDir) + L"ygshot_wda.txt";
            if (_wfopen_s(&fp, path.c_str(), L"a") == 0 && fp) {
                fwprintf(fp, L"wgc=%d\n", wgcMonitor_ ? 1 : 0);
                fclose(fp);
            }
        }
    }

    // 140ms 后抓第一帧，确保原截图覆盖窗已彻底从桌面消失
    SetTimer(barHwnd_, kTimerGrab, 140, nullptr);
    return true;
}

void ScrollCaptureSession::cancel() {
    stopStitcher();   // 有界等待工作线程退出，之后 stitcher_ 归 UI 线程独占
    if (!active_ && !frameHwnd_ && !viewHwnd_ && !barHwnd_ && !previewHwnd_ && !shotDc_) return;
    active_ = false;
    endHover();
    wgcMonitor_.reset();
    wgcPausedForHover_ = false;
    stopAutoScroll();
    installWheelHook(false);
    ocrBusy_ = false;
    readingOcr_ = false;
    ocrSeq_++;

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerGrab);
        setHotkeys(false);
    }
    closeOcrResultPanel();

    for (HWND* p : { &frameHwnd_, &viewHwnd_, &barHwnd_, &previewHwnd_ }) {
        if (*p) {
            HWND h = *p;
            *p = nullptr;
            DestroyWindow(h);
        }
    }

    if (shotDc_) {
        if (shotOldBmp_) SelectObject(shotDc_, shotOldBmp_);
        DeleteDC(shotDc_);
        shotDc_ = nullptr;
        shotOldBmp_ = nullptr;
    }
    if (shotBmp_) {
        DeleteObject(shotBmp_);
        shotBmp_ = nullptr;
    }
    shotBits_ = nullptr;

    stitcher_.reset();
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        sv_ = StitchView{};
        frameQueue_.clear();
        freeFrames_.clear();
        freeFrames_.shrink_to_fit();
        frameBytes_ = 0;
        stitchBusy_ = false;
        stitchPaused_ = false;
        submitSeq_ = doneSeq_ = 0;
    }
    wheelWakePosted_.store(false, std::memory_order_release);
    consumedSeq_ = 0;
    thumb_.clear();
    thumb_.shrink_to_fit();
    hoverPixels_.clear();
    hoverPixels_.shrink_to_fit();
    hoverActive_ = false;
    hoverSourceTop_ = -1;
    tw_ = trows_ = tcap_ = 0;

    perfDump();

    if (cb_.onClosed) {
        auto fn = std::move(cb_.onClosed);
        cb_ = {};
        fn();
    }
}

// ---------------- 拼接工作线程 ----------------
// feedFrame 单帧约 29ms（实测 p95=39ms），同步跑在 UI 线程会让每个 16ms tick 都超时。
// 这里把拼接放到独立线程：UI 线程只把最新一帧拷进帧槽（约 1ms）并读取状态快照。
// 线程创建失败或内存不足时 stitchAsync_ 保持 false，退回原来的同步拼接路径。

bool ScrollCaptureSession::startStitcher() {
    const size_t bytes = static_cast<size_t>(stitcher_.width()) *
                         static_cast<size_t>(stitcher_.frameHeight()) * sizeof(uint32_t);
    if (bytes == 0) return false;
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        sv_ = StitchView{};
        refreshViewLocked();
    }
    consumedSeq_ = 0;
    seenRows_ = 0;
    seenPos_ = 0;
    seenLost_ = false;
    seenSyncLost_ = false;
    seenFull_ = false;
    seenFirst_ = true;
    try {
        {
            std::lock_guard<std::mutex> lk(stitchMx_);
            frameQueue_.clear();
            freeFrames_.clear();
            frameBytes_ = bytes;
            maxQueueDepth_ = std::clamp<size_t>(kMaxQueueBytes / std::max<size_t>(1, bytes), 2, kMaxFrameQueue);
            stitchStop_ = false;
            stitchPaused_ = false;
            stitchBusy_ = false;
            submitSeq_ = doneSeq_ = 0;
        }
        stitchThread_ = std::thread([this] { stitchLoop(); });
        stitchAsync_ = true;
    } catch (...) {
        stitchAsync_ = false;   // 内存不足或线程创建失败：无缝退回同步拼接
        std::lock_guard<std::mutex> lk(stitchMx_);
        frameQueue_.clear();
        freeFrames_.clear();
        freeFrames_.shrink_to_fit();
        frameBytes_ = 0;
    }
    return stitchAsync_;
}

void ScrollCaptureSession::stitchLoop() {
    for (;;) {
        QueuedFrame qf;
        {
            std::unique_lock<std::mutex> lk(stitchMx_);
            stitchCv_.wait(lk, [this] {
                return stitchStop_ || (!frameQueue_.empty() && !stitchPaused_);
            });
            if (stitchStop_) return;
            qf = std::move(frameQueue_.front());
            frameQueue_.pop_front();
            stitchBusy_ = true;
        }

        const uint32_t* pixels = reinterpret_cast<const uint32_t*>(qf.pixels.data());
        const double t0 = perfNowMs();
        stitcher_.feedFrame(pixels, qf.scrolling);
        if (qf.refreshTail) stitcher_.refreshTail(pixels);
        const double stitchMs = perfNowMs() - t0;
        const double t1 = perfNowMs();
        updateThumb();
        const double thumbMs = perfNowMs() - t1;

        {
            std::lock_guard<std::mutex> lk(stitchMx_);
            if (freeFrames_.size() < maxQueueDepth_ && qf.pixels.size() == frameBytes_) {
                freeFrames_.push_back(std::move(qf.pixels));
            }
            lastStitchMs_ = stitchMs;
            lastThumbMs_ = thumbMs;
            doneSeq_ = qf.seq;
            refreshViewLocked();
            sv_.seq = doneSeq_;
            sv_.wheelDelta = qf.wheelDelta;
            stitchBusy_ = false;
        }
        stitchCv_.notify_all();
    }
}

void ScrollCaptureSession::stopStitcher() {
    if (!stitchThread_.joinable()) {
        stitchAsync_ = false;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        stitchStop_ = true;
        frameQueue_.clear();
    }
    stitchCv_.notify_all();
    stitchThread_.join();
    stitchAsync_ = false;
}

// 暂停投帧并等当前任务跑完，之后 stitcher_ 归 UI 线程独享（导出/hover 大图用）。
// 有界等待：即使工作线程异常也不会无限阻塞界面。
bool ScrollCaptureSession::pauseStitcher() {
    if (!stitchAsync_) return true;
    std::unique_lock<std::mutex> lk(stitchMx_);
    stitchPaused_ = true;
    for (auto& qf : frameQueue_) {
        if (freeFrames_.size() < maxQueueDepth_ && qf.pixels.size() == frameBytes_) {
            freeFrames_.push_back(std::move(qf.pixels));
        }
    }
    frameQueue_.clear();
    const bool ok = stitchCv_.wait_for(lk, std::chrono::milliseconds(300),
                                       [this] { return !stitchBusy_; });
    return ok;
}

void ScrollCaptureSession::resumeStitcher() {
    if (!stitchAsync_) return;
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        stitchPaused_ = false;
    }
    stitchCv_.notify_all();
}

// UI 线程投帧：写入有界队列（按 48MB 预算动态定深），静止重复帧去重不占槽；
// 满队直接背压丢弃本帧，保证队列内相邻帧间隔恒定连续、不把队头钉死拉大跨度。
void ScrollCaptureSession::postFrame(bool tailRefresh) {
    if (!stitchAsync_ || !shotBits_ || frameBytes_ == 0) return;
    const bool scrolling = lastWheelMs_ != 0 && (GetTickCount64() - lastWheelMs_) <= kScrollActiveMs;
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        if (stitchPaused_ || frameBytes_ == 0) return;
        if (frameQueue_.size() >= maxQueueDepth_) return;
        if (!frameQueue_.empty() && !tailRefresh &&
            frameQueue_.back().pixels.size() == frameBytes_ &&
            std::memcmp(frameQueue_.back().pixels.data(), shotBits_, frameBytes_) == 0) {
            return;
        }
        std::vector<uint8_t> buf;
        if (!freeFrames_.empty()) {
            buf = std::move(freeFrames_.back());
            freeFrames_.pop_back();
        }
        if (buf.size() != frameBytes_) {
            buf.resize(frameBytes_);
        }
        std::memcpy(buf.data(), shotBits_, frameBytes_);
        QueuedFrame qf;
        qf.pixels = std::move(buf);
        qf.refreshTail = tailRefresh;
        qf.scrolling = scrolling;
        qf.wheelDelta = pendingWheelDelta_;
        qf.seq = ++submitSeq_;
        frameQueue_.push_back(std::move(qf));
    }
    stitchCv_.notify_one();
}

void ScrollCaptureSession::refreshViewLocked() {
    sv_.w = stitcher_.width();
    sv_.fh = stitcher_.frameHeight();
    sv_.rows = stitcher_.rows();
    sv_.pos = stitcher_.pos();
    sv_.first = stitcher_.isFirst();
    sv_.lost = stitcher_.isLost();
    sv_.syncLost = stitcher_.isSyncLost();
    sv_.full = stitcher_.isFull();
}

ScrollCaptureSession::StitchView ScrollCaptureSession::viewState() const {
    std::lock_guard<std::mutex> lk(stitchMx_);
    return sv_;
}

// 拼接线程还有帧没消化完（队列非空或正在算）
bool ScrollCaptureSession::stitchBehind() const {
    if (!stitchAsync_) return false;
    std::lock_guard<std::mutex> lk(stitchMx_);
    return !frameQueue_.empty() || stitchBusy_;
}

bool ScrollCaptureSession::frameQueueFull() const {
    if (!stitchAsync_) return false;
    std::lock_guard<std::mutex> lk(stitchMx_);
    return frameQueue_.size() >= maxQueueDepth_;
}

bool ScrollCaptureSession::grabFrame() {
    if (!shotDc_ || !shotBits_ || hoverActive_) return false;
    const StitchView s = viewState();   // 宽高在会话期恒定，首帧标志决定是否强制取帧

    if (wgcMonitor_) {
        bool updated = false;
        if (wgcMonitor_->captureLatestFrameBgra(shotBits_, &updated)) {
            return s.first || updated;
        }
        if (!wgcMonitor_->isActive()) wgcMonitor_.reset();
        else return false; // WGC 已暂停或暂时无新帧，不混用其他抓帧通道。
    }

    // WGC 不可用时才走 DXGI 局部高速非阻塞通道（60FPS 无撕裂，静止帧零拷贝直接跳过）
    bool barOverlaps = false;
    if (barHwnd_) {
        RECT barRc{}, inter{};
        if (GetWindowRect(barHwnd_, &barRc) && IntersectRect(&inter, &barRc, &screenRc_)) {
            barOverlaps = true;
        }
    }
    if (!barOverlaps) {
        bool updated = false;
        if (DxgiCapturer::instance().captureRectToBgra(
                screenRc_, shotBits_, s.first ? nullptr : &updated)) {
            return s.first || updated;
        }
    }

    HDC scr = GetDC(nullptr);
    if (!scr) return false;
    // 长截图只抓桌面内容，不抓自家分层 UI。CAPTUREBLT 会显式包含 layered windows，
    // 是预览条/控制条被重复拼进长图的直接原因，因此这里必须用纯 SRCCOPY。
    BOOL ok = BitBlt(shotDc_, 0, 0, s.w, s.fh,
                     scr, screenRc_.left, screenRc_.top, SRCCOPY);
    ReleaseDC(nullptr, scr);
    return ok != FALSE;
}

void ScrollCaptureSession::updateThumb() {
    // 由工作线程持有 stitcher_ 时调用；绘图线程只读 thumb_，因此这里统一持锁发布
    std::lock_guard<std::mutex> lk(stitchMx_);
    if (tw_ <= 0 || thumb_.empty()) return;
    int w = stitcher_.width();
    int rows = stitcher_.rows();
    const uint32_t* canvas = stitcher_.canvasData();
    if (!canvas) return;

    int maxThumbRow = (rows * tw_) / w;
    if (trows_ > maxThumbRow) trows_ = maxThumbRow;
    // 深度覆盖改写了画布下部时，回退缩略图生成游标，确保预览条实时同步洗净重影
    int dirty = stitcher_.dirtyFromRow();
    if (dirty < rows) {
        int drow = (dirty * tw_) / w;
        if (drow < trows_) trows_ = drow;
    }

    for (; trows_ < tcap_ && ((trows_ + 1) * w) / tw_ <= rows; ++trows_) {
        int y0 = (trows_ * w) / tw_;
        int y1 = ((trows_ + 1) * w) / tw_;
        uint32_t* d = thumb_.data() + static_cast<size_t>(trows_) * tw_;
        for (int x = 0; x < tw_; ++x) {
            int xa = (x * w) / tw_;
            int xb = ((x + 1) * w) / tw_;
            unsigned b = 0, g = 0, r = 0;
            unsigned cnt = static_cast<unsigned>(std::max(1, (xb - xa) * (y1 - y0)));
            for (int y = y0; y < y1; ++y) {
                const uint32_t* row = canvas + static_cast<size_t>(y) * w;
                for (int i = xa; i < xb; ++i) {
                    uint32_t v = row[i];
                    b += v & 0xFF;
                    g += (v >> 8) & 0xFF;
                    r += (v >> 16) & 0xFF;
                }
            }
            d[x] = ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    stitcher_.clearDirtyRow();
}

int ScrollCaptureSession::thumbVisibleFrom(int shown) const {
    StitchView s;
    int trows = 0, tw = 0;
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        s = sv_;
        trows = trows_;
        tw = tw_;
    }
    int from = std::max(0, trows - shown);
    if (trows > shown && s.w > 0 && tw > 0) {
        int curTop = (s.pos * tw) / s.w;
        int curBot = ((s.pos + s.fh) * tw) / s.w;
        int curMid = (curTop + curBot) / 2;
        if (curTop <= shown / 3) {
            from = 0; // 正在顶部向上拼接时，紧贴顶部展示最新画面
        } else if (curBot >= trows - shown / 3) {
            from = trows - shown; // 正在底部向下拼接时，紧贴底部展示最新画面
        } else {
            from = std::clamp(curMid - shown / 2, 0, trows - shown);
        }
    }
    return from;
}

void ScrollCaptureSession::updateHoverPreview() {
    if (!hoverActive_ || !viewHwnd_ || tw_ <= 0) return;
    // hover 要读拼接画布原图，必须先让工作线程停在安全点（有界等待，失败就放弃本次 hover）
    if (!pauseStitcher()) {
        endHover();
        return;
    }
    const int w = stitcher_.width();
    const int h = stitcher_.frameHeight();
    const int rows = stitcher_.rows();
    if (w <= 0 || h <= 0 || rows < h) {
        endHover();
        return;
    }

    RECT rc{};
    GetClientRect(viewHwnd_, &rc);
    const int shown = std::min(trows_, rectH(rc));
    if (shown <= 0) {
        endHover();
        return;
    }
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(viewHwnd_, &pt);
    if (pt.y < 0 || pt.y >= shown) {
        endHover();
        return;
    }

    const int from = thumbVisibleFrom(shown);
    const int thumbRow = from + pt.y;
    const int center = ((2 * thumbRow + 1) * w) / (2 * tw_);
    const int sourceTop = std::clamp(center - h / 2, 0, rows - h);
    if (previewHwnd_ && sourceTop == hoverSourceTop_) return;

    hoverSourceTop_ = sourceTop;
    if (!previewHwnd_) {
        hoverPixels_.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
        previewHwnd_ = createAuxWindow(WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                       screenRc_.left, screenRc_.top, w, h);
        if (!previewHwnd_ || !wdaExclusionOk_) {
            if (previewHwnd_) {
                DestroyWindow(previewHwnd_);
                previewHwnd_ = nullptr;
            }
            hoverPixels_.clear();
            endHover();
            return;
        }
        // 大图预览放在实时缩略图下方，避免全屏内嵌时把 hover 触发源盖住。
        if (viewHwnd_) {
            SetWindowPos(previewHwnd_, viewHwnd_, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    const uint32_t* canvas = stitcher_.canvasData();
    if (!canvas) {
        endHover();
        return;
    }
    std::memcpy(hoverPixels_.data(), canvas + static_cast<size_t>(sourceTop) * w,
                static_cast<size_t>(w) * static_cast<size_t>(h) * sizeof(uint32_t));
    if (!IsWindowVisible(previewHwnd_)) ShowWindow(previewHwnd_, SW_SHOWNOACTIVATE);
    InvalidateRect(previewHwnd_, nullptr, FALSE);
    InvalidateRect(viewHwnd_, nullptr, FALSE);
}

void ScrollCaptureSession::endHover() {
    if (!hoverActive_ && !previewHwnd_) return;
    hoverActive_ = false;
    hoverSourceTop_ = -1;
    resumeStitcher();
    if (previewHwnd_) ShowWindow(previewHwnd_, SW_HIDE);
    if (viewHwnd_) InvalidateRect(viewHwnd_, nullptr, FALSE);
    // 与 snow-shot 一致：先让大图预览完成桌面合成清除，再恢复 WGC，避免旧预览入镜。
    DwmFlush();
    if (wgcPausedForHover_) {
        wgcPausedForHover_ = false;
        if (active_ && wgcMonitor_ && wgcMonitor_->isActive()) wgcMonitor_->resume();
    }
    if (active_ && !readingOcr_ && !ocrBusy_ && barHwnd_) {
        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
        if (autoScroll_) SetTimer(barHwnd_, kTimerAutoScroll, kAutoScrollMs, nullptr);
    }
}

void ScrollCaptureSession::onTick() {
    if (!active_) return;
    if (hoverActive_) {
        return;
    }
    if (readingOcr_) {
        if (!isOcrResultPanelOpen()) {
            readingOcr_ = false;
            setHotkeys(true);
            SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }
        return;
    }

    // 16ms 级即时检测鼠标移出选区：一旦移出立刻停止自动滚动，彻底无抢鼠标感
    if (autoScroll_) {
        POINT cur{};
        GetCursorPos(&cur);
        if (!PtInRect(&screenRc_, cur)) {
            stopAutoScroll();
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }
    }

    // ---- 1) 消费已完成的拼接结果 ----
    // 一次加锁取出完整快照（含 seq 与 wheelDelta），消除两次加锁错位与无锁数据竞争。
    const StitchView s = viewState();
    if (s.seq != consumedSeq_) {
        consumedSeq_ = s.seq;
        const bool advanced = (s.rows != seenRows_) || (s.pos != seenPos_);
        const bool wasFirst = seenFirst_;
        const bool wasLost = seenLost_;
        const bool wasSyncLost = seenSyncLost_;
        const bool wasFull = seenFull_;

        if (!advanced) {
            if (!s.first && s.wheelDelta != 0 && !s.lost && quietTicks_ > 2) {
                // 连续静止帧不再无限积压过期滚轮
                pendingWheelDelta_ = 0;
            }
            ++quietTicks_;
            if (quietTicks_ == kQuietSlowAfter) {
                SetTimer(barHwnd_, kTimerGrab, kTickQuietMs, nullptr);
            }
            ++perfStat().failedFrames;
        } else {
            // 根据真实测得位移用 EMA 标定“每单位滚轮对应像素数”（仅同向有效位移参与更新）
            const int actualDeltaPos = s.pos - seenPos_;
            const int wheelDelta = s.wheelDelta;
            if (wheelDelta != 0 && actualDeltaPos != 0 &&
                ((wheelDelta < 0 && actualDeltaPos > 0) || (wheelDelta > 0 && actualDeltaPos < 0))) {
                double obs = std::clamp(std::abs(static_cast<double>(actualDeltaPos)) /
                                        std::max(1.0, std::abs(static_cast<double>(wheelDelta))),
                                        0.05, 4.0);
                pxPerWheelDelta_ = pxPerWheelCalibrated_ ? (pxPerWheelDelta_ * 0.7 + obs * 0.3) : obs;
                pxPerWheelCalibrated_ = true;
                pendingWheelDelta_ = 0;
            } else if (actualDeltaPos != 0) {
                pendingWheelDelta_ = 0;
            }

            if (quietTicks_ >= kQuietSlowAfter || wasFirst) {
                SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
            }
            quietTicks_ = 0;

            if (s.rows > seenRows_) {
                autoStationaryDelta_ = 0;
                autoStationarySinceMs_ = 0;
                // 仅当画布实际增长 >= 24 行时才补充失配恢复预算，防死循环反复回退（借鉴 SnapCut）
                if (s.rows - autoRecoverBaseRows_ >= 24) {
                    autoRecoverRounds_ = 0;
                    autoRecoverBaseRows_ = s.rows;
                }
            }
        }

        if (autoScroll_) {
            if (s.full) {
                stopAutoScroll();
            } else if (s.lost) {
                if (!autoRecovering_) {
                    if (autoRecoverRounds_ < 2 && autoSignedWheelSent_ < 0) {
                        autoRecovering_ = true;
                        autoRecoverStepsInRound_ = 0;
                        ++autoRecoverRounds_;
                    } else {
                        stopAutoScroll();
                    }
                }
            } else if (autoRecovering_) {
                // 微回退已成功接回原画布，恢复正常向下自动滚动
                autoRecovering_ = false;
                autoRecoverStepsInRound_ = 0;
                autoStationaryDelta_ = 0;
                autoStationarySinceMs_ = 0;
            }
        }

        if (advanced || wasLost != s.lost) {
            if (viewHwnd_) InvalidateRect(viewHwnd_, nullptr, FALSE);
        }
        if (advanced || wasLost != s.lost || wasSyncLost != s.syncLost || wasFull != s.full ||
            wasFirst) {
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }

        seenRows_ = s.rows;
        seenPos_ = s.pos;
        seenLost_ = s.lost;
        seenSyncLost_ = s.syncLost;
        seenFull_ = s.full;
        seenFirst_ = s.first;
    }

    // ---- 2) 抓帧并投给拼接线程，拼接不再占用 UI 线程 ----
    // 自动滚动保留严格闭环背压；手动滚动允许在有界队列未满时持续入队吸收抖动，满队时背压停抓避免空耗拷贝并保帧间连续。
    if (autoScroll_ ? stitchBehind() : frameQueueFull()) return;
    const double perfT0 = perfNowMs();
    const bool frameReady = grabFrame();
    const double perfGrab = perfNowMs() - perfT0;
    // 每次采帧周期完成均释放自动滚动背压预算，保证自动滚动与实际采样节奏严格闭环
    autoStepsSinceFrame_ = 0;
    if (!frameReady) {
        // 抓不到新帧（画面静止）同样计入静默节拍：停手后逐步降频，避免空转
        ++quietTicks_;
        if (quietTicks_ == kQuietSlowAfter) {
            SetTimer(barHwnd_, kTimerGrab, kTickQuietMs, nullptr);
        }
        ++perfStat().failedFrames;
        return;
    }

    const bool tailRefresh = (quietTicks_ == kTailRefreshTick) && !seenFirst_ && !seenLost_;
    if (stitchAsync_) {
        postFrame(tailRefresh);
    } else {
        // 降级：工作线程不可用时退回同步拼接，行为与原实现一致
        const double t0 = perfNowMs();
        const bool scrolling = lastWheelMs_ != 0 && (GetTickCount64() - lastWheelMs_) <= kScrollActiveMs;
        stitcher_.feedFrame(shotBits_, scrolling);
        if (tailRefresh) stitcher_.refreshTail(shotBits_);
        const double stitchMs = perfNowMs() - t0;
        const double t1 = perfNowMs();
        updateThumb();
        const double thumbMs = perfNowMs() - t1;
        {
            std::lock_guard<std::mutex> lk(stitchMx_);
            ++submitSeq_;
            doneSeq_ = submitSeq_;
            refreshViewLocked();
            sv_.seq = doneSeq_;
            sv_.wheelDelta = pendingWheelDelta_;
            lastStitchMs_ = stitchMs;
            lastThumbMs_ = thumbMs;
        }
    }
    perfStat().push(perfGrab, lastStitchMs_, lastThumbMs_);
}

void ScrollCaptureSession::onAutoScrollTick() {
    if (!active_ || !autoScroll_ || readingOcr_ || hoverActive_) return;
    const StitchView s = viewState();   // 拼接结果的只读快照（滞后一帧，节拍仍严格有界）
    if (s.full) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    // 绝不再次拉扯光标：用户一旦把鼠标移出选区（包括移向底部控制条），立即自动停止滚动，彻底杜绝抢鼠标
    POINT cur{};
    GetCursorPos(&cur);
    if (!PtInRect(&screenRc_, cur)) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    // 单调节拍护栏：卡顿迟到后跳过追赶突刺，每拍最多发 1 个微步
    const ULONGLONG now = GetTickCount64();
    if (lastAutoTickMs_ != 0 && now < lastAutoTickMs_ + (kAutoScrollMs / 2)) {
        return;
    }
    lastAutoTickMs_ = now;

    // 失配有限回退恢复分支（每轮最多 3 拍受限反向滚轮，且不超过已下滚总量 + 240 余量）
    if (autoRecovering_) {
        if (!s.lost) {
            autoRecovering_ = false;
            autoRecoverStepsInRound_ = 0;
        } else {
            const int availBack = (-autoSignedWheelSent_) + 240;
            if (autoRecoverStepsInRound_ >= 3 || availBack <= 0) {
                if (autoRecoverRounds_ < 2 && availBack > 0) {
                    ++autoRecoverRounds_;
                    autoRecoverStepsInRound_ = 0;
                } else {
                    stopAutoScroll();
                    InvalidateRect(barHwnd_, nullptr, FALSE);
                    return;
                }
            }
            const int backDelta = std::min(60, availBack);
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(backDelta);
            SendInput(1, &in, sizeof(in));
            autoSignedWheelSent_ += backDelta;
            ++autoRecoverStepsInRound_;
            return;
        }
    }

    if (s.lost) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    // 背压流控：未采样前最多发送 stepLimit 个微步，确保慢电脑/复杂网页绝不滚穿重叠区
    const int fh = s.fh;
    const int stepLimit = std::clamp(fh / 60, 2, 8);
    if (autoStepsSinceFrame_ >= stepLimit) {
        return;
    }

    // 双重触底确认：持续发轮 >= 360 delta 且 >= 450ms 画布无新内容才确认到底自动停止
    if (autoStationarySinceMs_ == 0) {
        autoStationarySinceMs_ = now;
    } else if (autoStationaryDelta_ >= kAutoStationaryMinDelta &&
               now - autoStationarySinceMs_ >= kAutoStationaryMinMs) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    const int microDelta = (fh < 360) ? -18 : ((fh < 720) ? -kAutoWheelMicro : -30);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = static_cast<DWORD>(microDelta);
    SendInput(1, &in, sizeof(in));
    ++autoStepsSinceFrame_;
    autoSignedWheelSent_ += microDelta;
    autoStationaryDelta_ += std::abs(microDelta);
}

RECT ScrollCaptureSession::buttonRect(int idx) const {
    int bw = px(30.0f);
    int gap = px(4.0f);
    int stride = bw + gap;
    int x = barW_ - px(8.0f) - (BtCount - idx) * stride + gap;
    int y = (barH_ - px(28.0f)) / 2;
    return RECT{ x, y, x + bw, y + px(28.0f) };
}

int ScrollCaptureSession::hitButton(POINT pt) const {
    for (int i = 0; i < BtCount; ++i) {
        RECT r = buttonRect(i);
        if (PtInRect(&r, pt)) return i;
    }
    return -1;
}

void ScrollCaptureSession::drawBar(HDC dc) {
    const StitchView s = viewState();
    RECT rc{ 0, 0, barW_, barH_ };
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, barW_, barH_);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(30, 41, 59));
    HBRUSH border = CreateSolidBrush(RGB(71, 85, 105));
    FillRect(mem, &rc, bg);
    FrameRect(mem, &rc, border);
    DeleteObject(bg);
    DeleteObject(border);

    HFONT font = CreateFontW(-px(13.0f), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);

    // 左侧状态文字
    wchar_t status[96]{};
    COLORREF statusCol = RGB(226, 232, 240);
    if (ocrBusy_) {
        lstrcpynW(status, tr(StrId::ScrollStatusOcr), ARRAYSIZE(status));
        statusCol = RGB(56, 189, 248);
    } else if (s.full) {
        swprintf_s(status, tr(StrId::ScrollStatusLimitFmt), s.w, s.rows);
        statusCol = RGB(74, 222, 128);
    } else if (s.syncLost) {
        // 提示优先于长宽比：漏拼后一直显示，直到用户回滚到能重新拼上的位置才恢复尺寸显示
        lstrcpynW(status, tr(StrId::ScrollStatusTooFast), ARRAYSIZE(status));
        statusCol = RGB(251, 191, 36);
    } else if (s.rows <= s.fh) {
        lstrcpynW(status, autoScroll_ ? tr(StrId::ScrollStatusAuto) : tr(StrId::ScrollStatusManual), ARRAYSIZE(status));
        statusCol = RGB(148, 163, 184);
    } else {
        swprintf_s(status, L"%d × %d%s", s.w, s.rows, autoScroll_ ? tr(StrId::ScrollStatusAutoSuffix) : L"");
    }
    SetTextColor(mem, statusCol);
    RECT textRc{ px(10.0f), 0, buttonRect(0).left - px(6.0f), barH_ };
    DrawTextW(mem, status, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    const wchar_t* labels[BtCount] = {
        tr(StrId::GlyphScrollAuto), tr(StrId::GlyphOcr), tr(StrId::GlyphPin),
        tr(StrId::GlyphSave), L"✕", L"✓"
    };
    for (int i = 0; i < BtCount; ++i) {
        RECT br = buttonRect(i);
        bool active = (i == BtAuto && autoScroll_) || (i == BtOcr && (readingOcr_ || ocrBusy_));
        if (active || i == downBtn_ || i == hoverBtn_) {
            COLORREF fillCol = active ? RGB(2, 132, 199) : RGB(51, 65, 85);
            HBRUSH hbr = CreateSolidBrush(fillCol);
            FillRect(mem, &br, hbr);
            DeleteObject(hbr);
        }
        COLORREF fg = RGB(241, 245, 249);
        if (i == BtOk) fg = RGB(74, 222, 128);
        else if (i == BtCancel) fg = RGB(248, 113, 113);
        SetTextColor(mem, fg);
        DrawTextW(mem, labels[i], -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    SelectObject(mem, oldFont);
    DeleteObject(font);

    BitBlt(dc, 0, 0, barW_, barH_, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void ScrollCaptureSession::drawView(HDC dc) {
    RECT rc{};
    GetClientRect(viewHwnd_, &rc);
    int vh = rectH(rc);

    int tw = 0, trows = 0;
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        tw = tw_;
        trows = trows_;
    }
    int shown = std::min(trows, vh);
    int from = thumbVisibleFrom(shown);

    // 缩略图由拼接线程增量写入：持锁拷出可见段，绘制期间不占锁
    std::vector<uint32_t> rowsCopy;
    if (shown > 0 && tw > 0) {
        std::lock_guard<std::mutex> lk(stitchMx_);
        const size_t begin = static_cast<size_t>(from) * static_cast<size_t>(tw);
        const size_t end = begin + static_cast<size_t>(shown) * static_cast<size_t>(tw);
        if (end <= thumb_.size()) rowsCopy.assign(thumb_.begin() + begin, thumb_.begin() + end);
    }
    if (!rowsCopy.empty()) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = tw;
        bi.bmiHeader.biHeight = -shown;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(tw), static_cast<DWORD>(shown),
                          0, 0, 0, static_cast<UINT>(shown),
                          rowsCopy.data(), &bi, DIB_RGB_COLORS);
    }

    RECT rest{ 0, shown, rc.right, rc.bottom };
    HBRUSH dark = CreateSolidBrush(RGB(30, 41, 59));
    FillRect(dc, &rest, dark);
    DeleteObject(dark);

    HBRUSH accent = CreateSolidBrush(RGB(56, 189, 248));
    FrameRect(dc, &rc, accent);
    const StitchView s = viewState();
    if (!s.lost && shown > 0 && s.w > 0) {
        RECT now{
            0,
            (s.pos * tw) / s.w - from,
            rc.right,
            ((s.pos + s.fh) * tw) / s.w - from
        };
        now.top = std::max<LONG>(now.top, 0);
        now.bottom = std::min<LONG>(now.bottom, std::max(shown, 1));
        if (now.bottom > now.top) {
            FrameRect(dc, &now, accent);
            InflateRect(&now, -1, -1);
            if (now.bottom > now.top) FrameRect(dc, &now, accent);
        }
    }
    if (hoverActive_ && hoverSourceTop_ >= 0 && shown > 0 && s.w > 0) {
        RECT hover{
            0,
            (hoverSourceTop_ * tw) / s.w - from,
            rc.right,
            ((hoverSourceTop_ + s.fh) * tw) / s.w - from
        };
        hover.top = std::max<LONG>(hover.top, 0);
        hover.bottom = std::min<LONG>(hover.bottom, shown);
        if (hover.bottom > hover.top) {
            FrameRect(dc, &hover, accent);
            InflateRect(&hover, -1, -1);
            if (hover.bottom > hover.top) FrameRect(dc, &hover, accent);
        }
    }
    DeleteObject(accent);
}


void ScrollCaptureSession::triggerOcrOnLong() {
    if (ocrBusy_) return;
    if (readingOcr_) {
        closeOcrResultPanel();
        readingOcr_ = false;
        setHotkeys(true);
        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    // 读拼接画布前先让工作线程停在安全点，快照完成后立即恢复采集
    if (!pauseStitcher()) return;
    int prevRows = stitcher_.rows();
    stitcher_.finish();
    ImageBuffer img = stitcher_.snapshotImage();
    stitcher_.truncateRows(prevRows);
    {
        std::lock_guard<std::mutex> lk(stitchMx_);
        refreshViewLocked();
    }
    resumeStitcher();
    if (img.empty()) return;

    autoScroll_ = false;
    KillTimer(barHwnd_, kTimerAutoScroll);
    ocrBusy_ = true;
    uint32_t seq = ++ocrSeq_;
    HWND target = barHwnd_;
    float dpi = dpi_;
    InvalidateRect(barHwnd_, nullptr, FALSE);

    std::thread([img = std::move(img), dpi, seq, target]() mutable {
        auto* res = new OcrResult(OcrClient::instance().recognize(img, dpi));
        if (!PostMessageW(target, WM_SCROLL_OCR_DONE, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(res))) {
            delete res;
        }
    }).detach();
}

void ScrollCaptureSession::handleButton(int idx) {
    endHover();
    if (idx == BtCancel) {
        cancel();
        return;
    }
    if (idx == BtAuto) {
        if (!autoScroll_) {
            autoScroll_ = true;
            autoRecovering_ = false;
            autoStepsSinceFrame_ = 0;
            autoStationaryDelta_ = 0;
            autoStationarySinceMs_ = 0;
            lastAutoTickMs_ = 0;
            autoSignedWheelSent_ = 0;
            autoRecoverRounds_ = 0;
            autoRecoverStepsInRound_ = 0;
            autoRecoverBaseRows_ = viewState().rows;
            // 点击开启后把光标停到选区右下角内缩 10px 的固定点并马上起滚，避开内容中央
            hoverBtn_ = downBtn_ = -1;
            const int inset = px(10.0f);
            POINT anchor{ screenRc_.right - inset, screenRc_.bottom - inset };
            SetCursorPos(anchor.x, anchor.y);
            SetTimer(barHwnd_, kTimerAutoScroll, kAutoScrollMs, nullptr);
            onAutoScrollTick();
        } else {
            stopAutoScroll();
        }
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    if (idx == BtOcr) {
        triggerOcrOnLong();
        return;
    }

    const StitchView before = viewState();
    if (before.first || before.rows <= 0) {
        cancel();
        return;
    }

    autoScroll_ = false;
    KillTimer(barHwnd_, kTimerGrab);
    KillTimer(barHwnd_, kTimerAutoScroll);
    if (readingOcr_) {
        closeOcrResultPanel();
        readingOcr_ = false;
    }

    if (!pauseStitcher()) {   // 停不到安全点就放弃本次导出，绝不拿半成品
        cancel();
        return;
    }
    int prevRows = stitcher_.rows();
    stitcher_.finish();
    ImageBuffer img = stitcher_.snapshotImage();

    if (idx == BtSave) {
        for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
            if (wnd) ShowWindow(wnd, SW_HIDE);
        }
        setHotkeys(false);
        std::wstring savedPath;
        bool picked = pickSaveImagePath(ownerMsgHwnd_, savedPath);
        if (!active_) return;
        if (picked) {
            auto histFn = cb_.onRecordHistory;
            HWND owner = ownerMsgHwnd_;
            std::wstring fmtTpl = tr(StrId::ScrollSavedFmt);
            // 立刻关闭长截图浮窗，PNG 编码写盘与收藏夹写入均由后台 I/O 队列异步完成（零卡顿）
            cancel();

            auto sharedImg = std::make_shared<ImageBuffer>(std::move(img));
            enqueueBackgroundIo([sharedImg, savedPath, owner, fmtTpl]() {
                if (saveImageToFile(savedPath, *sharedImg) && owner) {
                    wchar_t nbuf[512]{};
                    swprintf_s(nbuf, fmtTpl.c_str(), savedPath.c_str());
                    auto* msg = new std::wstring(nbuf);
                    if (!PostMessageW(owner, WM_ASYNC_NOTIFY, 0, reinterpret_cast<LPARAM>(msg))) {
                        delete msg;
                    }
                }
            });
            if (histFn) histFn(*sharedImg, L"长截图");
        } else {
            stitcher_.truncateRows(prevRows);
            {
                std::lock_guard<std::mutex> lk(stitchMx_);
                refreshViewLocked();
            }
            resumeStitcher();
            for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
                if (wnd) ShowWindow(wnd, SW_SHOWNOACTIVATE);
            }
            setHotkeys(true);
            quietTicks_ = 0;
            SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
        }
        return;
    }

    if (idx == BtPin) {
        auto pinFn = cb_.onPin;
        auto histFn = cb_.onRecordHistory;
        POINT pt{ screenRc_.left, screenRc_.top };
        cancel();
        if (histFn) histFn(img, L"长截图");
        if (pinFn) pinFn(img, pt);
        return;
    }

    // BtOk：复制到剪贴板 + 写入历史记录
    const bool copied = copyImageToClipboard(ownerMsgHwnd_, img);
    auto histFn = cb_.onRecordHistory;
    auto notifyFn = cb_.onNotify;
    cancel();
    if (histFn) histFn(img, L"长截图");
    if (notifyFn) {
        if (copied) {
            wchar_t msg[96]{};
            swprintf_s(msg, tr(StrId::ScrollCopiedFmt), img.width, img.height);
            notifyFn(kAppName, msg);
        } else {
            notifyFn(kAppName, L"复制到剪贴板失败，可能被其他程序占用");
        }
    }
}

LRESULT CALLBACK ScrollCaptureSession::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ScrollCaptureSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<ScrollCaptureSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScrollCaptureSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT ScrollCaptureSession::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;

    if (hwnd == frameHwnd_) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            HBRUSH br = CreateSolidBrush(RGB(56, 189, 248));
            FillRect(dc, &ps.rcPaint, br);
            DeleteObject(br);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (hwnd == previewHwnd_) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            const StitchView s = viewState();
            if (!hoverPixels_.empty() && s.w > 0 && s.fh > 0) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = s.w;
                bi.bmiHeader.biHeight = -s.fh;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(s.w),
                                  static_cast<DWORD>(s.fh),
                                  0, 0, 0, static_cast<UINT>(s.fh),
                                  hoverPixels_.data(), &bi, DIB_RGB_COLORS);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (hwnd == viewHwnd_) {
        if (msg == WM_MOUSEMOVE) {
            const StitchView s = viewState();
            if (!active_ || readingOcr_ || ocrBusy_ || s.rows <= s.fh) {
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (!hoverActive_) {
                KillTimer(barHwnd_, kTimerGrab);
                KillTimer(barHwnd_, kTimerAutoScroll);
                if (wgcMonitor_ && wgcMonitor_->isActive()) {
                    if (!wgcMonitor_->pause()) {
                        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
                        if (autoScroll_) SetTimer(barHwnd_, kTimerAutoScroll, kAutoScrollMs, nullptr);
                        return DefWindowProcW(hwnd, msg, wp, lp);
                    }
                    wgcPausedForHover_ = true;
                }
                hoverActive_ = true;
            }
            updateHoverPreview();
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        if (msg == WM_MOUSELEAVE) {
            endHover();
            return 0;
        }
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            drawView(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (hwnd != barHwnd_ || !active_) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        drawBar(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerGrab) onTick();
        else if (wp == kTimerAutoScroll) onAutoScrollTick();
        return 0;

    case WM_HOTKEY:
        handleButton(wp == kHkDone ? BtOk : BtCancel);
        return 0;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitButton(pt);
        if (hit != hoverBtn_) {
            hoverBtn_ = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        hoverBtn_ = downBtn_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        downBtn_ = hitButton(pt);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitButton(pt);
        int was = downBtn_;
        downBtn_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == was) {
            handleButton(hit);
        }
        return 0;
    }
    case WM_SCROLL_WHEEL_WAKE: {
        wheelWakePosted_.store(false, std::memory_order_release);
        if (active_ && !hoverActive_ && !readingOcr_ && quietTicks_ >= kQuietSlowAfter) {
            quietTicks_ = 0;
            SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
            onTick();
        }
        return 0;
    }
    case WM_SCROLL_OCR_DONE: {
        auto* res = reinterpret_cast<OcrResult*>(lp);
        if (!res) return 0;
        if (static_cast<uint32_t>(wp) != ocrSeq_) {
            delete res;
            return 0;
        }
        ocrBusy_ = false;
        if (res->ok && !res->lines.empty()) {
            readingOcr_ = true;
            setHotkeys(false);
            RECT anchorRc = screenRc_;
            if (viewHwnd_) {
                // 预览可能已被 clamp 进选区内部，按实际窗口矩形取包围盒，避免把面板推向屏外
                RECT viewRc{};
                if (GetWindowRect(viewHwnd_, &viewRc)) {
                    anchorRc.left = std::min(anchorRc.left, viewRc.left);
                    anchorRc.top = std::min(anchorRc.top, viewRc.top);
                    anchorRc.right = std::max(anchorRc.right, viewRc.right);
                    anchorRc.bottom = std::max(anchorRc.bottom, viewRc.bottom);
                }
            }
            showOcrResultPanel(hInst_, barHwnd_, *res, anchorRc, false, [this]() {
                if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ScrollOcrCopied));
                cancel();
            });
            SetTimer(barHwnd_, kTimerGrab, 250, nullptr);
        } else if (cb_.onNotify) {
            cb_.onNotify(kAppName, res->error.empty() ? tr(StrId::OcrStatusEmpty) : res->error.c_str());
        }
        delete res;
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ==================== CLI 拼接自测 ====================
// 只验证 snow-shot 内核的机制不退化：三态决策、只追加尾部 band、视口状态机、
// 顶部固定横幅不重复。不再把合成用例冒充真实页面的验收标准。

int runScrollSelfTestCli() {
    constexpr int W = 480;
    constexpr int H = 400;
    constexpr int HDR = 32;
    constexpr int BODY_H = 1600;
    constexpr int VIEW = H - HDR;
    constexpr int MAXOFF = BODY_H - VIEW;
    constexpr int EXPECTED = HDR + BODY_H;
    constexpr uint32_t kBanner      = 0xFF1B5E20u; // 深绿固定横幅（首帧常态）
    constexpr uint32_t kBannerFlash = 0xFF66BB6Au; // 闪烁态亮绿
    constexpr uint32_t kBubble      = 0xFFD32F2Fu; // 中部吸附块
    constexpr uint32_t kBubbleFlash = 0xFF8E24AAu;
    constexpr int FLOOR_H = 560;

    // 论坛楼层式素材：周期楼头 + 按全篇行号变化的正文（避免位移别名）
    std::vector<uint32_t> doc(static_cast<size_t>(W) * BODY_H, 0xFFFFFFFFu);
    for (int y = 0; y < BODY_H; ++y) {
        const int ly = y % FLOOR_H;
        uint32_t* row = doc.data() + static_cast<size_t>(y) * W;
        if (ly < 8) {
            for (int x = 0; x < W; ++x) row[x] = 0xFFE5E7EBu;
            continue;
        }
        if (ly >= 16 && ly < 112) for (int x = 16; x < 112; ++x) row[x] = 0xFF4A90D9u;
        if (ly >= 24 && ly < 40)  for (int x = 128; x < 236; ++x) row[x] = 0xFF374151u;
        if (ly >= 56 && ly < 70)  for (int x = 128; x < 196; ++x) row[x] = 0xFF9CA3AFu;
        if (ly >= 24 && ly < 44)  for (int x = 424; x < 452; ++x) row[x] = 0xFF111827u;
        if (ly >= 120 && ly < 508) {
            const int rel = ly - 120;
            const int inLine = rel % 24;
            if (inLine >= 4 && inLine < 18) {
                const int gl = y / 24;
                const int left = 24 + (gl % 11) * 5;
                const int right = W - 40 - (gl % 7) * 23;
                for (int x = left; x < right; ++x) row[x] = 0xFF1F2937u;
                for (int g = 0; g < 2; ++g) {
                    const int gx = left + 16 +
                        ((gl * (37 + g * 23)) % std::max(1, right - left - 40));
                    for (int x = gx; x < gx + 14 && x < right; ++x) row[x] = 0xFFFFFFFFu;
                }
            }
        }
        if (ly >= 508 && ly < 532) {
            for (int k = 0; k < 3; ++k) {
                const int x0 = 24 + k * 60;
                for (int x = x0; x < x0 + 44; ++x) row[x] = 0xFF6B7280u;
            }
        }
    }

    auto makeFrame = [&](std::vector<uint32_t>& f, int off, uint32_t banner,
                         bool flash, bool bubble) {
        f.assign(static_cast<size_t>(W) * H, 0xFFFFFFFFu);
        for (int y = 0; y < HDR; ++y)
            for (int x = 0; x < W; ++x)
                f[static_cast<size_t>(y) * W + x] = banner;
        std::memcpy(f.data() + static_cast<size_t>(HDR) * W,
                    doc.data() + static_cast<size_t>(off) * W,
                    static_cast<size_t>(VIEW) * W * 4);
        if (bubble) {
            const uint32_t c = flash ? kBubbleFlash : kBubble;
            for (int y = 180; y < 230; ++y)
                for (int x = 180; x < 280; ++x)
                    f[static_cast<size_t>(y) * W + x] = c;
        }
    };

    // 用例 1：纯向下滚动。验证 canvas 高度精确 = 首帧 + 累计位移，正文逐像素 0 误差。
    {
        ScrollStitcher st;
        if (!st.init(W, H)) return 10;
        std::vector<uint32_t> f;
        for (int off = 0;; off += 110) {
            const int cur = std::min(off, MAXOFF);
            makeFrame(f, cur, kBanner, false, false);
            st.feedFrame(f.data());
            if (cur == MAXOFF) break;
        }
        st.finish();
        if (st.rows() != EXPECTED) {
            std::printf("[snow-1] rows=%d expected=%d\n", st.rows(), EXPECTED);
            return 11;
        }
        ImageBuffer o = st.snapshotImage();
        const auto* p = reinterpret_cast<const uint32_t*>(o.pixels.data());
        for (int y = 0; y < BODY_H; ++y) {
            if (std::memcmp(p + static_cast<size_t>(HDR + y) * W,
                            doc.data() + static_cast<size_t>(y) * W,
                            static_cast<size_t>(W) * 4) != 0) {
                std::printf("[snow-1] body mismatch at y=%d\n", y);
                return 12;
            }
        }
        std::printf("[snow-1] OK rows=%d\n", st.rows());
    }

    // 用例 2：顶部横幅闪烁 + 中部吸附块闪烁且固定在同一屏幕坐标。
    // 成功标准：横幅只在长图最顶部保留一次，正文区不出现任何横幅色。
    {
        ScrollStitcher st;
        if (!st.init(W, H)) return 20;
        std::vector<uint32_t> f;
        for (int off = 0, idx = 0;; off += 110, ++idx) {
            const int cur = std::min(off, MAXOFF);
            const bool flash = (idx >= 2 && idx % 3 == 0);
            makeFrame(f, cur, flash ? kBannerFlash : kBanner, flash, idx > 0);
            st.feedFrame(f.data());
            if (cur == MAXOFF) break;
        }
        st.finish();
        if (st.rows() != EXPECTED) {
            std::printf("[snow-2] rows=%d expected=%d\n", st.rows(), EXPECTED);
            return 21;
        }
        ImageBuffer o = st.snapshotImage();
        const auto* p = reinterpret_cast<const uint32_t*>(o.pixels.data());
        for (int y = 0; y < HDR; ++y) {
            for (int x = 0; x < W; ++x) {
                if (p[static_cast<size_t>(y) * W + x] != kBanner) {
                    std::printf("[snow-2] top banner corrupted at y=%d x=%d\n", y, x);
                    return 22;
                }
            }
        }
        for (int y = HDR; y < EXPECTED; ++y) {
            const uint32_t* row = p + static_cast<size_t>(y) * W;
            for (int x = 0; x < W; ++x) {
                if (row[x] == kBanner || row[x] == kBannerFlash) {
                    std::printf("[snow-2] banner repeated at y=%d x=%d\n", y, x);
                    return 23;
                }
            }
        }
        std::printf("[snow-2] OK rows=%d\n", st.rows());
    }

    // 用例 3：向下滚到底再一路向上滚回顶（Contained / CanvasWindow 分支）。
    // 成功标准：pos 回到 0，画布只增不减。
    {
        ScrollStitcher st;
        if (!st.init(W, H)) return 30;
        std::vector<uint32_t> f;
        for (int off = 0;; off += 110) {
            const int cur = std::min(off, MAXOFF);
            makeFrame(f, cur, kBanner, false, false);
            st.feedFrame(f.data());
            if (cur == MAXOFF) break;
        }
        const int rowsAtBottom = st.rows();
        for (int off = MAXOFF - 110;; off -= 110) {
            const int cur = std::max(0, off);
            makeFrame(f, cur, kBanner, false, false);
            st.feedFrame(f.data());
            if (cur == 0) break;
        }
        st.finish();
        if (st.pos() != 0) {
            std::printf("[snow-3] pos=%d expected=0\n", st.pos());
            return 31;
        }
        if (st.rows() < rowsAtBottom) {
            std::printf("[snow-3] canvas shrank %d -> %d\n", rowsAtBottom, st.rows());
            return 32;
        }
        std::printf("[snow-3] OK rows=%d pos=%d\n", st.rows(), st.pos());
    }

    // 用例 4：连续重复帧（Skip / NoMovement）画布一个像素不动。
    {
        ScrollStitcher st;
        if (!st.init(W, H)) return 40;
        std::vector<uint32_t> f;
        for (int off : {0, 110, 220, 330}) {
            makeFrame(f, off, kBanner, false, false);
            st.feedFrame(f.data());
        }
        const int rowsBefore = st.rows();
        for (int k = 0; k < 6; ++k) st.feedFrame(f.data());
        if (st.rows() != rowsBefore) {
            std::printf("[snow-4] rows changed %d -> %d\n", rowsBefore, st.rows());
            return 41;
        }
        st.finish();
        std::printf("[snow-4] OK rows=%d\n", st.rows());
    }

    // 用例 5：深色代码块素材（大面积近纯黑底板 + 稀疏细亮文字 + 固定侧栏）。
    // 成功标准：黑块页面逐像素拼接，rows 精确等于 首帧 + 正文总高。
    {
        constexpr uint32_t kPage = 0xFF101014u;  // 页面底色
        constexpr uint32_t kPane = 0xFF0D1117u;  // 代码块底板（近纯黑）
        constexpr uint32_t kText = 0xFFC9D1D9u;  // 正文浅灰（细笔画）
        constexpr uint32_t kBar  = 0xFF1F242Du;  // 固定顶栏
        constexpr uint32_t kSide = 0xFF20262Fu;  // 固定侧栏底色
        constexpr uint32_t kSideT= 0xFF8A96A3u;  // 固定侧栏文字
        constexpr int kSideW   = 70;
        constexpr int kLineGap = 40;
        constexpr int kWordGap = 60;

        std::vector<uint32_t> code(static_cast<size_t>(W) * BODY_H, kPage);
        for (int y = 0; y < BODY_H; ++y) {
            uint32_t* row = code.data() + static_cast<size_t>(y) * W;
            for (int x = 20; x < 460; ++x) row[x] = kPane;
            const int line = y / kLineGap;
            const int rel = y - line * kLineGap;
            if (rel < 5 || rel >= 16) continue;       // 行距留出纯黑
            // 短 token + 词间纯黑，模拟真实代码行；1~2px 细笔画
            auto stroke = [&](int x) {
                const unsigned hsh = static_cast<unsigned>(x * 2654435761u + line * 40503u);
                if ((hsh & 3u) == 0u) {
                    if (rel >= 6 && rel < 15) row[x] = kText;
                } else if ((hsh & 7u) == 1u &&
                           rel == 6 + static_cast<int>((hsh >> 4) % 4)) {
                    row[x] = kText;
                    if (x + 1 < 440 && (hsh & 16u)) row[x + 1] = kText;
                }
            };
            int x = 90 + (line % 6) * 5;
            const int end = 440 - (line % 11) * 13;
            while (x < end) {
                const int run = 14 + ((line * 37 + x) % 26);
                for (int k = 0; k < run && x < end; ++k, ++x) stroke(x);
                x += kWordGap;
            }
        }

        ScrollStitcher st;
        if (!st.init(W, H)) return 50;
        std::vector<uint32_t> f;
        for (int off = 0;; off += 110) {
            const int cur = std::min(off, MAXOFF);
            f.assign(static_cast<size_t>(W) * H, kPage);
            for (int y = 0; y < HDR; ++y)
                for (int x = 0; x < W; ++x) f[static_cast<size_t>(y) * W + x] = kBar;
            std::memcpy(f.data() + static_cast<size_t>(HDR) * W,
                        code.data() + static_cast<size_t>(cur) * W,
                        static_cast<size_t>(VIEW) * W * 4);
            // 固定侧栏：每帧内容完全不变（网页 sticky 侧栏）
            for (int y = HDR; y < H; ++y) {
                const int r = y - HDR;
                for (int x = 0; x < kSideW; ++x) {
                    uint32_t c = kSide;
                    if ((r % 14) < 9 && x > 8 && x < kSideW - 16 &&
                        (((x * 7 + r / 14 * 31) % 5) != 0)) c = kSideT;
                    f[static_cast<size_t>(y) * W + x] = c;
                }
            }
            st.feedFrame(f.data());
            if (cur == MAXOFF) break;
        }
        st.finish();
        if (st.rows() != EXPECTED) {
            std::printf("[snow-5] FAIL rows=%d expected=%d\n", st.rows(), EXPECTED);
            return 51;
        }
        ImageBuffer o = st.snapshotImage();
        const auto* p = reinterpret_cast<const uint32_t*>(o.pixels.data());
        // 侧栏是屏幕固定的，画布里那一列被侧栏覆盖，只校验滚动正文区
        for (int y = 0; y < BODY_H; ++y) {
            const uint32_t* got = p + static_cast<size_t>(HDR + y) * W + kSideW;
            const uint32_t* want = code.data() + static_cast<size_t>(y) * W + kSideW;
            if (std::memcmp(got, want, static_cast<size_t>(W - kSideW) * 4) != 0) {
                std::printf("[snow-5] body mismatch at y=%d\n", y);
                return 52;
            }
        }
        std::printf("[snow-5] OK rows=%d\n", st.rows());
    }

    // ---- 真实尺寸（1280x900）拼接回归：确认大画布行数与此前一致 ----
    {
        constexpr int BW = 1280, BH = 900, BBODY = 6000;
        std::vector<uint32_t> page(static_cast<size_t>(BW) * BBODY, 0xFF101014u);
        for (int y = 0; y < BBODY; ++y) {
            uint32_t* row = page.data() + static_cast<size_t>(y) * BW;
            const int line = y / 34;
            const int rel = y - line * 34;
            if (rel < 8 || rel >= 26) continue;
            int x = 120;
            const int end = BW - 260 - (line % 9) * 30;
            int k = 0;
            while (x < end) {
                const int run = 18 + ((line * 31 + k * 17) % 40);
                for (int i = 0; i < run && x < end; ++i, ++x) row[x] = 0xFFC9D1D9u;
                x += 22;
                ++k;
            }
        }
        ScrollStitcher st;
        if (!st.init(BW, BH)) return 60;
        std::vector<uint32_t> f(static_cast<size_t>(BW) * BH);
        for (int off = 0; off + BH <= BBODY; off += 180) {
            f.assign(static_cast<size_t>(BW) * BH, 0xFF101014u);
            std::memcpy(f.data(), page.data() + static_cast<size_t>(off) * BW,
                        static_cast<size_t>(BH) * BW * 4);
            for (int y = 0; y < BH; ++y) {
                uint32_t* row = f.data() + static_cast<size_t>(y) * BW;
                for (int x = BW - 240; x < BW; ++x) row[x] = 0xFF20262Fu;
                if ((y % 16) < 10)
                    for (int x = BW - 220; x < BW - 30; ++x) row[x] = 0xFF8A96A3u;
            }
            st.feedFrame(f.data());
        }
        st.finish();
        std::printf("[bench] rows=%d\n", st.rows());
    }
    return 0;
}

} // namespace yg
