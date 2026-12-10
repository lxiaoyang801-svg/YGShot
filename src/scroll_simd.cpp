// 长截图的 AVX2 内核。整个 TU 用 /arch:AVX2 编译（CMakeLists 里单独设置），
// 因此这里的任何函数都只能由 scroll_capture.cpp 在 cpuHasAvx2() 为真时调用。
#include "scroll_simd.h"

#include <immintrin.h>

namespace scrollsimd {

// BGRA → 亮度。32 字节 = 8 个像素；每个 16 位字正好是同一像素的两个通道，
// 于是 0x00FF 掩码取到的字序列是 (B,R,B,R,...)，右移 8 位取到的字序列是 (G,A,G,A,...)，
// 用 madd 一次算完两条链，无需任何解包或重排。
void lumaRow(const uint8_t* bgra, uint8_t* dst, int pixels) {
    const __m256i m00ff = _mm256_set1_epi16(0x00FF);
    const __m256i kbr = _mm256_set1_epi32(0x004D001D);  // 字对 (29, 77) —— B 与 R
    const __m256i kg = _mm256_set1_epi32(0x00000096);   // 字对 (150, 0) —— G 与 A
    const __m256i kround = _mm256_set1_epi32(128);
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(bgra + x * 4));
        const __m256i br = _mm256_and_si256(a, m00ff);
        const __m256i ga = _mm256_srli_epi16(a, 8);
        __m256i v = _mm256_add_epi32(_mm256_madd_epi16(br, kbr), _mm256_madd_epi16(ga, kg));
        v = _mm256_srli_epi32(_mm256_add_epi32(v, kround), 8);
        const __m128i w16 = _mm_packs_epi32(_mm256_castsi256_si128(v),
                                            _mm256_extracti128_si256(v, 1));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + x), _mm_packus_epi16(w16, w16));
    }
    for (; x < pixels; ++x) {
        const uint8_t* p = bgra + x * 4;
        dst[x] = static_cast<uint8_t>((29u * p[0] + 150u * p[1] + 77u * p[2] + 128u) >> 8);
    }
}

}  // namespace scrollsimd
