#pragma once
#include "common.h"

#include <array>

namespace yg {

// 纯 C++ 零外部依赖 GIF89a 编码器：
// 每帧基于 5-bit 色彩直方图中位切分（Median Cut）自适应生成 256 色局部调色板 + 标准可变位宽 LZW 压缩，
// 兼顾屏幕文字/代码高亮清晰度与输出体积。
class GifEncoder {
public:
    GifEncoder() = default;
    ~GifEncoder() { close(); }

    GifEncoder(const GifEncoder&) = delete;
    GifEncoder& operator=(const GifEncoder&) = delete;

    bool begin(const std::wstring& path, int width, int height, bool loopForever = true);
    bool addFrameBgra(const uint8_t* bgraTopDown, int delayCentiseconds);
    bool finish();
    void close();

    int width() const { return w_; }
    int height() const { return h_; }
    int frameCount() const { return frames_; }

private:
    bool writeBytes(const void* data, size_t size);
    bool writeByte(uint8_t b);
    bool writeU16(uint16_t v);

    HANDLE hf_ = INVALID_HANDLE_VALUE;
    int w_ = 0;
    int h_ = 0;
    int frames_ = 0;
    bool finished_ = false;
    std::vector<uint8_t> prevBgra_;
    std::vector<uint8_t> outBuf_;

    // 跨帧复用的调色板 + 5-bit LUT（屏幕录制相邻帧画面高度相似，复用可省掉每帧中位切分的全部开销）
    std::array<uint8_t, 256 * 3> cachedPalette_{};
    std::vector<uint8_t> cachedLut_;   // 32768 项：15-bit RGB key -> 调色板索引
    std::vector<uint8_t> cachedSeen_;  // 32768 项：该 key 是否曾出现在建表帧里
    int framesSinceRebuild_ = 0;
    bool cachedValid_ = false;
};

} // namespace yg
