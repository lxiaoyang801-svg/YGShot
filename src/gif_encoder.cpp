#include "gif_encoder.h"
#include <array>
#include <cstring>

namespace yg {

namespace {

struct HistEntry {
    uint32_t count = 0;
    uint64_t sumR = 0;
    uint64_t sumG = 0;
    uint64_t sumB = 0;
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint16_t key = 0;
};

struct ColorBox {
    size_t begin = 0;
    size_t end = 0;
    uint64_t totalCount = 0;
    int rangeR = 0, rangeG = 0, rangeB = 0;

    int maxRange() const { return std::max({ rangeR, rangeG, rangeB }); }
};

void computeBoxBounds(const std::vector<HistEntry>& entries, ColorBox& box) {
    uint8_t minR = 255, maxR = 0, minG = 255, maxG = 0, minB = 255, maxB = 0;
    uint64_t cnt = 0;
    for (size_t i = box.begin; i < box.end; ++i) {
        const auto& e = entries[i];
        if (e.r < minR) minR = e.r;
        if (e.r > maxR) maxR = e.r;
        if (e.g < minG) minG = e.g;
        if (e.g > maxG) maxG = e.g;
        if (e.b < minB) minB = e.b;
        if (e.b > maxB) maxB = e.b;
        cnt += e.count;
    }
    box.totalCount = cnt;
    box.rangeR = maxR - minR;
    box.rangeG = maxG - minG;
    box.rangeB = maxB - minB;
}

// 中位切分生成最优 256 色调色板（RGB 顺序，共 256*3 字节）与 5-bit LUT 映射表
void buildAdaptivePalette(const uint8_t* bgra, int w, int h, size_t maxColors,
                          std::array<uint8_t, 256 * 3>& outPalette,
                          std::vector<uint8_t>& outLut32k,
                          std::vector<uint8_t>* outSeen = nullptr) {
    constexpr size_t kLutSize = 32768;
    std::vector<uint32_t> cnt(kLutSize, 0);
    std::vector<uint64_t> sumR(kLutSize, 0);
    std::vector<uint64_t> sumG(kLutSize, 0);
    std::vector<uint64_t> sumB(kLutSize, 0);

    const size_t totalPx = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t step = (totalPx > 400000) ? 2 : 1;
    for (size_t i = 0; i < totalPx; i += step) {
        const uint8_t* p = bgra + i * 4;
        uint16_t key = static_cast<uint16_t>(((p[2] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[0] >> 3));
        ++cnt[key];
        sumR[key] += p[2];
        sumG[key] += p[1];
        sumB[key] += p[0];
    }

    std::vector<HistEntry> entries;
    entries.reserve(2048);
    for (size_t k = 0; k < kLutSize; ++k) {
        if (cnt[k] == 0) continue;
        HistEntry e;
        e.count = cnt[k];
        e.sumR = sumR[k];
        e.sumG = sumG[k];
        e.sumB = sumB[k];
        e.r = static_cast<uint8_t>(e.sumR / e.count);
        e.g = static_cast<uint8_t>(e.sumG / e.count);
        e.b = static_cast<uint8_t>(e.sumB / e.count);
        e.key = static_cast<uint16_t>(k);
        entries.push_back(e);
    }

    outPalette.fill(0);
    outLut32k.assign(kLutSize, 0);
    if (outSeen) outSeen->assign(kLutSize, 0);

    if (entries.empty()) return;

    std::vector<ColorBox> boxes;
    boxes.reserve(256);
    ColorBox initBox{};
    initBox.begin = 0;
    initBox.end = entries.size();
    computeBoxBounds(entries, initBox);
    boxes.push_back(initBox);

    while (boxes.size() < maxColors) {
        size_t bestIdx = SIZE_MAX;
        uint64_t bestScore = 0;
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (boxes[i].end - boxes[i].begin < 2) continue;
            int mr = boxes[i].maxRange();
            if (mr <= 0) continue;
            uint64_t score = static_cast<uint64_t>(mr) * boxes[i].totalCount;
            if (score > bestScore) {
                bestScore = score;
                bestIdx = i;
            }
        }
        if (bestIdx == SIZE_MAX) break;

        ColorBox box = boxes[bestIdx];
        int axis = 0;
        if (box.rangeG >= box.rangeR && box.rangeG >= box.rangeB) axis = 1;
        else if (box.rangeB >= box.rangeR && box.rangeB >= box.rangeG) axis = 2;

        std::sort(entries.begin() + static_cast<ptrdiff_t>(box.begin),
                  entries.begin() + static_cast<ptrdiff_t>(box.end),
                  [axis](const HistEntry& a, const HistEntry& b) {
                      if (axis == 0) return a.r < b.r;
                      if (axis == 1) return a.g < b.g;
                      return a.b < b.b;
                  });

        uint64_t half = box.totalCount / 2;
        uint64_t acc = 0;
        size_t mid = box.begin + 1;
        for (size_t i = box.begin; i + 1 < box.end; ++i) {
            acc += entries[i].count;
            mid = i + 1;
            if (acc >= half) break;
        }

        ColorBox leftBox{ box.begin, mid, 0, 0, 0, 0 };
        ColorBox rightBox{ mid, box.end, 0, 0, 0, 0 };
        computeBoxBounds(entries, leftBox);
        computeBoxBounds(entries, rightBox);
        boxes[bestIdx] = leftBox;
        boxes.push_back(rightBox);
    }

    const size_t palCount = std::min<size_t>(maxColors, boxes.size());
    for (size_t i = 0; i < palCount; ++i) {
        uint64_t sr = 0, sg = 0, sb = 0, sc = 0;
        for (size_t j = boxes[i].begin; j < boxes[i].end; ++j) {
            sr += entries[j].sumR;
            sg += entries[j].sumG;
            sb += entries[j].sumB;
            sc += entries[j].count;
            outLut32k[entries[j].key] = static_cast<uint8_t>(i);
            if (outSeen) (*outSeen)[entries[j].key] = 1;
        }
        if (sc > 0) {
            outPalette[i * 3 + 0] = static_cast<uint8_t>(sr / sc);
            outPalette[i * 3 + 1] = static_cast<uint8_t>(sg / sc);
            outPalette[i * 3 + 2] = static_cast<uint8_t>(sb / sc);
        }
    }

    // 若抽样步长 > 1，为未采样到的少量桶补最近邻映射
    if (step > 1) {
        for (size_t i = 0; i < totalPx; ++i) {
            const uint8_t* p = bgra + i * 4;
            uint16_t key = static_cast<uint16_t>(((p[2] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[0] >> 3));
            if (cnt[key] != 0) continue;
            int bestDist = 0x7FFFFFFF;
            uint8_t bestIdx = 0;
            for (size_t c = 0; c < palCount; ++c) {
                int dr = int(p[2]) - int(outPalette[c * 3 + 0]);
                int dg = int(p[1]) - int(outPalette[c * 3 + 1]);
                int db = int(p[0]) - int(outPalette[c * 3 + 2]);
                int d = dr * dr + dg * dg + db * db;
                if (d < bestDist) {
                    bestDist = d;
                    bestIdx = static_cast<uint8_t>(c);
                }
            }
            outLut32k[key] = bestIdx;
            cnt[key] = 1;
            if (outSeen) (*outSeen)[key] = 1;
        }
    }
}

// 标准 GIF 可变位宽 LZW 压缩（支持 2..8 bit 最小码宽，最大 12-bit 4096 码表，自动分 255 字节子块）
void writeLzwSubBlocks(const std::vector<uint8_t>& indices, std::vector<uint8_t>& out, int minCodeSize = 8) {
    const int kMinCodeSize = std::clamp(minCodeSize, 2, 8);
    const int kClearCode = 1 << kMinCodeSize;
    const int kEoiCode = kClearCode + 1;
    constexpr int kMaxCode = 4095;

    out.push_back(static_cast<uint8_t>(kMinCodeSize));

    uint8_t subBlock[256]{};
    int subLen = 0;
    uint32_t bitBuf = 0;
    int bitCnt = 0;

    auto flushSub = [&]() {
        if (subLen > 0) {
            out.push_back(static_cast<uint8_t>(subLen));
            out.insert(out.end(), subBlock, subBlock + subLen);
            subLen = 0;
        }
    };
    auto emitCode = [&](int code, int codeSize) {
        bitBuf |= static_cast<uint32_t>(code) << bitCnt;
        bitCnt += codeSize;
        while (bitCnt >= 8) {
            subBlock[subLen++] = static_cast<uint8_t>(bitBuf & 0xFFu);
            if (subLen == 255) flushSub();
            bitBuf >>= 8;
            bitCnt -= 8;
        }
    };

    // 开放寻址哈希表（(prefix << 8) | suffix -> code），极低内存且 O(1) 查找
    constexpr size_t kHashSize = 8192;
    constexpr size_t kHashMask = kHashSize - 1;
    std::vector<int32_t> tableKey(kHashSize, -1);
    std::vector<uint16_t> tableVal(kHashSize, 0);

    int nextCode = kEoiCode + 1;
    int codeSize = kMinCodeSize + 1;
    auto resetDict = [&]() {
        std::fill(tableKey.begin(), tableKey.end(), -1);
        nextCode = kEoiCode + 1;
        codeSize = kMinCodeSize + 1;
    };

    emitCode(kClearCode, codeSize);
    if (!indices.empty()) {
        int prefix = indices[0];
        for (size_t i = 1; i < indices.size(); ++i) {
            int k = indices[i];
            int32_t key = (prefix << 8) | k;
            size_t slot = (static_cast<size_t>(key) * 2654435761u) & kHashMask;
            int found = -1;
            while (tableKey[slot] != -1) {
                if (tableKey[slot] == key) {
                    found = tableVal[slot];
                    break;
                }
                slot = (slot + 1) & kHashMask;
            }
            if (found >= 0) {
                prefix = found;
            } else {
                emitCode(prefix, codeSize);
                if (nextCode <= kMaxCode) {
                    tableKey[slot] = key;
                    tableVal[slot] = static_cast<uint16_t>(nextCode);
                    if (nextCode == (1 << codeSize) && codeSize < 12) {
                        ++codeSize;
                    }
                    ++nextCode;
                } else {
                    emitCode(kClearCode, codeSize);
                    resetDict();
                }
                prefix = k;
            }
        }
        emitCode(prefix, codeSize);
    }
    emitCode(kEoiCode, codeSize);
    if (bitCnt > 0) {
        subBlock[subLen++] = static_cast<uint8_t>(bitBuf & 0xFFu);
    }
    flushSub();
    out.push_back(0x00); // Block Terminator
}

} // namespace

bool GifEncoder::writeBytes(const void* data, size_t size) {
    if (hf_ == INVALID_HANDLE_VALUE) return false;
    if (size == 0) return true;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t left = size;
    while (left > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(hf_, p, chunk, &written, nullptr) || written != chunk) {
            return false;
        }
        p += chunk;
        left -= chunk;
    }
    return true;
}

bool GifEncoder::writeByte(uint8_t b) {
    return writeBytes(&b, 1);
}

bool GifEncoder::writeU16(uint16_t v) {
    uint8_t buf[2] = { static_cast<uint8_t>(v & 0xFFu), static_cast<uint8_t>((v >> 8) & 0xFFu) };
    return writeBytes(buf, 2);
}

bool GifEncoder::begin(const std::wstring& path, int width, int height, bool loopForever) {
    close();
    if (path.empty() || width <= 0 || height <= 0 || width > 65535 || height > 65535) return false;

    hf_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf_ == INVALID_HANDLE_VALUE) return false;

    w_ = width;
    h_ = height;
    frames_ = 0;
    finished_ = false;

    // Header + Logical Screen Descriptor（无全局调色板，每帧独立局部 256 色表）
    uint8_t hdr[13] = {
        'G', 'I', 'F', '8', '9', 'a',
        static_cast<uint8_t>(w_ & 0xFF), static_cast<uint8_t>((w_ >> 8) & 0xFF),
        static_cast<uint8_t>(h_ & 0xFF), static_cast<uint8_t>((h_ >> 8) & 0xFF),
        0x70, // GCT=0, ColorRes=7 (8bit), Sort=0, GCTSize=0
        0x00, // Background Index
        0x00  // Pixel Aspect Ratio
    };
    if (!writeBytes(hdr, sizeof(hdr))) {
        close();
        return false;
    }

    if (loopForever) {
        // NETSCAPE2.0 无限循环扩展块
        const uint8_t ext[19] = {
            0x21, 0xFF, 0x0B,
            'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
            0x03, 0x01, 0x00, 0x00, 0x00
        };
        if (!writeBytes(ext, sizeof(ext))) {
            close();
            return false;
        }
    }
    return true;
}

bool GifEncoder::addFrameBgra(const uint8_t* bgraTopDown, int delayCentiseconds) {
    if (hf_ == INVALID_HANDLE_VALUE || !bgraTopDown || finished_) return false;
    int delayCs = std::clamp(delayCentiseconds, 2, 6000);

    const size_t fullBytes = static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4;
    int subX = 0, subY = 0, subW = w_, subH = h_;
    bool useTransparency = false;
    constexpr uint8_t kTransIdx = 255;

    // 从第 2 帧开始执行脏矩形检测 + 未变化像素透明差分（大幅提速且屏幕录屏 GIF 体积减少 50%~80%）
    if (frames_ > 0 && prevBgra_.size() == fullBytes) {
        int minX = w_, minY = h_, maxX = -1, maxY = -1;
        const size_t rowBytes = static_cast<size_t>(w_) * 4;
        for (int y = 0; y < h_; ++y) {
            const uint8_t* curRow = bgraTopDown + static_cast<size_t>(y) * rowBytes;
            const uint8_t* prevRow = prevBgra_.data() + static_cast<size_t>(y) * rowBytes;
            for (int x = 0; x < w_; ++x) {
                const uint8_t* c = curRow + static_cast<size_t>(x) * 4;
                const uint8_t* p = prevRow + static_cast<size_t>(x) * 4;
                if (std::abs(int(c[0]) - int(p[0])) > 2 ||
                    std::abs(int(c[1]) - int(p[1])) > 2 ||
                    std::abs(int(c[2]) - int(p[2])) > 2) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        useTransparency = true;
        if (maxX < minX || maxY < minY) {
            // 完全静止帧：写入 1x1 透明像素占位，几乎零开销
            subX = 0; subY = 0; subW = 1; subH = 1;
        } else {
            subX = minX;
            subY = minY;
            subW = maxX - minX + 1;
            subH = maxY - minY + 1;
        }
    }

    const size_t subPx = static_cast<size_t>(subW) * static_cast<size_t>(subH);
    std::array<uint8_t, 256 * 3> palette{};
    std::vector<uint8_t> indices(subPx, kTransIdx);

    bool tinyPalette = false;
    uint8_t transIdx = kTransIdx;
    int lzwMinCodeSize = 8;
    uint8_t packedLct = 0x87; // 256 色局部色表：Local Color Table Flag=1, Size=2^(7+1)=256

    if (useTransparency && subW == 1 && subH == 1 && prevBgra_.size() == fullBytes) {
        // 1x1 静止/单像素帧采用极简 2 色局部色表（仅 6 字节，每帧省掉 762 字节，100% 符合 GIF89a 规范）
        tinyPalette = true;
        transIdx = 1;
        lzwMinCodeSize = 2;
        packedLct = 0x80; // Local Color Table Flag=1, Size=2^(0+1)=2
        const size_t pxOff = (static_cast<size_t>(subY) * static_cast<size_t>(w_) + static_cast<size_t>(subX)) * 4;
        const uint8_t* c = bgraTopDown + pxOff;
        const uint8_t* p = prevBgra_.data() + pxOff;
        if (std::abs(int(c[0]) - int(p[0])) <= 2 &&
            std::abs(int(c[1]) - int(p[1])) <= 2 &&
            std::abs(int(c[2]) - int(p[2])) <= 2) {
            indices[0] = transIdx;
        } else {
            palette[0] = c[2]; palette[1] = c[1]; palette[2] = c[0];
            indices[0] = 0;
        }
    } else {
        std::vector<uint8_t> subBgra;
        const uint8_t* quantSrc = bgraTopDown;
        if (subX != 0 || subY != 0 || subW != w_ || subH != h_) {
            subBgra.resize(subPx * 4);
            const size_t fullStride = static_cast<size_t>(w_) * 4;
            const size_t subStride = static_cast<size_t>(subW) * 4;
            for (int y = 0; y < subH; ++y) {
                std::memcpy(subBgra.data() + static_cast<size_t>(y) * subStride,
                            bgraTopDown + static_cast<size_t>(subY + y) * fullStride + static_cast<size_t>(subX) * 4,
                            subStride);
            }
            quantSrc = subBgra.data();
        }

        std::vector<uint8_t> lut;
        bool reusedPalette = false;
        // 屏幕录制相邻帧画面高度相似：只要本帧没出现建表帧里没有的新颜色、且脏区不大、距上次建表不超过 20 帧，
        // 就直接复用上帧的调色板 + LUT，跳过 32768 桶直方图与中位切分（GIF 导出 CPU 的主要开销）。
        if (cachedValid_ && cachedLut_.size() == 32768 && cachedSeen_.size() == 32768 &&
            framesSinceRebuild_ < 20 && !useTransparency &&
            subPx <= static_cast<size_t>(w_) * static_cast<size_t>(h_) * 3 / 4) {
            bool allSeen = true;
            for (int y = 0; y < subH && allSeen; ++y) {
                const uint8_t* row = quantSrc + static_cast<size_t>(y) * static_cast<size_t>(subW) * 4;
                for (int x = 0; x < subW; ++x) {
                    const uint8_t* c = row + static_cast<size_t>(x) * 4;
                    const uint16_t key = static_cast<uint16_t>(((c[2] >> 3) << 10) | ((c[1] >> 3) << 5) | (c[0] >> 3));
                    if (!cachedSeen_[key]) { allSeen = false; break; }
                    indices[static_cast<size_t>(y) * static_cast<size_t>(subW) + static_cast<size_t>(x)] =
                        cachedLut_[key];
                }
            }
            if (allSeen) {
                reusedPalette = true;
                palette = cachedPalette_;
                ++framesSinceRebuild_;
            }
        }
        if (!reusedPalette) {
            buildAdaptivePalette(quantSrc, subW, subH, useTransparency ? 255 : 256, palette, lut,
                                 useTransparency ? nullptr : &cachedSeen_);
            // 只有不透明帧才写入缓存：差分透明帧的调色板带透明索引，不能拿来给后续整帧复用
            if (!useTransparency) {
                cachedPalette_ = palette;
                cachedLut_ = lut;
                cachedValid_ = true;
                framesSinceRebuild_ = 0;
            }
        }

        const size_t fullStride = static_cast<size_t>(w_) * 4;
        for (int y = 0; y < subH; ++y) {
            const uint8_t* curRow = bgraTopDown + static_cast<size_t>(subY + y) * fullStride + static_cast<size_t>(subX) * 4;
            const uint8_t* prevRow = useTransparency ? (prevBgra_.data() + static_cast<size_t>(subY + y) * fullStride + static_cast<size_t>(subX) * 4) : nullptr;
            uint8_t* dstIdx = indices.data() + static_cast<size_t>(y) * static_cast<size_t>(subW);
            for (int x = 0; x < subW; ++x) {
                const uint8_t* c = curRow + static_cast<size_t>(x) * 4;
                if (useTransparency && prevRow) {
                    const uint8_t* p = prevRow + static_cast<size_t>(x) * 4;
                    if (std::abs(int(c[0]) - int(p[0])) <= 2 &&
                        std::abs(int(c[1]) - int(p[1])) <= 2 &&
                        std::abs(int(c[2]) - int(p[2])) <= 2) {
                        dstIdx[x] = kTransIdx;
                        continue;
                    }
                }
                uint16_t key = static_cast<uint16_t>(((c[2] >> 3) << 10) | ((c[1] >> 3) << 5) | (c[0] >> 3));
                dstIdx[x] = lut[key];
            }
        }
    }

    prevBgra_.assign(bgraTopDown, bgraTopDown + fullBytes);

    outBuf_.clear();
    outBuf_.reserve(subPx / 2 + 1024);

    // Graphic Control Extension（Disposal=DoNotDispose，差分帧启用透明色索引）
    outBuf_.push_back(0x21);
    outBuf_.push_back(0xF9);
    outBuf_.push_back(0x04);
    outBuf_.push_back(useTransparency ? 0x05 : 0x04);
    outBuf_.push_back(static_cast<uint8_t>(delayCs & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>((delayCs >> 8) & 0xFF));
    outBuf_.push_back(useTransparency ? transIdx : 0x00);
    outBuf_.push_back(0x00);

    // Image Descriptor（脏矩形区域 + 自适应局部色表：1x1 静止帧 2 色 6 字节 / 常规帧 256 色 768 字节）
    outBuf_.push_back(0x2C);
    outBuf_.push_back(static_cast<uint8_t>(subX & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>((subX >> 8) & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>(subY & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>((subY >> 8) & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>(subW & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>((subW >> 8) & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>(subH & 0xFF));
    outBuf_.push_back(static_cast<uint8_t>((subH >> 8) & 0xFF));
    outBuf_.push_back(packedLct);

    const size_t palBytes = tinyPalette ? 6u : palette.size();
    outBuf_.insert(outBuf_.end(), palette.begin(), palette.begin() + static_cast<ptrdiff_t>(palBytes));
    writeLzwSubBlocks(indices, outBuf_, lzwMinCodeSize);

    if (!writeBytes(outBuf_.data(), outBuf_.size())) {
        return false;
    }
    ++frames_;
    return true;
}

bool GifEncoder::finish() {
    if (hf_ == INVALID_HANDLE_VALUE) return false;
    if (!finished_) {
        if (!writeByte(0x3B)) { // GIF Trailer
            close();
            return false;
        }
        finished_ = true;
    }
    close();
    return true;
}

void GifEncoder::close() {
    if (hf_ != INVALID_HANDLE_VALUE) {
        CloseHandle(hf_);
        hf_ = INVALID_HANDLE_VALUE;
    }
    prevBgra_.clear();
    prevBgra_.shrink_to_fit();
    outBuf_.clear();
    outBuf_.shrink_to_fit();
    cachedLut_.clear();
    cachedSeen_.clear();
    cachedValid_ = false;
    framesSinceRebuild_ = 0;
}

} // namespace yg
