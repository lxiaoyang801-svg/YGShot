// Ported and adapted from MrTangLuyao/sniplite (MIT License)
// PP-OCRv6 Tiny ONNX inference (SSE2, zero OpenCV) + geometric table reconstruction
#include "ocr_engine.h"
#include <emmintrin.h>
#include <intrin.h>
#include <cstring>
#include <thread>
#include <atomic>

namespace yg {

namespace {

// ---- ONNX Runtime minimal C ABI slot bindings (ORT >= 1.12) ----
constexpr uint32_t kOrtApiWanted = 12;

struct OrtApiBase {
    const void* (*GetApi)(uint32_t version);
    const char* (*GetVersionString)();
};

struct OrtStatus;
struct OrtEnv;
struct OrtSession;
struct OrtSessionOptions;
struct OrtMemoryInfo;
struct OrtAllocator;
struct OrtValue;
struct OrtShape;
struct OrtModelMetadata;

enum {
    kOrtLogError = 3,
    kOrtOptimizeAll = 99,
    kOrtArenaAllocator = 1,
    kOrtMemDefault = 0,
    kOrtFloat = 1,
};

#define YG_ORT_FUNCTIONS(X) \
    X(2,   GetErrorMessage, const char*, (const OrtStatus*)) \
    X(3,   CreateEnv, OrtStatus*, (int, const char*, OrtEnv**)) \
    X(7,   CreateSession, OrtStatus*, (const OrtEnv*, const wchar_t*, const OrtSessionOptions*, OrtSession**)) \
    X(9,   Run, OrtStatus*, (OrtSession*, const void*, const char* const*, const OrtValue* const*, size_t, const char* const*, size_t, OrtValue**)) \
    X(10,  CreateSessionOptions, OrtStatus*, (OrtSessionOptions**)) \
    X(23,  SetSessionGraphOptimizationLevel, OrtStatus*, (OrtSessionOptions*, int)) \
    X(24,  SetIntraOpNumThreads, OrtStatus*, (OrtSessionOptions*, int)) \
    X(36,  SessionGetInputName, OrtStatus*, (const OrtSession*, size_t, OrtAllocator*, char**)) \
    X(37,  SessionGetOutputName, OrtStatus*, (const OrtSession*, size_t, OrtAllocator*, char**)) \
    X(49,  CreateTensorWithDataAsOrtValue, OrtStatus*, (const OrtMemoryInfo*, void*, size_t, const int64_t*, size_t, int, OrtValue**)) \
    X(51,  GetTensorMutableData, OrtStatus*, (OrtValue*, void**)) \
    X(61,  GetDimensionsCount, OrtStatus*, (const OrtShape*, size_t*)) \
    X(62,  GetDimensions, OrtStatus*, (const OrtShape*, int64_t*, size_t)) \
    X(65,  GetTensorTypeAndShape, OrtStatus*, (const OrtValue*, OrtShape**)) \
    X(69,  CreateCpuMemoryInfo, OrtStatus*, (int, int, OrtMemoryInfo**)) \
    X(76,  AllocatorFree, OrtStatus*, (OrtAllocator*, void*)) \
    X(78,  GetAllocatorWithDefaultOptions, OrtStatus*, (OrtAllocator**)) \
    X(92,  ReleaseEnv, void, (OrtEnv*)) \
    X(93,  ReleaseStatus, void, (OrtStatus*)) \
    X(94,  ReleaseMemoryInfo, void, (OrtMemoryInfo*)) \
    X(95,  ReleaseSession, void, (OrtSession*)) \
    X(96,  ReleaseValue, void, (OrtValue*)) \
    X(99,  ReleaseShape, void, (OrtShape*)) \
    X(100, ReleaseSessionOptions, void, (OrtSessionOptions*)) \
    X(111, SessionGetModelMetadata, OrtStatus*, (const OrtSession*, OrtModelMetadata**)) \
    X(116, ModelMetadataLookupCustomMetadataMap, OrtStatus*, (const OrtModelMetadata*, OrtAllocator*, const char*, char**)) \
    X(118, ReleaseModelMetadata, void, (OrtModelMetadata*))

struct OrtApiTable {
#define X(slot, name, ret, params) ret(*name) params = nullptr;
    YG_ORT_FUNCTIONS(X)
#undef X
};

void bindOrtApi(OrtApiTable& o, const void* api) {
    auto* const* table = static_cast<void* const*>(api);
#define X(slot, name, ret, params) o.name = reinterpret_cast<ret(*) params>(table[slot]);
    YG_ORT_FUNCTIONS(X)
#undef X
}

inline int ctz64(uint64_t v) {
    unsigned long idx = 0;
    _BitScanForward64(&idx, v);
    return static_cast<int>(idx);
}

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

constexpr float kDetArea   = 600000.0f;
constexpr float kDetCap    = 4000000.0f;
constexpr int   kDetPad    = 16;
constexpr float kDetThresh = 0.3f;
constexpr float kBoxThresh = 0.5f;
constexpr float kBoxGrow   = 1.6f;
constexpr int   kRecH      = 48;
constexpr int   kRecMinW   = 320;
constexpr int   kRecMaxWorkers = 8;
constexpr float kTextScore = 0.5f;
constexpr int   kMaxBoxes  = 4000;
constexpr int   kBandArea  = 1500000;
constexpr int   kBandLap   = 160;

bool findMatchingFile(const std::wstring& dir, const wchar_t* pattern, std::wstring& outPath) {
    std::wstring query = dir + L"\\" + pattern;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(query.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    outPath = dir + L"\\" + fd.cFileName;
    return true;
}

// SSE2 4像素双线性采样 + 归一化 (v / 127.5 - 1)
inline __m128 sampleBilinear(uint32_t p00, uint32_t p01, uint32_t p10, uint32_t p11, int wx, int wy) {
    const __m128i zero = _mm_setzero_si128();
    __m128i wxv = _mm_unpacklo_epi64(_mm_set1_epi16(static_cast<short>(256 - wx)),
                                     _mm_set1_epi16(static_cast<short>(wx)));
    __m128i top = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(p00)),
                                                       _mm_cvtsi32_si128(static_cast<int>(p01))), zero);
    __m128i bot = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(p10)),
                                                       _mm_cvtsi32_si128(static_cast<int>(p11))), zero);
    top = _mm_mullo_epi16(top, wxv);
    bot = _mm_mullo_epi16(bot, wxv);
    top = _mm_srli_epi16(_mm_add_epi16(top, _mm_srli_si128(top, 8)), 8);
    bot = _mm_srli_epi16(_mm_add_epi16(bot, _mm_srli_si128(bot, 8)), 8);
    __m128i v = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(top, bot),
                                             _mm_set1_epi32((wy << 16) | (256 - wy))),
                              _mm_set1_epi32(128));
    return _mm_sub_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(v, 8)), _mm_set1_ps(1.0f / 127.5f)),
                      _mm_set1_ps(1.0f));
}

inline void put3(__m128 v, float* b, float* g, float* r) {
    _mm_store_ss(b, v);
    _mm_store_ss(g, _mm_shuffle_ps(v, v, 1));
    _mm_store_ss(r, _mm_shuffle_ps(v, v, 2));
}

void rowPlanes(const uint32_t* px, int n, float* b, float* g, float* r) {
    const __m128i low = _mm_set1_epi32(255);
    const __m128 scale = _mm_set1_ps(1.0f / 127.5f), one = _mm_set1_ps(1.0f);
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + x));
        _mm_storeu_ps(b + x, _mm_sub_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_and_si128(p, low)), scale), one));
        _mm_storeu_ps(g + x, _mm_sub_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_and_si128(_mm_srli_epi32(p, 8), low)), scale), one));
        _mm_storeu_ps(r + x, _mm_sub_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_and_si128(_mm_srli_epi32(p, 16), low)), scale), one));
    }
    for (; x < n; ++x) {
        uint32_t p = px[x];
        b[x] = static_cast<float>(p & 255) * (1.0f / 127.5f) - 1.0f;
        g[x] = static_cast<float>((p >> 8) & 255) * (1.0f / 127.5f) - 1.0f;
        r[x] = static_cast<float>((p >> 16) & 255) * (1.0f / 127.5f) - 1.0f;
    }
}

void resizeMap(int n, int sn, int* at, int* weight) {
    float step = static_cast<float>(sn) / static_cast<float>(n);
    for (int i = 0; i < n; ++i) {
        float s = (static_cast<float>(i) + 0.5f) * step - 0.5f;
        if (s < 0.0f) s = 0.0f;
        at[i] = std::min(static_cast<int>(s), sn - 1);
        weight[i] = (at[i] + 1 < sn) ? static_cast<int>((s - static_cast<float>(static_cast<int>(s))) * 256.0f) : 0;
    }
}

struct DetBox {
    int l, t, r, b;
    float score;
    bool rotated = false; // 倾斜角 > 2° 时启用旋转最小外接矩形拉正裁图
    float cx = 0.0f;
    float cy = 0.0f;
    float rw = 0.0f;      // 沿文本阅读方向 u 的长度（原图坐标，已 unclip）
    float rh = 0.0f;      // 沿行高法向 v 的高度（原图坐标，已 unclip）
    float ux = 1.0f;
    float uy = 0.0f;
    float vx = 0.0f;
    float vy = 1.0f;
};

struct DetInput {
    std::vector<float> tensor;
    int W = 0, H = 0;
    int sw = 0, sh = 0;
    float scale = 1.0f;
};

float computeDetScale(int w, int h, float dpiScale) {
    float area = static_cast<float>(w) * static_cast<float>(h);
    float s = 1.0f;
    float least = (dpiScale > 1.0f) ? (1.0f / dpiScale) : 1.0f;
    if (area > kDetArea) {
        s = std::sqrt(kDetArea / area);
        if (s < least) s = least;
        if (area * s * s > kDetCap) s = std::sqrt(kDetCap / area);
    } else {
        // 小图自动上采样送检（参考 SnowAir）：常规 100%~125% DPI 屏显小字在 1x 下
        // 容易丢行首“一”或细字母，长边不足 960 时最高放大至 2x（同时限制面积上限）
        int longSide = std::max(w, h);
        if (longSide > 0 && longSide < 960 && area < 300000.0f) {
            float up = std::min(2.0f, 960.0f / static_cast<float>(longSide));
            float maxUpByArea = std::sqrt(900000.0f / std::max(area, 1.0f));
            s = std::clamp(std::min(up, maxUpByArea), 1.0f, 2.0f);
        }
    }
    return s;
}

inline void bicubicWeights(float t, float w[4]) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    w[0] = -0.5f * t3 + t2 - 0.5f * t;
    w[1] =  1.5f * t3 - 2.5f * t2 + 1.0f;
    w[2] = -1.5f * t3 + 2.0f * t2 + 0.5f * t;
    w[3] =  0.5f * t3 - 0.5f * t2;
}

void buildDetInput(const uint32_t* px, int stride, int w, int h, float scale, DetInput& d) {
    d.scale = scale;
    const bool downscale = (scale < 1.0f - 1e-3f);
    const bool upscale   = (scale > 1.0f + 1e-3f);
    d.sw = (downscale || upscale) ? std::max(1, static_cast<int>(w * scale + 0.5f)) : w;
    d.sh = (downscale || upscale) ? std::max(1, static_cast<int>(h * scale + 0.5f)) : h;
    d.W = (d.sw + 2 * kDetPad + 31) & ~31;
    d.H = (d.sh + 2 * kDetPad + 31) & ~31;
    const size_t plane = static_cast<size_t>(d.W) * d.H;
    d.tensor.resize(plane * 3);

    if (upscale) {
        // 小图上采样使用分离式 Catmull-Rom Bicubic：保留 1px 细笔画（如“一”）对比度
        const float normScale = 1.0f / 127.5f;
        const float stepX = static_cast<float>(w) / static_cast<float>(d.sw);
        const float stepY = static_cast<float>(h) / static_cast<float>(d.sh);

        struct Tap4 { int idx[4]; float w[4]; };
        std::vector<Tap4> xTaps(static_cast<size_t>(d.sw));
        for (int x = 0; x < d.sw; ++x) {
            float sx = (static_cast<float>(x) + 0.5f) * stepX - 0.5f;
            int ix = static_cast<int>(std::floor(sx));
            float fx = sx - static_cast<float>(ix);
            bicubicWeights(fx, xTaps[x].w);
            for (int k = 0; k < 4; ++k) xTaps[x].idx[k] = std::clamp(ix + k - 1, 0, w - 1);
        }

        // 第 1 遍：水平 Bicubic + 归一化到 [-1, 1]，布局 [h][d.sw][3(BGR)]
        std::vector<float> tmp(static_cast<size_t>(h) * d.sw * 3);
        for (int y = 0; y < h; ++y) {
            const uint32_t* srcRow = px + static_cast<size_t>(y) * stride;
            float* dstRow = tmp.data() + static_cast<size_t>(y) * d.sw * 3;
            for (int x = 0; x < d.sw; ++x) {
                const Tap4& tp = xTaps[x];
                float vb = 0.0f, vg = 0.0f, vr = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    uint32_t c = srcRow[tp.idx[k]];
                    float wt = tp.w[k];
                    vb += static_cast<float>(c & 255u) * wt;
                    vg += static_cast<float>((c >> 8) & 255u) * wt;
                    vr += static_cast<float>((c >> 16) & 255u) * wt;
                }
                dstRow[x * 3 + 0] = std::clamp(vb * normScale - 1.0f, -1.0f, 1.0f);
                dstRow[x * 3 + 1] = std::clamp(vg * normScale - 1.0f, -1.0f, 1.0f);
                dstRow[x * 3 + 2] = std::clamp(vr * normScale - 1.0f, -1.0f, 1.0f);
            }
        }

        // 第 2 遍：垂直 Bicubic 写入 3 平面张量
        for (int y = 0; y < d.sh; ++y) {
            float sy = (static_cast<float>(y) + 0.5f) * stepY - 0.5f;
            int iy = static_cast<int>(std::floor(sy));
            float fy = sy - static_cast<float>(iy);
            float wy[4]{};
            bicubicWeights(fy, wy);
            const float* r0 = tmp.data() + static_cast<size_t>(std::clamp(iy - 1, 0, h - 1)) * d.sw * 3;
            const float* r1 = tmp.data() + static_cast<size_t>(std::clamp(iy + 0, 0, h - 1)) * d.sw * 3;
            const float* r2 = tmp.data() + static_cast<size_t>(std::clamp(iy + 1, 0, h - 1)) * d.sw * 3;
            const float* r3 = tmp.data() + static_cast<size_t>(std::clamp(iy + 2, 0, h - 1)) * d.sw * 3;

            float* b = d.tensor.data() + static_cast<size_t>(y + kDetPad) * d.W + kDetPad;
            float* g = b + plane;
            float* r = g + plane;
            for (int x = 0; x < d.sw; ++x) {
                int o = x * 3;
                b[x] = std::clamp(r0[o + 0] * wy[0] + r1[o + 0] * wy[1] + r2[o + 0] * wy[2] + r3[o + 0] * wy[3], -1.0f, 1.0f);
                g[x] = std::clamp(r0[o + 1] * wy[0] + r1[o + 1] * wy[1] + r2[o + 1] * wy[2] + r3[o + 1] * wy[3], -1.0f, 1.0f);
                r[x] = std::clamp(r0[o + 2] * wy[0] + r1[o + 2] * wy[1] + r2[o + 2] * wy[2] + r3[o + 2] * wy[3], -1.0f, 1.0f);
            }
            for (float* p : { b, g, r }) {
                for (int x = -kDetPad; x < 0; ++x) p[x] = p[0];
                for (int x = d.sw; x < d.W - kDetPad; ++x) p[x] = p[d.sw - 1];
            }
        }
    } else {
        std::vector<int> xmap;
        if (downscale) {
            xmap.resize(static_cast<size_t>(d.sw) * 2);
            resizeMap(d.sw, w, xmap.data(), xmap.data() + d.sw);
        }

        const float step = static_cast<float>(h) / static_cast<float>(d.sh);
        for (int y = 0; y < d.sh; ++y) {
            float* b = d.tensor.data() + static_cast<size_t>(y + kDetPad) * d.W + kDetPad;
            float* g = b + plane;
            float* r = g + plane;
            if (downscale) {
                float s = (static_cast<float>(y) + 0.5f) * step - 0.5f;
                if (s < 0.0f) s = 0.0f;
                int y0 = std::min(static_cast<int>(s), h - 1);
                int wy = (y0 + 1 < h) ? static_cast<int>((s - static_cast<float>(static_cast<int>(s))) * 256.0f) : 0;
                const uint32_t* a = px + static_cast<size_t>(y0) * stride;
                const uint32_t* c = px + static_cast<size_t>(std::min(y0 + 1, h - 1)) * stride;
                const int* xi = xmap.data();
                const int* xw = xmap.data() + d.sw;
                for (int x = 0; x < d.sw; ++x) {
                    int x0 = xi[x], x1 = std::min(x0 + 1, w - 1);
                    put3(sampleBilinear(a[x0], a[x1], c[x0], c[x1], xw[x], wy), b + x, g + x, r + x);
                }
            } else {
                rowPlanes(px + static_cast<size_t>(y) * stride, w, b, g, r);
            }
            for (float* p : { b, g, r }) {
                for (int x = -kDetPad; x < 0; ++x) p[x] = p[0];
                for (int x = d.sw; x < d.W - kDetPad; ++x) p[x] = p[d.sw - 1];
            }
        }
    }
    for (int c = 0; c < 3; ++c) {
        float* p = d.tensor.data() + plane * c;
        for (int y = 0; y < kDetPad; ++y) {
            std::memcpy(p + static_cast<size_t>(y) * d.W,
                        p + static_cast<size_t>(kDetPad) * d.W, static_cast<size_t>(d.W) * sizeof(float));
        }
        for (int y = kDetPad + d.sh; y < d.H; ++y) {
            std::memcpy(p + static_cast<size_t>(y) * d.W,
                        p + static_cast<size_t>(kDetPad + d.sh - 1) * d.W, static_cast<size_t>(d.W) * sizeof(float));
        }
    }
}

struct Run {
    int x0, x1, y;
    int up;
    int l, r, b;
};

int runRoot(std::vector<Run>& runs, int i) {
    while (runs[i].up != i) {
        runs[i].up = runs[runs[i].up].up;
        i = runs[i].up;
    }
    return i;
}

std::vector<DetBox> extractDetBoxes(const float* p, const DetInput& d, int w, int h) {
    const int W = d.W, H = d.H;
    const int nw = W / 64 + 1;
    std::vector<uint64_t> bits(static_cast<size_t>(nw) * 3, 0);
    uint64_t* cur  = bits.data();
    uint64_t* prev = bits.data() + nw;
    uint64_t* wide = bits.data() + nw * 2;

    std::vector<Run> runs;
    runs.reserve(4096);
    int above = 0, aboveEnd = 0;
    const __m128 thresh = _mm_set1_ps(kDetThresh);

    for (int y = 0; y < H; ++y) {
        const float* row = p + static_cast<size_t>(y) * W;
        for (int x = 0, k = 0; x < W; x += 64, ++k) {
            uint64_t v = 0;
            for (int i = 0; i < 64 && x + i < W; i += 4) {
                v |= static_cast<uint64_t>(_mm_movemask_ps(_mm_cmpgt_ps(_mm_loadu_ps(row + x + i), thresh))) << i;
            }
            cur[k] = v;
        }
        uint64_t carry = 0, any = 0;
        for (int k = 0; k < nw; ++k) {
            uint64_t v = cur[k] | prev[k];
            wide[k] = v | (v << 1) | carry;
            carry = v >> 63;
            any |= wide[k];
        }
        if ((W & 63) != 0) {
            wide[nw - 1] &= (uint64_t(1) << (W & 63)) - 1;
        } else {
            wide[nw - 1] = 0;
        }

        int first = static_cast<int>(runs.size());
        if (any) {
            uint64_t left = 0;
            for (int k = 0; k < nw; ++k) {
                uint64_t v = wide[k];
                uint64_t starts = v & ~((v << 1) | left);
                left = v >> 63;
                for (; starts; starts &= starts - 1) {
                    int idx = static_cast<int>(runs.size());
                    int x0 = k * 64 + ctz64(starts);
                    runs.push_back(Run{ x0, x0, y, idx, x0, x0, y });
                }
            }
            int at = first;
            for (int k = 0; k < nw; ++k) {
                uint64_t v = wide[k];
                uint64_t right = (k + 1 < nw) ? (wide[k + 1] << 63) : 0;
                uint64_t ends = v & ~((v >> 1) | right);
                for (; ends; ends &= ends - 1) {
                    Run& q = runs[at++];
                    q.x1 = k * 64 + ctz64(ends);
                    q.l = q.x0; q.r = q.x1; q.b = y;
                }
            }
            const int nrun = static_cast<int>(runs.size());
            for (int i = above, j = first; i < aboveEnd && j < nrun;) {
                if (runs[j].x0 <= runs[i].x1 + 1 && runs[i].x0 <= runs[j].x1 + 1) {
                    int a = runRoot(runs, i);
                    int b = runRoot(runs, j);
                    if (a != b) {
                        int keep = std::min(a, b), gone = std::max(a, b);
                        runs[gone].up = keep;
                        runs[keep].l = std::min(runs[keep].l, runs[gone].l);
                        runs[keep].r = std::max(runs[keep].r, runs[gone].r);
                        runs[keep].b = std::max(runs[keep].b, runs[gone].b);
                    }
                }
                if (runs[i].x1 < runs[j].x1) ++i; else ++j;
            }
        }
        above = first;
        aboveEnd = static_cast<int>(runs.size());
        std::swap(cur, prev);
    }

    // 按并查集根节点聚合每个连通域的水平段端点（凸包顶点必为每行最左/最右端点）
    struct Pt2f {
        float x, y;
    };
    struct CompData {
        std::vector<Pt2f> pts;
    };
    std::vector<int> rootToComp(runs.size(), -1);
    std::vector<int> compRoots;
    std::vector<CompData> comps;
    for (int i = 0; i < static_cast<int>(runs.size()); ++i) {
        if (runs[i].up == i) {
            int bw = runs[i].r - runs[i].l;
            int bh = runs[i].b - runs[i].y;
            if (std::min(bw, bh) < 3) continue;
            rootToComp[i] = static_cast<int>(comps.size());
            compRoots.push_back(i);
            comps.emplace_back();
        }
    }
    for (int i = 0; i < static_cast<int>(runs.size()); ++i) {
        int r = runRoot(runs, i);
        int ci = rootToComp[r];
        if (ci < 0) continue;
        auto& pts = comps[ci].pts;
        const Run& seg = runs[i];
        pts.push_back(Pt2f{ static_cast<float>(seg.x0), static_cast<float>(seg.y) });
        if (seg.x1 > seg.x0) {
            pts.push_back(Pt2f{ static_cast<float>(seg.x1), static_cast<float>(seg.y) });
        }
    }

    auto cross2 = [](const Pt2f& o, const Pt2f& a, const Pt2f& b) -> float {
        return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
    };

    auto buildConvexHull = [&](std::vector<Pt2f>& pts) -> std::vector<Pt2f> {
        if (pts.size() <= 3) return pts;
        std::sort(pts.begin(), pts.end(), [](const Pt2f& a, const Pt2f& b) {
            return (a.x != b.x) ? (a.x < b.x) : (a.y < b.y);
        });
        std::vector<Pt2f> hull;
        hull.reserve(pts.size() * 2);
        for (const auto& pt : pts) {
            while (hull.size() >= 2 && cross2(hull[hull.size() - 2], hull.back(), pt) <= 0.0f) {
                hull.pop_back();
            }
            hull.push_back(pt);
        }
        size_t lowerSz = hull.size();
        for (int k = static_cast<int>(pts.size()) - 2; k >= 0; --k) {
            const auto& pt = pts[k];
            while (hull.size() > lowerSz && cross2(hull[hull.size() - 2], hull.back(), pt) <= 0.0f) {
                hull.pop_back();
            }
            hull.push_back(pt);
        }
        if (hull.size() > 1) hull.pop_back();
        return hull;
    };

    std::vector<DetBox> out;
    const float inv = 1.0f / d.scale;
    for (size_t ci = 0; ci < comps.size() && static_cast<int>(out.size()) < kMaxBoxes; ++ci) {
        const Run& q = runs[compRoots[ci]];
        int x0 = q.l, x1 = q.r, y0 = q.y, y1 = q.b;
        int bw = x1 - x0, bh = y1 - y0;

        // 1. 凸包 + 最小面积旋转外接矩形（minAreaRect），解决倾斜文字轴对齐面积暴涨误杀问题
        std::vector<Pt2f> hull = buildConvexHull(comps[ci].pts);
        float bestArea = static_cast<float>(bw + 1) * static_cast<float>(bh + 1) * 2.0f;
        float bestUx = 1.0f, bestUy = 0.0f, bestVx = 0.0f, bestVy = 1.0f;
        float bestMinU = static_cast<float>(x0), bestMaxU = static_cast<float>(x1);
        float bestMinV = static_cast<float>(y0), bestMaxV = static_cast<float>(y1);

        const size_t m = hull.size();
        if (m >= 3) {
            for (size_t e = 0; e < m; ++e) {
                const Pt2f& a = hull[e];
                const Pt2f& b = hull[(e + 1) % m];
                float dx = b.x - a.x, dy = b.y - a.y;
                float len = std::hypot(dx, dy);
                if (len < 1e-4f) continue;
                float ux = dx / len, uy = dy / len;
                float vx = -uy, vy = ux;
                float mnU = 1e30f, mxU = -1e30f, mnV = 1e30f, mxV = -1e30f;
                for (size_t k = 0; k < m; ++k) {
                    float pu = hull[k].x * ux + hull[k].y * uy;
                    float pv = hull[k].x * vx + hull[k].y * vy;
                    if (pu < mnU) mnU = pu;
                    if (pu > mxU) mxU = pu;
                    if (pv < mnV) mnV = pv;
                    if (pv > mxV) mxV = pv;
                }
                float area = (mxU - mnU + 1.0f) * (mxV - mnV + 1.0f);
                if (area < bestArea) {
                    bestArea = area;
                    bestUx = ux; bestUy = uy;
                    bestVx = vx; bestVy = vy;
                    bestMinU = mnU; bestMaxU = mxU;
                    bestMinV = mnV; bestMaxV = mxV;
                }
            }
        }

        // 规范化：u 为长边方向（文本行阅读方向），v 为短边法向（右手系向下）
        float spanU = bestMaxU - bestMinU;
        float spanV = bestMaxV - bestMinV;
        if (spanV > spanU) {
            std::swap(spanU, spanV);
            std::swap(bestMinU, bestMinV);
            std::swap(bestMaxU, bestMaxV);
            std::swap(bestUx, bestVx);
            std::swap(bestUy, bestVy);
        }
        // 统一阅读朝向：近似横排保证 ux > 0（从左到右），近似竖排保证 uy > 0（从上到下）
        const bool verticalMajor = (std::abs(bestUy) > std::abs(bestUx));
        if ((!verticalMajor && bestUx < 0.0f) || (verticalMajor && bestUy < 0.0f)) {
            bestUx = -bestUx;
            bestUy = -bestUy;
            float nMinU = -bestMaxU, nMaxU = -bestMinU;
            bestMinU = nMinU;
            bestMaxU = nMaxU;
        }
        // 右手系法向 v = (-uy, ux)：横排时 vy = ux > 0（向下），竖排时 vx = -uy < 0（与 turn=true 约定一致）
        float targetVx = -bestUy, targetVy = bestUx;
        if (bestVx * targetVx + bestVy * targetVy < 0.0f) {
            float nMinV = -bestMaxV, nMaxV = -bestMinV;
            bestMinV = nMinV;
            bestMaxV = nMaxV;
        }
        bestVx = targetVx;
        bestVy = targetVy;

        const float skew = std::min(std::abs(bestUx), std::abs(bestUy));
        const bool isTilted = (skew > 0.035f && spanU >= 8.0f && spanV >= 3.0f);

        // 2. 真实区域打分：近似水平框走原 SSE2 极速均值，倾斜框按旋转矩形内部像素求真实均值
        float score = 0.0f;
        if (!isTilted) {
            __m128 sum4 = _mm_setzero_ps();
            float sum = 0.0f;
            for (int y = y0; y <= y1; ++y) {
                const float* row = p + static_cast<size_t>(y) * W;
                int x = x0;
                for (; x + 4 <= x1 + 1; x += 4) sum4 = _mm_add_ps(sum4, _mm_loadu_ps(row + x));
                for (; x <= x1; ++x) sum += row[x];
            }
            float part[4]{};
            _mm_storeu_ps(part, sum4);
            score = (sum + part[0] + part[1] + part[2] + part[3]) / static_cast<float>((bw + 1) * (bh + 1));
        } else {
            float sum = 0.0f;
            int cnt = 0;
            const float uLo = bestMinU - 0.5f, uHi = bestMaxU + 0.5f;
            const float vLo = bestMinV - 0.5f, vHi = bestMaxV + 0.5f;
            for (int y = y0; y <= y1; ++y) {
                const float* row = p + static_cast<size_t>(y) * W;
                const float fy = static_cast<float>(y);
                float uVal = static_cast<float>(x0) * bestUx + fy * bestUy;
                float vVal = static_cast<float>(x0) * bestVx + fy * bestVy;
                for (int x = x0; x <= x1; ++x) {
                    if (uVal >= uLo && uVal <= uHi && vVal >= vLo && vVal <= vHi) {
                        sum += row[x];
                        ++cnt;
                    }
                    uVal += bestUx;
                    vVal += bestVx;
                }
            }
            score = (cnt > 0) ? (sum / static_cast<float>(cnt)) : 0.0f;
        }
        if (score < kBoxThresh) continue;

        // 3. 标准 DB unclip 扩边与坐标映射
        DetBox b{};
        b.score = score;
        if (!isTilted) {
            float growY = static_cast<float>(bw) * static_cast<float>(bh) * kBoxGrow / (2.0f * static_cast<float>(bw + bh));
            if (static_cast<float>(std::min(bw, bh)) + 2.0f * growY < 5.0f) continue;
            // 水平长条左右端收缩量有限，将水平外扩收敛至 <= 0.55*bh，从源头减少跨列/跨图标侵入
            float growX = (bw > bh * 2) ? std::min(growY, static_cast<float>(bh) * 0.55f) : growY;

            b.l = std::clamp(static_cast<int>((x0 - growX - kDetPad) * inv + 0.5f), 0, w - 1);
            b.t = std::clamp(static_cast<int>((y0 - growY - kDetPad) * inv + 0.5f), 0, h - 1);
            b.r = std::clamp(static_cast<int>((x1 + growX - kDetPad) * inv + 0.5f), 0, w - 1);
            b.b = std::clamp(static_cast<int>((y1 + growY - kDetPad) * inv + 0.5f), 0, h - 1);
            b.rotated = false;
        } else {
            float effU = std::max(1.0f, spanU);
            float effV = std::max(1.0f, spanV);
            float grow = effU * effV * kBoxGrow / (2.0f * (effU + effV));
            if (std::min(effU, effV) + 2.0f * grow < 5.0f) continue;

            float midU = (bestMinU + bestMaxU) * 0.5f;
            float midV = (bestMinV + bestMaxV) * 0.5f;
            float detCx = midU * bestUx + midV * bestVx;
            float detCy = midU * bestUy + midV * bestVy;
            float halfU = effU * 0.5f + grow;
            float halfV = effV * 0.5f + grow;

            b.rotated = true;
            b.cx = (detCx - kDetPad) * inv;
            b.cy = (detCy - kDetPad) * inv;
            b.rw = (halfU * 2.0f) * inv;
            b.rh = (halfV * 2.0f) * inv;
            b.ux = bestUx;
            b.uy = bestUy;
            b.vx = bestVx;
            b.vy = bestVy;

            float extX = std::abs(bestUx) * (b.rw * 0.5f) + std::abs(bestVx) * (b.rh * 0.5f);
            float extY = std::abs(bestUy) * (b.rw * 0.5f) + std::abs(bestVy) * (b.rh * 0.5f);
            b.l = std::clamp(static_cast<int>(std::floor(b.cx - extX)), 0, w - 1);
            b.t = std::clamp(static_cast<int>(std::floor(b.cy - extY)), 0, h - 1);
            b.r = std::clamp(static_cast<int>(std::ceil(b.cx + extX)), 0, w - 1);
            b.b = std::clamp(static_cast<int>(std::ceil(b.cy + extY)), 0, h - 1);
        }
        if (b.r - b.l > 3 && b.b - b.t > 3) out.push_back(b);
    }
    return out;
}

// 倾斜文本框旋转仿射拉正裁图（双线性采样到高度 kRecH 的水平条，直接送 CTC 识别）
void fillRecInputRotated(const uint32_t* px, int stride, int imgW, int imgH,
                         const DetBox& bx, float cw, float ch,
                         float* t, int W, int rw) {
    const size_t plane = static_cast<size_t>(W) * kRecH;
    const float du = cw / static_cast<float>(rw);
    const float dv = ch / static_cast<float>(kRecH);
    const float uStart = -0.5f * cw + 0.5f * du;
    const float vStart = -0.5f * ch + 0.5f * dv;
    const float stepUx = du * bx.ux;
    const float stepUy = du * bx.uy;
    const int maxX = imgW - 1;
    const int maxY = imgH - 1;

    for (int y = 0; y < kRecH; ++y) {
        const float lv = vStart + static_cast<float>(y) * dv;
        float sx = bx.cx + uStart * bx.ux + lv * bx.vx;
        float sy = bx.cy + uStart * bx.uy + lv * bx.vy;
        float* b = t + static_cast<size_t>(y) * W;
        float* g = b + plane;
        float* r = g + plane;
        for (int x = 0; x < rw; ++x) {
            float cx = std::clamp(sx, 0.0f, static_cast<float>(maxX));
            float cy = std::clamp(sy, 0.0f, static_cast<float>(maxY));
            int x0 = static_cast<int>(cx);
            int y0 = static_cast<int>(cy);
            int x1 = std::min(x0 + 1, maxX);
            int y1 = std::min(y0 + 1, maxY);
            int wx = (x1 > x0) ? static_cast<int>((cx - static_cast<float>(x0)) * 256.0f) : 0;
            int wy = (y1 > y0) ? static_cast<int>((cy - static_cast<float>(y0)) * 256.0f) : 0;
            const uint32_t* row0 = px + static_cast<size_t>(y0) * stride;
            const uint32_t* row1 = px + static_cast<size_t>(y1) * stride;
            put3(sampleBilinear(row0[x0], row0[x1], row1[x0], row1[x1], wx, wy), b + x, g + x, r + x);
            sx += stepUx;
            sy += stepUy;
        }
        if (rw < W) {
            std::memset(b + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
            std::memset(g + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
            std::memset(r + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
        }
    }
}

void fillRecInput(const uint32_t* px, int stride, const DetBox& bx, bool turn,
                  float* t, int W, int rw, int* xi) {
    int cw = bx.r - bx.l, ch = bx.b - bx.t;
    int sw = turn ? ch : cw, sh = turn ? cw : ch;
    int* xw = xi + rw;
    resizeMap(rw, sw, xi, xw);
    const size_t plane = static_cast<size_t>(W) * kRecH;
    const float step = static_cast<float>(sh) / static_cast<float>(kRecH);
    const uint32_t* o = px + static_cast<size_t>(bx.t) * stride + bx.l;

    for (int y = 0; y < kRecH; ++y) {
        float s = (static_cast<float>(y) + 0.5f) * step - 0.5f;
        if (s < 0.0f) s = 0.0f;
        int y0 = std::min(static_cast<int>(s), sh - 1);
        int y1 = std::min(y0 + 1, sh - 1);
        int wy = (y0 + 1 < sh) ? static_cast<int>((s - static_cast<float>(static_cast<int>(s))) * 256.0f) : 0;
        float* b = t + static_cast<size_t>(y) * W;
        float* g = b + plane;
        float* r = g + plane;
        if (!turn) {
            const uint32_t* a = o + static_cast<size_t>(y0) * stride;
            const uint32_t* c = o + static_cast<size_t>(y1) * stride;
            for (int x = 0; x < rw; ++x) {
                int x0 = xi[x], x1 = std::min(x0 + 1, sw - 1);
                put3(sampleBilinear(a[x0], a[x1], c[x0], c[x1], xw[x], wy), b + x, g + x, r + x);
            }
        } else {
            const uint32_t* a = o + (cw - 1 - y0);
            const uint32_t* c = o + (cw - 1 - y1);
            for (int x = 0; x < rw; ++x) {
                size_t r0 = static_cast<size_t>(xi[x]) * stride;
                size_t r1 = static_cast<size_t>(std::min(xi[x] + 1, sw - 1)) * stride;
                put3(sampleBilinear(a[r0], a[r1], c[r0], c[r1], xw[x], wy), b + x, g + x, r + x);
            }
        }
        if (rw < W) {
            std::memset(b + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
            std::memset(g + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
            std::memset(r + rw, 0, static_cast<size_t>(W - rw) * sizeof(float));
        }
    }
}

void appendUtf8ToWide(std::wstring& out, const char* u, int len) {
    if (!u || len <= 0) return;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, u, len, nullptr, 0);
    if (wlen <= 0) return;
    size_t old = out.size();
    out.resize(old + static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, u, len, out.data() + old, wlen);
}

int argmaxFast(const float* v, int n, bool isProb, float& best) {
    int at = 0;
    float b = v[0];
    float enough = isProb ? 0.5f : 3.0e38f;
    for (int i = 1; i < n && b <= enough; ++i) {
        if (v[i] > b) {
            b = v[i];
            at = i;
        }
    }
    best = b;
    return at;
}

struct LineGeom {
    float cx = 0.0f;
    float cy = 0.0f;
    float rw = 0.0f;
    float rh = 0.0f;
    float ux = 1.0f;
    float uy = 0.0f;
    bool rotated = false;
};

void arrangeReadingOrder(std::vector<OcrLine>& lines, const std::vector<LineGeom>& geoms) {
    const int n = static_cast<int>(lines.size());
    if (n == 0) return;
    if (n == 1) { lines[0].row = 0; return; }

    // 估计整页主倾角（仅当存在明显倾斜的横向文字行时启用去倾角逻辑排序，水平图 0 开销）
    float cosA = 1.0f, sinA = 0.0f;
    bool useDeskew = false;
    if (static_cast<int>(geoms.size()) == n) {
        std::vector<float> angles;
        angles.reserve(n);
        for (int i = 0; i < n; ++i) {
            const auto& g = geoms[i];
            if (g.rotated && std::abs(g.ux) >= std::abs(g.uy) && g.rw > g.rh * 1.4f) {
                angles.push_back(std::atan2(g.uy, g.ux));
            }
        }
        if (angles.size() >= 2) {
            std::nth_element(angles.begin(), angles.begin() + angles.size() / 2, angles.end());
            float medA = angles[angles.size() / 2];
            if (std::abs(medA) > 0.044f) { // > ~2.5°
                cosA = std::cos(medA);
                sinA = std::sin(medA);
                useDeskew = true;
            }
        }
    }

    struct SortBox {
        float l, t, r, b, cy;
    };
    std::vector<SortBox> sbox(n);
    for (int i = 0; i < n; ++i) {
        if (useDeskew) {
            const auto& g = geoms[i];
            float rx = g.cx * cosA + g.cy * sinA;
            float ry = -g.cx * sinA + g.cy * cosA;
            float hw = (g.rotated ? g.rw : static_cast<float>(lines[i].rc.right - lines[i].rc.left)) * 0.5f;
            float hh = (g.rotated ? g.rh : static_cast<float>(lines[i].rc.bottom - lines[i].rc.top)) * 0.5f;
            sbox[i] = SortBox{ rx - hw, ry - hh, rx + hw, ry + hh, ry };
        } else {
            const RECT& rc = lines[i].rc;
            sbox[i] = SortBox{ static_cast<float>(rc.left), static_cast<float>(rc.top),
                               static_cast<float>(rc.right), static_cast<float>(rc.bottom),
                               0.5f * static_cast<float>(rc.top + rc.bottom) };
        }
    }

    std::vector<int> idx(n);
    for (int i = 0; i < n; ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
        return sbox[a].cy < sbox[b].cy;
    });

    std::vector<OcrLine> sorted;
    sorted.reserve(n);
    int row = 0;
    for (int i = 0; i < n;) {
        const SortBox& a = sbox[idx[i]];
        float top = a.t, bottom = a.b;
        int j = i + 1;
        for (; j < n; ++j) {
            const SortBox& b = sbox[idx[j]];
            float over = std::min(bottom, b.b) - std::max(top, b.t);
            if (over * 2.0f < std::min(bottom - top, b.b - b.t)) break;
            // 若在逻辑水平方向上与当前行已有块显著重叠，说明是上下相邻行而非左右两列
            bool xConflict = false;
            for (int k = i; k < j; ++k) {
                const SortBox& p = sbox[idx[k]];
                float xov = std::min(p.r, b.r) - std::max(p.l, b.l);
                float minW = std::max(1.0f, std::min(p.r - p.l, b.r - b.l));
                if (xov > minW * 0.35f) { xConflict = true; break; }
            }
            if (xConflict) break;
        }
        std::stable_sort(idx.begin() + i, idx.begin() + j, [&](int lhs, int rhs) {
            return sbox[lhs].l < sbox[rhs].l;
        });
        for (int k = i; k < j; ++k) {
            OcrLine ln = std::move(lines[idx[k]]);
            ln.row = row;
            sorted.push_back(std::move(ln));
        }
        ++row;
        i = j;
    }
    lines = std::move(sorted);
}

inline bool isWideCjkChar(wchar_t c) { return c >= 0x2E80; }

inline int bgraGray(uint32_t p) {
    int b = static_cast<int>(p & 255u);
    int g = static_cast<int>((p >> 8) & 255u);
    int r = static_cast<int>((p >> 16) & 255u);
    return (r * 299 + g * 587 + b * 114) / 1000;
}

// 横排识别框同行墨迹吸附：仅挽救紧贴检测框边沿 1~2px 被半切的细笔画（如行首“一”），
// 遇 >=3px 空白或竖分隔线立即停止，绝不跨越间隙吸入左侧 UI 图标或相邻标签
void snapHorizontalInk(const uint32_t* px, int stride, int imgW, int imgH,
                       const DetBox& bx, DetBox& recBx) {
    const int bh = bx.b - bx.t;
    const int yTop = std::clamp(bx.t + std::max(1, bh / 7), 0, imgH - 1);
    const int yBot = std::clamp(bx.b - std::max(1, bh / 7), yTop, imgH - 1);
    const int spanH = yBot - yTop + 1;
    if (spanH < 3 || bx.r - bx.l < 4) return;

    // 采样框上下边缘的中位灰度作为当前行背景亮度
    const int yb0 = std::clamp(bx.t, 0, imgH - 1);
    const int yb1 = std::clamp(bx.b, 0, imgH - 1);
    const int xStart = std::clamp(bx.l, 0, imgW - 1);
    const int xEnd   = std::clamp(bx.r, xStart + 1, imgW);
    std::vector<int> border;
    border.reserve(static_cast<size_t>(xEnd - xStart) * 2);
    for (int x = xStart; x < xEnd; ++x) {
        border.push_back(bgraGray(px[static_cast<size_t>(yb0) * stride + x]));
        border.push_back(bgraGray(px[static_cast<size_t>(yb1) * stride + x]));
    }
    std::nth_element(border.begin(), border.begin() + border.size() / 2, border.end());
    const int bg = border[border.size() / 2];

    // 返回：0=空白，1=文字墨迹，-1=竖分隔线边界
    auto classifyCol = [&](int x) -> int {
        int ink = 0;
        for (int y = yTop; y <= yBot; ++y) {
            if (std::abs(bgraGray(px[static_cast<size_t>(y) * stride + x]) - bg) > 32) ++ink;
        }
        if (ink == 0) return 0;
        if (spanH >= 8 && ink * 10 >= spanH * 8) return -1;
        return 1;
    };

    const int maxGap = std::clamp(bh / 10, 1, 2);
    const int maxLeft = std::clamp(bh / 2, 4, 10);
    int bestL = bx.l, gap = 0;
    for (int step = 1; step <= maxLeft && bx.l - step >= 0; ++step) {
        int c = classifyCol(bx.l - step);
        if (c < 0) break;
        if (c > 0) {
            bestL = bx.l - step;
            gap = 0;
        } else if (++gap > maxGap) {
            break;
        }
    }

    const int maxRight = std::clamp(bh / 3, 3, 8);
    int bestR = bx.r;
    gap = 0;
    for (int step = 0; step < maxRight && bx.r + step < imgW; ++step) {
        int c = classifyCol(bx.r + step);
        if (c < 0) break;
        if (c > 0) {
            bestR = bx.r + step + 1;
            gap = 0;
        } else if (++gap > maxGap) {
            break;
        }
    }

    recBx.l = std::max(0, bestL - 1);
    recBx.r = std::min(imgW, bestR + 1);
}

// 在同排两相邻框的重叠区间 [ovL, ovR] 内定位真实空白谷底或竖分隔线列，避免盲目对半切伤短词首尾字
int findMinInkSplitX(const uint32_t* px, int stride, int imgW, int imgH,
                     int ovL, int ovR, int yTop, int yBot) {
    ovL = std::clamp(ovL, 0, imgW - 1);
    ovR = std::clamp(ovR, ovL, imgW - 1);
    yTop = std::clamp(yTop, 0, imgH - 1);
    yBot = std::clamp(yBot, yTop, imgH - 1);
    const int spanX = ovR - ovL + 1;
    const int spanY = yBot - yTop + 1;
    if (spanX <= 2 || spanY <= 2) return (ovL + ovR) / 2;

    std::vector<int> border;
    border.reserve(static_cast<size_t>(spanX) * 2);
    for (int x = ovL; x <= ovR; ++x) {
        border.push_back(bgraGray(px[static_cast<size_t>(yTop) * stride + x]));
        border.push_back(bgraGray(px[static_cast<size_t>(yBot) * stride + x]));
    }
    std::nth_element(border.begin(), border.begin() + border.size() / 2, border.end());
    const int bg = border[border.size() / 2];

    const int innerT = std::min(yBot, yTop + std::max(1, spanY / 7));
    const int innerB = std::max(innerT, yBot - std::max(1, spanY / 7));
    const int innerH = innerB - innerT + 1;

    std::vector<int> colInk(static_cast<size_t>(spanX), 0);
    int sepX = -1;
    for (int i = 0; i < spanX; ++i) {
        int x = ovL + i;
        int ink = 0;
        for (int y = innerT; y <= innerB; ++y) {
            if (std::abs(bgraGray(px[static_cast<size_t>(y) * stride + x]) - bg) > 28) ++ink;
        }
        colInk[static_cast<size_t>(i)] = ink;
        if (innerH >= 8 && ink * 10 >= innerH * 8) {
            sepX = x; // 优先识别清晰竖分隔线（如标签页/表格竖线）
        }
    }
    if (sepX >= 0) return sepX;

    // 其次找最宽的全空（墨迹=0）空白谷底中点
    int bestZeroStart = -1, bestZeroLen = 0;
    for (int i = 0; i < spanX;) {
        if (colInk[static_cast<size_t>(i)] != 0) { ++i; continue; }
        int s = i;
        while (i < spanX && colInk[static_cast<size_t>(i)] == 0) ++i;
        if (i - s > bestZeroLen) {
            bestZeroLen = i - s;
            bestZeroStart = s;
        }
    }
    if (bestZeroLen > 0) return ovL + bestZeroStart + bestZeroLen / 2;

    // 最后回退到墨迹最少的列（尽量靠近中心）
    int bestIdx = spanX / 2;
    int bestVal = colInk[static_cast<size_t>(bestIdx)];
    for (int i = 0; i < spanX; ++i) {
        int v = colInk[static_cast<size_t>(i)];
        if (v < bestVal || (v == bestVal && std::abs(i - spanX / 2) < std::abs(bestIdx - spanX / 2))) {
            bestVal = v;
            bestIdx = i;
        }
    }
    return ovL + bestIdx;
}

// 通用多色 UI 图标行首裁切（严格零误伤纯文字/单色高亮代码/粗体汉字）：
// 仅当左侧存在独立团块且团块内部同时包含 >= 2 种明显不同色相（典型多色软件图标，如 QQ/Chrome/火绒/资源管理器等），
// 而右侧正文为低彩度文本时才裁切，任何单色文字（红字/蓝字/代码关键字/粗体字）天然只有 1 种色相，100% 免疫误伤
bool trimLeadingMultiColorIconBeforeRec(const uint32_t* px, int stride, int imgW, int imgH,
                                        int x0, int y0, int x1, int y1, int& outTextStartX) {
    x0 = std::clamp(x0, 0, imgW - 1);
    y0 = std::clamp(y0, 0, imgH - 1);
    x1 = std::clamp(x1, x0 + 1, imgW);
    y1 = std::clamp(y1, y0 + 1, imgH);
    const int bw = x1 - x0, bh = y1 - y0;
    if (bw < bh * 2 || bh < 10) return false;

    std::vector<int> brR, brG, brB;
    brR.reserve(static_cast<size_t>(bw) * 2);
    brG.reserve(static_cast<size_t>(bw) * 2);
    brB.reserve(static_cast<size_t>(bw) * 2);
    auto pushBg = [&](int x, int y) {
        uint32_t p = px[static_cast<size_t>(y) * stride + x];
        brB.push_back(static_cast<int>(p & 255u));
        brG.push_back(static_cast<int>((p >> 8) & 255u));
        brR.push_back(static_cast<int>((p >> 16) & 255u));
    };
    for (int x = x0; x < x1; ++x) {
        pushBg(x, y0);
        pushBg(x, y1 - 1);
    }
    auto medOf = [](std::vector<int>& v) {
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    const int bgR = medOf(brR), bgG = medOf(brG), bgB = medOf(brB);
    const int bgGray = (bgR * 299 + bgG * 587 + bgB * 114) / 1000;
    const int bgSat = std::max({ bgR, bgG, bgB }) - std::min({ bgR, bgG, bgB });

    // 返回色相 6 扇区（0..5），非显著彩色返回 -1
    auto hueBin = [&](int r, int g, int b) -> int {
        int mx = std::max({ r, g, b });
        int mn = std::min({ r, g, b });
        int sat = mx - mn;
        int dr = r - bgR, dg = g - bgG, db = b - bgB;
        int relChroma = std::max({ std::abs(dr - dg), std::abs(dg - db), std::abs(dr - db) });
        if (sat < std::max(45, bgSat + 35) || relChroma < 40) return -1;
        float h = 0.0f;
        if (mx == r)      h = static_cast<float>(g - b) / static_cast<float>(sat);
        else if (mx == g) h = 2.0f + static_cast<float>(b - r) / static_cast<float>(sat);
        else              h = 4.0f + static_cast<float>(r - g) / static_cast<float>(sat);
        if (h < 0.0f) h += 6.0f;
        return std::clamp(static_cast<int>(h), 0, 5);
    };

    auto isInk = [&](uint32_t p, int& outHue) -> bool {
        int b = static_cast<int>(p & 255u);
        int g = static_cast<int>((p >> 8) & 255u);
        int r = static_cast<int>((p >> 16) & 255u);
        int gray = (r * 299 + g * 587 + b * 114) / 1000;
        int dGray = std::abs(gray - bgGray);
        int dMax = std::max({ std::abs(r - bgR), std::abs(g - bgG), std::abs(b - bgB) });
        outHue = hueBin(r, g, b);
        return (dGray > 22 || dMax > 26);
    };

    const int yTop = std::min(y1 - 1, y0 + 1);
    const int yBot = std::max(yTop, y1 - 2);
    std::vector<int> colInk(static_cast<size_t>(bw), 0);
    std::vector<int> colColor(static_cast<size_t>(bw), 0);
    for (int y = yTop; y <= yBot; ++y) {
        const uint32_t* row = px + static_cast<size_t>(y) * stride;
        for (int c = 0; c < bw; ++c) {
            int hb = -1;
            if (isInk(row[x0 + c], hb)) {
                ++colInk[static_cast<size_t>(c)];
                if (hb >= 0) ++colColor[static_cast<size_t>(c)];
            }
        }
    }

    int first = -1;
    for (int c = 0; c < bw; ++c) {
        if (colInk[static_cast<size_t>(c)] > 0) { first = c; break; }
    }
    if (first < 0 || first > bh) return false;

    int c = first;
    int clusterEnd = -1, textStart = -1;
    const int minGap = std::max(5, static_cast<int>(std::lround(bh * 0.25f)));
    while (c < bw) {
        if (colInk[static_cast<size_t>(c)] > 0) { ++c; continue; }
        int gapStart = c;
        while (c < bw && colInk[static_cast<size_t>(c)] == 0) ++c;
        if (c - gapStart >= minGap) {
            clusterEnd = gapStart;
            textStart = c;
            break;
        }
    }
    if (clusterEnd <= first || textStart <= clusterEnd || textStart >= bw - 4) return false;

    const int clusterW = clusterEnd - first;
    if (clusterW < static_cast<int>(bh * 0.45f) || clusterW > static_cast<int>(bh * 1.45f)) return false;

    int clInk = 0;
    int hueCounts[6]{};
    for (int y = yTop; y <= yBot; ++y) {
        const uint32_t* row = px + static_cast<size_t>(y) * stride;
        for (int k = first; k < clusterEnd; ++k) {
            int hb = -1;
            if (isInk(row[x0 + k], hb)) {
                ++clInk;
                if (hb >= 0) ++hueCounts[hb];
            }
        }
    }
    if (clInk < 20) return false;

    int bodyInk = 0, bodyColor = 0;
    for (int k = textStart; k < bw; ++k) {
        bodyInk += colInk[static_cast<size_t>(k)];
        bodyColor += colColor[static_cast<size_t>(k)];
    }
    if (bodyInk < 12) return false;
    // 若右侧正文也是彩色文本（如彩色标题/代码），直接放行绝不误切
    if (static_cast<float>(bodyColor) / static_cast<float>(bodyInk) >= 0.08f) return false;

    // 必须同时具备 >= 2 个非相邻显著色相，或至少 2 个有效色相且总彩色占比 >= 15%
    int activeHues = 0, totalColor = 0;
    for (int h = 0; h < 6; ++h) {
        totalColor += hueCounts[h];
        if (hueCounts[h] >= 5) ++activeHues;
    }
    if (activeHues < 2 || static_cast<float>(totalColor) / static_cast<float>(clInk) < 0.14f) {
        return false;
    }

    outTextStartX = x0 + textStart;
    return true;
}

} // namespace

struct OcrEngine::Impl {
    struct Net {
        OrtSession* session = nullptr;
        char* inName = nullptr;
        char* outName = nullptr;
    };

    HMODULE dll = nullptr;
    OrtApiTable o;
    OrtEnv* env = nullptr;
    OrtMemoryInfo* mem = nullptr;
    OrtAllocator* alloc = nullptr;
    Net det, rec;
    char* dictRaw = nullptr;
    std::string dictOwned;
    bool dictFromOrt = false;
    std::vector<int> dictAt;
    int workers = 4;

    bool checkStatus(OrtStatus* st, std::wstring& errOut) {
        if (!st) return true;
        const char* m = o.GetErrorMessage(st);
        errOut.clear();
        if (m) appendUtf8ToWide(errOut, m, static_cast<int>(std::strlen(m)));
        o.ReleaseStatus(st);
        return false;
    }

    bool openNet(Net& net, const std::wstring& dir, const wchar_t* pat,
                 const OrtSessionOptions* opts, std::wstring& errOut) {
        std::wstring path;
        if (!findMatchingFile(dir, pat, path)) {
            errOut = std::wstring(L"缺少模型文件: ") + pat;
            return false;
        }
        return checkStatus(o.CreateSession(env, path.c_str(), opts, &net.session), errOut) &&
               checkStatus(o.SessionGetInputName(net.session, 0, alloc, &net.inName), errOut) &&
               checkStatus(o.SessionGetOutputName(net.session, 0, alloc, &net.outName), errOut);
    }

    bool runNet(const Net& net, float* data, const int64_t shape[4],
                OrtValue*& outVal, float*& outPtr, int64_t* outDims, int expectNdims, std::wstring& errOut) {
        size_t bytes = sizeof(float);
        for (int i = 0; i < 4; ++i) bytes *= static_cast<size_t>(shape[i]);
        OrtValue* inVal = nullptr;
        OrtShape* sh = nullptr;
        outVal = nullptr;
        const char* inNames[1] = { net.inName };
        const char* outNames[1] = { net.outName };
        bool good = checkStatus(o.CreateTensorWithDataAsOrtValue(mem, data, bytes, shape, 4, kOrtFloat, &inVal), errOut) &&
                    checkStatus(o.Run(net.session, nullptr, inNames, &inVal, 1, outNames, 1, &outVal), errOut) &&
                    checkStatus(o.GetTensorMutableData(outVal, reinterpret_cast<void**>(&outPtr)), errOut) &&
                    checkStatus(o.GetTensorTypeAndShape(outVal, &sh), errOut);
        size_t nd = 0;
        if (good) {
            good = checkStatus(o.GetDimensionsCount(sh, &nd), errOut) &&
                   (static_cast<int>(nd) == expectNdims) &&
                   checkStatus(o.GetDimensions(sh, outDims, nd), errOut);
            if (!good && errOut.empty()) errOut = L"模型输出维度不匹配";
        }
        if (sh) o.ReleaseShape(sh);
        if (inVal) o.ReleaseValue(inVal);
        if (!good && outVal) { o.ReleaseValue(outVal); outVal = nullptr; }
        return good;
    }

    float decodeCtc(const float* p, int T, int C, std::wstring& outText) const {
        const int ndict = static_cast<int>(dictAt.size()) - 1;
        int last = 0, kept = 0;
        float sum = 0.0f, one = 0.0f;
        for (int i = 0; i < C; ++i) one += p[i];
        bool isProb = (one > 0.99f && one < 1.01f);

        for (int t = 0; t < T; ++t, p += C) {
            float best = 0.0f;
            int at = argmaxFast(p, C, isProb, best);
            if (at && at != last) {
                if (at <= ndict) {
                    int beg = dictAt[at - 1];
                    int len = dictAt[at] - beg - 1;
                    if (len > 0 && dictRaw[beg + len - 1] == '\r') --len;
                    appendUtf8ToWide(outText, dictRaw + beg, len);
                } else {
                    outText.push_back(L' ');
                }
                sum += best;
                ++kept;
            }
            last = at;
        }
        return kept ? (sum / static_cast<float>(kept)) : 0.0f;
    }

    bool runBand(const uint32_t* px, int stride, int w, int h, float dpiScale,
                 std::vector<OcrLine>& outLines, std::vector<LineGeom>& outGeoms,
                 double& msFind, double& msRead, std::wstring& errOut) {
        if (w < 4 || h < 4) return true;
        double t0 = nowMs();

        DetInput din;
        buildDetInput(px, stride, w, h, computeDetScale(w, h, dpiScale), din);

        OrtValue* detOut = nullptr;
        float* probMap = nullptr;
        int64_t detShape[4] = { 1, 3, din.H, din.W };
        int64_t detDims[4]{};
        if (!runNet(det, din.tensor.data(), detShape, detOut, probMap, detDims, 4, errOut)) return false;
        if (detDims[2] != din.H || detDims[3] != din.W) {
            o.ReleaseValue(detOut);
            errOut = L"检测模型输出尺寸异常";
            return false;
        }
        std::vector<DetBox> boxes = extractDetBoxes(probMap, din, w, h);
        o.ReleaseValue(detOut);
        din.tensor.clear();
        din.tensor.shrink_to_fit();

        // 消除同排相邻横排框因 unclip 扩边导致的左右轻微互相侵入：在重叠区精准寻址空白谷底/竖分隔线切分
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (boxes[i].rotated) continue;
            for (size_t j = i + 1; j < boxes.size(); ++j) {
                if (boxes[j].rotated) continue;
                DetBox* L = (boxes[i].l <= boxes[j].l) ? &boxes[i] : &boxes[j];
                DetBox* R = (boxes[i].l <= boxes[j].l) ? &boxes[j] : &boxes[i];
                int hL = L->b - L->t, hR = R->b - R->t;
                int vOv = std::min(L->b, R->b) - std::max(L->t, R->t);
                if (vOv * 10 < std::min(hL, hR) * 6) continue;
                int hOv = L->r - R->l;
                if (hOv > 0 && L->r < R->r && R->l > L->l && hOv <= std::max(hL, hR) * 3 / 2) {
                    int splitX = findMinInkSplitX(px, stride, w, h, R->l, L->r,
                                                  std::max(L->t, R->t), std::min(L->b, R->b));
                    L->r = std::max(L->l + 4, splitX);
                    R->l = std::min(R->r - 4, splitX);
                }
            }
        }
        msFind += nowMs() - t0;

        double t1 = nowMs();
        const int nbox = static_cast<int>(boxes.size());
        if (nbox > 0) {
            std::vector<OcrLine> slots(nbox);
            std::atomic<int> nextIdx{ 0 };
            std::atomic<bool> failed{ false };
            std::wstring threadErr;

            auto workerFn = [&]() {
                std::vector<float> recTensor;
                std::vector<int> recMap;
                for (;;) {
                    int idx = nextIdx.fetch_add(1);
                    if (idx >= nbox || failed.load()) break;
                    DetBox& bx = boxes[idx];
                    int rw = 1;
                    int W = kRecMinW;
                    if (bx.rotated) {
                        float padU = std::clamp(bx.rh * 0.22f, 2.0f, 8.0f);
                        float padV = std::clamp(bx.rh * 0.08f, 0.5f, 2.5f);
                        float cw = std::max(2.0f, bx.rw + 2.0f * padU);
                        float ch = std::max(2.0f, bx.rh + 2.0f * padV);
                        float want = static_cast<float>(kRecH) * (cw / ch);
                        rw = std::max(1, static_cast<int>(std::ceil(want)));
                        W = std::max(kRecMinW, rw);
                        recTensor.resize(static_cast<size_t>(W) * kRecH * 3);
                        fillRecInputRotated(px, stride, w, h, bx, cw, ch, recTensor.data(), W, rw);
                    } else {
                        int bw0 = bx.r - bx.l, bh0 = bx.b - bx.t;
                        bool turn = (bh0 * 2 >= bw0 * 3);
                        // 仅当左侧团块同时包含 >= 2 种明显不同色相（多色 UI 图标）时裁切，单色高亮代码/粗体汉字 100% 免疫误伤
                        int iconTrimX = 0;
                        bool trimmedIcon = (!turn && trimLeadingMultiColorIconBeforeRec(px, stride, w, h, bx.l, bx.t, bx.r, bx.b, iconTrimX));
                        if (trimmedIcon && iconTrimX > bx.l && iconTrimX < bx.r - 4) {
                            bx.l = std::max(bx.l, iconTrimX - 2);
                            bw0 = bx.r - bx.l;
                        }
                        DetBox recBx = bx;
                        if (!turn) {
                            int padX = std::clamp(bh0 / 8, 1, 3);
                            recBx.l = trimmedIcon ? bx.l : std::max(0, bx.l - padX);
                            recBx.r = std::min(w, bx.r + padX + 1);
                            recBx.b = std::min(h, bx.b + 1);
                            if (!trimmedIcon) {
                                DetBox snapped = bx;
                                snapped.b = std::min(h, bx.b + 1);
                                snapHorizontalInk(px, stride, w, h, bx, snapped);
                                recBx.l = std::min(recBx.l, snapped.l);
                                recBx.r = std::max(recBx.r, snapped.r);
                            }
                        } else {
                            recBx.r = std::min(w, bx.r + 1);
                            recBx.b = std::min(h, bx.b + 1);
                        }
                        int cw = recBx.r - recBx.l, ch = recBx.b - recBx.t;
                        float want = static_cast<float>(kRecH) * (turn ? (static_cast<float>(ch) / cw) : (static_cast<float>(cw) / ch));
                        rw = std::max(1, static_cast<int>(std::ceil(want)));
                        W = std::max(kRecMinW, rw);
                        recTensor.resize(static_cast<size_t>(W) * kRecH * 3);
                        recMap.resize(static_cast<size_t>(rw) * 2);
                        fillRecInput(px, stride, recBx, turn, recTensor.data(), W, rw, recMap.data());
                    }

                    OrtValue* recOut = nullptr;
                    float* logits = nullptr;
                    int64_t recShape[4] = { 1, 3, kRecH, W };
                    int64_t recDims[3]{};
                    std::wstring localErr;
                    if (!runNet(rec, recTensor.data(), recShape, recOut, logits, recDims, 3, localErr)) {
                        if (!failed.exchange(true)) threadErr = std::move(localErr);
                        break;
                    }
                    const int maxSteps = static_cast<int>(recDims[1]);
                    int steps = std::min<int>(maxSteps,
                                              std::max<int>(8, static_cast<int>((static_cast<int64_t>(rw) * recDims[1]) / W) + 2));
                    OcrLine ln;
                    ln.rc = RECT{ bx.l, bx.t, bx.r, bx.b };
                    ln.score = decodeCtc(logits, steps, static_cast<int>(recDims[2]), ln.text);
                    o.ReleaseValue(recOut);
                    slots[idx] = std::move(ln);
                }
            };

            int nThreads = std::min(workers, nbox);
            std::vector<std::thread> pool;
            for (int t = 1; t < nThreads; ++t) pool.emplace_back(workerFn);
            workerFn();
            for (auto& th : pool) th.join();

            if (failed.load()) {
                errOut = threadErr.empty() ? L"识别阶段失败" : threadErr;
                return false;
            }
            for (int si = 0; si < nbox; ++si) {
                auto& ln = slots[si];
                const bool isRot = boxes[si].rotated;
                if (ln.score < kTextScore || ln.text.empty()) continue;
                int bw = ln.rc.right - ln.rc.left;
                int bh = ln.rc.bottom - ln.rc.top;
                // 过滤单字近似正方形的低置信度图标误检（参考 SnowAir）
                if (!isRot && ln.text.size() == 1 && ln.score < 0.95f &&
                    std::abs(bw - bh) <= static_cast<int>(std::max(bw, bh) * 0.35f)) {
                    continue;
                }
                if (!ln.text.empty()) {
                    const DetBox& bx = boxes[si];
                    LineGeom g{};
                    g.rotated = bx.rotated;
                    if (bx.rotated) {
                        g.cx = bx.cx; g.cy = bx.cy;
                        g.rw = bx.rw; g.rh = bx.rh;
                        g.ux = bx.ux; g.uy = bx.uy;
                        ln.rotated = true;
                        ln.cx = bx.cx;
                        ln.cy = bx.cy;
                        ln.rw = bx.rw;
                        ln.rh = bx.rh;
                        ln.angleRad = std::atan2(bx.uy, bx.ux);
                    } else {
                        g.cx = 0.5f * static_cast<float>(ln.rc.left + ln.rc.right);
                        g.cy = 0.5f * static_cast<float>(ln.rc.top + ln.rc.bottom);
                        g.rw = static_cast<float>(ln.rc.right - ln.rc.left);
                        g.rh = static_cast<float>(ln.rc.bottom - ln.rc.top);
                        ln.rotated = false;
                        ln.cx = g.cx;
                        ln.cy = g.cy;
                        ln.rw = g.rw;
                        ln.rh = g.rh;
                        ln.angleRad = 0.0f;
                    }
                    outLines.push_back(std::move(ln));
                    outGeoms.push_back(g);
                }
            }
        }
        msRead += nowMs() - t1;
        return true;
    }

    void cleanup() {
        auto freeNet = [&](Net& n) {
            if (n.inName && alloc) o.AllocatorFree(alloc, n.inName);
            if (n.outName && alloc) o.AllocatorFree(alloc, n.outName);
            if (n.session) o.ReleaseSession(n.session);
            n = {};
        };
        freeNet(det);
        freeNet(rec);
        if (dictRaw && dictFromOrt && alloc) { o.AllocatorFree(alloc, dictRaw); }
        dictRaw = nullptr;
        dictFromOrt = false;
        dictOwned.clear();
        dictAt.clear();
        if (mem) { o.ReleaseMemoryInfo(mem); mem = nullptr; }
        if (env) { o.ReleaseEnv(env); env = nullptr; }
        alloc = nullptr;
        if (dll) { FreeLibrary(dll); dll = nullptr; }
        o = {};
    }
};

OcrEngine::OcrEngine() : impl_(std::make_unique<Impl>()) {}
OcrEngine::~OcrEngine() { unload(); }

bool OcrEngine::isLoaded() const {
    return impl_ && impl_->det.session && impl_->rec.session && !impl_->dictAt.empty();
}

void OcrEngine::unload() {
    if (impl_) impl_->cleanup();
}

bool OcrEngine::load(const std::wstring& dir, int threads) {
    if (isLoaded()) return true;
    lastErr_.clear();

    std::wstring dllPath;
    if (!findMatchingFile(dir, L"onnxruntime.dll", dllPath)) {
        lastErr_ = L"未找到 onnxruntime.dll";
        return false;
    }

    impl_->dll = LoadLibraryExW(dllPath.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!impl_->dll) {
        lastErr_ = L"无法加载 onnxruntime.dll (错误码 " + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    using GetApiBaseFn = const OrtApiBase* (*)();
    auto getBase = reinterpret_cast<GetApiBaseFn>(GetProcAddress(impl_->dll, "OrtGetApiBase"));
    const void* api = getBase ? getBase()->GetApi(kOrtApiWanted) : nullptr;
    if (!api) {
        lastErr_ = L"onnxruntime.dll 版本过旧";
        unload();
        return false;
    }
    bindOrtApi(impl_->o, api);

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    int cores = threads > 0 ? threads : static_cast<int>(si.dwNumberOfProcessors);
    int detThreads = std::min(cores, 6);
    int recThreads = std::min(cores, 4);
    impl_->workers = std::min(std::min(cores, 6), kRecMaxWorkers);

    if (!impl_->checkStatus(impl_->o.CreateEnv(kOrtLogError, "YGShotOCR", &impl_->env), lastErr_) ||
        !impl_->checkStatus(impl_->o.GetAllocatorWithDefaultOptions(&impl_->alloc), lastErr_) ||
        !impl_->checkStatus(impl_->o.CreateCpuMemoryInfo(kOrtArenaAllocator, kOrtMemDefault, &impl_->mem), lastErr_)) {
        unload();
        return false;
    }

    OrtSessionOptions *detOpts = nullptr, *recOpts = nullptr;
    bool optsOk =
        impl_->checkStatus(impl_->o.CreateSessionOptions(&detOpts), lastErr_) &&
        impl_->checkStatus(impl_->o.CreateSessionOptions(&recOpts), lastErr_) &&
        impl_->checkStatus(impl_->o.SetIntraOpNumThreads(detOpts, detThreads), lastErr_) &&
        impl_->checkStatus(impl_->o.SetSessionGraphOptimizationLevel(detOpts, kOrtOptimizeAll), lastErr_) &&
        impl_->checkStatus(impl_->o.SetIntraOpNumThreads(recOpts, recThreads), lastErr_) &&
        impl_->checkStatus(impl_->o.SetSessionGraphOptimizationLevel(recOpts, kOrtOptimizeAll), lastErr_);

    bool openOk = false;
    if (optsOk) {
        // 双线程并行加载 det 和 rec 模型以缩短冷启动耗时
        bool recOk = false;
        std::wstring recErr;
        std::thread recThread([&]() {
            recOk = impl_->openNet(impl_->rec, dir, L"*rec*.onnx", recOpts, recErr);
        });
        bool detOk = impl_->openNet(impl_->det, dir, L"*det*.onnx", detOpts, lastErr_);
        recThread.join();
        if (!recOk && lastErr_.empty()) lastErr_ = recErr;
        openOk = detOk && recOk;
    }
    if (detOpts) impl_->o.ReleaseSessionOptions(detOpts);
    if (recOpts) impl_->o.ReleaseSessionOptions(recOpts);
    if (!openOk) { unload(); return false; }

    // 优先读取目录中的外置 UTF-8 字典文件（兼容 Snow Shot PP-OCRv6 Small 的 ppocrv6_dict.txt）；
    // 若无外置字典则回退读取内嵌在 rec 模型中的 ONNX metadata ("character")
    std::wstring dictPath;
    if (findMatchingFile(dir, L"*dict*.txt", dictPath)) {
        HANDLE hf = CreateFileW(dictPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fsz{};
            if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 16 * 1024 * 1024) {
                impl_->dictOwned.resize(static_cast<size_t>(fsz.QuadPart));
                DWORD got = 0;
                if (ReadFile(hf, impl_->dictOwned.data(), static_cast<DWORD>(impl_->dictOwned.size()), &got, nullptr)) {
                    impl_->dictOwned.resize(got);
                    // 跳过可选 UTF-8 BOM
                    if (impl_->dictOwned.size() >= 3 &&
                        static_cast<uint8_t>(impl_->dictOwned[0]) == 0xEF &&
                        static_cast<uint8_t>(impl_->dictOwned[1]) == 0xBB &&
                        static_cast<uint8_t>(impl_->dictOwned[2]) == 0xBF) {
                        impl_->dictOwned.erase(0, 3);
                    }
                    impl_->dictRaw = impl_->dictOwned.data();
                    impl_->dictFromOrt = false;
                } else {
                    impl_->dictOwned.clear();
                }
            }
            CloseHandle(hf);
        }
    }
    if (!impl_->dictRaw) {
        OrtModelMetadata* meta = nullptr;
        if (!impl_->checkStatus(impl_->o.SessionGetModelMetadata(impl_->rec.session, &meta), lastErr_)) {
            unload();
            return false;
        }
        bool gotDict = impl_->checkStatus(
            impl_->o.ModelMetadataLookupCustomMetadataMap(meta, impl_->alloc, "character", &impl_->dictRaw), lastErr_);
        impl_->o.ReleaseModelMetadata(meta);
        if (!gotDict || !impl_->dictRaw) {
            if (lastErr_.empty()) lastErr_ = L"识别模型缺少字典文件或内置字典元数据";
            unload();
            return false;
        }
        impl_->dictFromOrt = true;
    }

    int len = static_cast<int>(impl_->dictFromOrt ? std::strlen(impl_->dictRaw) : impl_->dictOwned.size());
    // 去掉尾部多余换行，避免末尾产生空字典项导致空格类别下标偏移
    while (len > 0 && (impl_->dictRaw[len - 1] == '\n' || impl_->dictRaw[len - 1] == '\r')) {
        --len;
    }
    impl_->dictAt.push_back(0);
    for (int i = 0; i < len; ++i) {
        if (impl_->dictRaw[i] == '\n') impl_->dictAt.push_back(i + 1);
    }
    impl_->dictAt.push_back(len + 1);
    return true;
}

OcrResult OcrEngine::run(const uint32_t* bgraPixels, int stridePixels, int width, int height, float dpiScale) {
    OcrResult res;
    if (!isLoaded()) {
        res.error = L"OCR 引擎尚未加载";
        return res;
    }
    if (!bgraPixels || width < 4 || height < 4) {
        res.ok = true;
        return res;
    }

    std::vector<LineGeom> geoms;
    int band = std::clamp(kBandArea / std::max(width, 1), 512, 2400);
    if (height <= band + kBandLap) {
        if (!impl_->runBand(bgraPixels, stridePixels, width, height, dpiScale,
                            res.lines, geoms, res.msFind, res.msRead, res.error)) {
            return res;
        }
    } else {
        // 超长截图自动分带重叠识别，避免压缩过小丢失小字
        for (int y0 = 0;; y0 += band - kBandLap) {
            int y1 = std::min(y0 + band, height);
            bool last = (y1 == height);
            std::vector<OcrLine> part;
            std::vector<LineGeom> partGeoms;
            if (!impl_->runBand(bgraPixels + static_cast<size_t>(y0) * stridePixels,
                                stridePixels, width, y1 - y0, dpiScale,
                                part, partGeoms, res.msFind, res.msRead, res.error)) {
                return res;
            }
            int from = y0 ? (y0 + kBandLap / 2) : 0;
            int to   = last ? height : (y1 - kBandLap / 2);
            for (size_t pi = 0; pi < part.size(); ++pi) {
                auto& ln = part[pi];
                int mid = y0 + (ln.rc.top + ln.rc.bottom) / 2;
                if (mid < from || mid >= to) continue;
                ln.rc.top += y0;
                ln.rc.bottom += y0;
                ln.cy += static_cast<float>(y0);
                LineGeom g = partGeoms[pi];
                g.cy += static_cast<float>(y0);
                res.lines.push_back(std::move(ln));
                geoms.push_back(g);
            }
            if (last) break;
        }
    }

    arrangeReadingOrder(res.lines, geoms);
    // 几何自然段聚类：同行相邻或上下紧邻、字高相近且左边缘对齐/首行缩进的连续行归为同一段落
    {
        int nextPara = 0;
        const size_t n = res.lines.size();
        std::vector<int> rowCount(n, 0);
        for (size_t i = 0; i < n; ++i) {
            int r = res.lines[i].row;
            if (r >= 0 && r < static_cast<int>(rowCount.size())) rowCount[static_cast<size_t>(r)]++;
        }
        for (size_t i = 0; i < n; ++i) {
            auto& cur = res.lines[i];
            int curH = std::max<int>(1, cur.rc.bottom - cur.rc.top);
            int curRowCnt = (cur.row >= 0 && cur.row < static_cast<int>(rowCount.size())) ? rowCount[static_cast<size_t>(cur.row)] : 1;
            int mergedPara = -1;
            if (i > 0) {
                // 优先看同行左侧紧邻片段（间距 <= 1.2 * 字高视为同一行同一段）
                const auto& prev = res.lines[i - 1];
                int prevH = std::max<int>(1, prev.rc.bottom - prev.rc.top);
                int maxH = std::max(curH, prevH);
                if (cur.row == prev.row && cur.rc.left - prev.rc.right <= static_cast<int>(maxH * 1.15f)) {
                    mergedPara = prev.paragraphId;
                } else if (curRowCnt == 1) {
                    // 跨行段落合并：向前找最近单元素行，校验行高比、垂直行距与水平对齐
                    for (int k = static_cast<int>(i) - 1; k >= 0; --k) {
                        const auto& p = res.lines[static_cast<size_t>(k)];
                        if (p.row == cur.row) continue;
                        int pRowCnt = (p.row >= 0 && p.row < static_cast<int>(rowCount.size())) ? rowCount[static_cast<size_t>(p.row)] : 1;
                        if (pRowCnt != 1) break;
                        int pH = std::max<int>(1, p.rc.bottom - p.rc.top);
                        int refH = std::max(curH, pH);
                        int vGap = cur.rc.top - p.rc.bottom;
                        if (vGap < -refH / 2 || vGap > static_cast<int>(refH * 0.95f)) break;
                        float hRatio = static_cast<float>(std::min(curH, pH)) / static_cast<float>(refH);
                        if (hRatio < 0.68f) break;
                        int ovL = std::max<int>(cur.rc.left, p.rc.left);
                        int ovR = std::min<int>(cur.rc.right, p.rc.right);
                        int minW = std::max<int>(1, std::min<int>(cur.rc.right - cur.rc.left, p.rc.right - p.rc.left));
                        bool xOverlap = (ovR - ovL) >= static_cast<int>(minW * 0.35f);
                        bool leftAligned = std::abs(cur.rc.left - p.rc.left) <= static_cast<int>(refH * 1.4f);
                        bool firstLineIndent = (p.rc.left - cur.rc.left >= 0 && p.rc.left - cur.rc.left <= static_cast<int>(refH * 3.0f));
                        // 若上一行明显过短（像标题/段落末句），谨慎不强合
                        int pW = p.rc.right - p.rc.left;
                        int curW = cur.rc.right - cur.rc.left;
                        bool prevTooShort = (pW < curW * 0.55f && !firstLineIndent);
                        if (xOverlap && (leftAligned || firstLineIndent) && !prevTooShort) {
                            mergedPara = p.paragraphId;
                        }
                        break;
                    }
                }
            }
            cur.paragraphId = (mergedPara >= 0) ? mergedPara : nextPara++;
        }
    }
    res.plainText = formatPlainText(res.lines, L' ');
    res.isTable = formatAsTable(res.lines, bgraPixels, stridePixels, width, height, res.tableText);
    res.ok = true;
    return res;
}

std::wstring OcrEngine::formatPlainText(const std::vector<OcrLine>& lines, wchar_t between) {
    std::wstring s;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            if (lines[i].row != lines[i - 1].row) s += L"\r\n";
            else s.push_back(between);
        }
        s += lines[i].text;
    }
    return s;
}

// 几何表格还原（移植自 MrTangLuyao/sniplite/src/ocr_table.c，纯几何 + SSE2 横线检测）
bool OcrEngine::formatAsTable(const std::vector<OcrLine>& lines,
                              const uint32_t* px, int stride, int w, int h,
                              std::wstring& outTabText) {
    outTabText.clear();
    const int n = static_cast<int>(lines.size());
    if (n < 4) return false;

    // 1. 中位行高
    int hist[256]{};
    for (const auto& ln : lines) {
        int lh = std::clamp<int>(ln.rc.bottom - ln.rc.top, 0, 255);
        hist[lh]++;
    }
    int tall = 1, seen = 0, half = (n + 1) / 2;
    for (int i = 0; i < 256; ++i) {
        if ((seen += hist[i]) >= half) { tall = std::max(i, 1); break; }
    }

    // 2. 扫描多元素行的垂直空白通道作为列分割线
    struct Span { int x0, x1; };
    std::vector<Span> spans;
    for (int i = 0; i < n;) {
        int j = i + 1;
        while (j < n && lines[j].row == lines[i].row) ++j;
        if (j - i > 1) {
            for (int k = i; k < j; ++k) spans.push_back(Span{ lines[k].rc.left, lines[k].rc.right });
        }
        i = j;
    }
    if (spans.empty()) return false;
    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.x0 < b.x0; });

    constexpr int kMaxCols = 64;
    int cuts[kMaxCols]{};
    int ncut = 0;
    int reach = spans[0].x1;
    for (size_t i = 1; i < spans.size() && ncut < kMaxCols - 1; ++i) {
        int g0 = reach, g1 = spans[i].x0;
        reach = std::max(reach, spans[i].x1);
        if (g1 <= g0) continue;
        int vouch = 0;
        for (int a = 0; a < n;) {
            int b = a, left = 0, right = 0;
            for (; b < n && lines[b].row == lines[a].row; ++b) {
                left  |= (lines[b].rc.right <= g0);
                right |= (lines[b].rc.left >= g1);
            }
            vouch += (left & right);
            a = b;
        }
        if (vouch >= 2 && (g1 - g0) * 10 >= tall * (vouch >= 4 ? 3 : 10)) {
            cuts[ncut++] = (g0 + g1) / 2;
        }
    }
    if (ncut == 0) return false;

    // 3. SSE2 像素行差分检测网格横线/斑马纹（保留单元格内多行换行）
    int x0 = w, x1 = 0;
    for (const auto& ln : lines) {
        x0 = std::min<int>(x0, ln.rc.left);
        x1 = std::max<int>(x1, ln.rc.right);
    }
    x0 = std::clamp(x0, 0, w);
    x1 = std::clamp(x1, x0, w);
    int need = std::max((x1 - x0) * 6 / 10, 32);

    std::vector<int> rules;
    if (px && w > 0 && h > 1) {
        static const uint8_t kOnes[16] = { 0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4 };
        const __m128i rgb = _mm_set1_epi32(0x00FFFFFF);
        const __m128i tol = _mm_set1_epi8(12);
        const __m128i zero = _mm_setzero_si128();
        for (int y = 1; y < h && rules.size() < 2048; ++y) {
            const uint32_t* a = px + static_cast<size_t>(y) * stride;
            const uint32_t* b = a - stride;
            int same = 0, x = x0;
            int cnt4 = (x1 - x0) & ~3;
            for (; x + 4 <= x1; x += 4) {
                __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + x));
                __m128i q = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + x));
                __m128i d = _mm_and_si128(_mm_or_si128(_mm_subs_epu8(p, q), _mm_subs_epu8(q, p)), rgb);
                same += kOnes[_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_subs_epu8(d, tol), zero)))];
            }
            if (cnt4 - same < need) continue;
            if (!rules.empty() && y - rules.back() <= 3) rules.back() = y;
            else rules.push_back(y);
        }
    }

    int rows = lines.back().row + 1;
    std::vector<int> trow(rows, -1);
    int closed = 0, inside = 0, lastBand = -1;
    for (int i = 0; i < n;) {
        int j = i, top = h, bottom = 0, r = lines[i].row, band = 0;
        for (; j < n && lines[j].row == r; ++j) {
            top = std::min<int>(top, lines[j].rc.top);
            bottom = std::max<int>(bottom, lines[j].rc.bottom);
        }
        while (band < static_cast<int>(rules.size()) && rules[band] * 2 < top + bottom) ++band;
        trow[r] = (band > 0 && band < static_cast<int>(rules.size())) ? band : -1;
        if (trow[r] >= 0) {
            ++inside;
            closed += (band != lastBand);
            lastBand = band;
        }
        i = j;
    }
    bool grid = (closed >= 3 && closed * 2 >= inside);
    for (int r = 0, t = -1, band = -1; r < rows; ++r) {
        if (!grid || trow[r] < 0 || trow[r] != band) ++t;
        band = grid ? trow[r] : -1;
        trow[r] = t;
    }

    // 4. 按行列拼出 Tab 分隔单元格
    std::vector<std::wstring> cells(ncut + 1);
    int full = 0, total = 0;
    for (int i = 0; i <= n; ++i) {
        if (i == n || (i > 0 && trow[lines[i].row] != trow[lines[i - 1].row])) {
            int used = 0, lastCol = -1;
            for (int c = 0; c <= ncut; ++c) {
                if (!cells[c].empty()) { ++used; lastCol = c; }
            }
            if (total > 0) outTabText += L"\r\n";
            for (int c = 0; c <= lastCol; ++c) {
                if (c > 0) outTabText.push_back(L'\t');
                outTabText += cells[c];
                cells[c].clear();
            }
            full += (used >= 2);
            ++total;
            if (i == n) break;
        }
        const auto& ln = lines[i];
        if (ln.text.empty()) continue;
        int col = 0;
        while (col < ncut && cuts[col] <= ln.rc.left) ++col;
        auto& cell = cells[col];
        if (!cell.empty() && !(isWideCjkChar(cell.back()) && isWideCjkChar(ln.text.front()))) {
            cell.push_back(L' ');
        }
        cell += ln.text;
    }

    bool isTable = (full >= 2 && full * 5 >= total * 2);
    if (!isTable) outTabText.clear();
    return isTable;
}

} // namespace yg
