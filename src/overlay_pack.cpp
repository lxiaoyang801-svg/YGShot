#include "overlay_pack.h"
#include <cstring>
#include <filesystem>

namespace yg {

namespace {

constexpr char kFooterMagic[8] = { 'Y', 'G', 'P', 'K', '0', '0', '0', '1' };

#pragma pack(push, 1)
struct OverlayEntry {
    char     name[16];
    uint64_t offset;
    uint64_t size;
    uint8_t  sha256[32];
};

struct OverlayFooter {
    char     magic[8];
    uint32_t entryCount;
    uint32_t reserved;
    uint64_t tableOffset;
};
#pragma pack(pop)

static_assert(sizeof(OverlayEntry) == 64, "OverlayEntry must be 64 bytes");
static_assert(sizeof(OverlayFooter) == 24, "OverlayFooter must be 24 bytes");

std::wstring getExePath() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    return std::wstring(buf, n);
}

std::wstring getExeDir() {
    std::filesystem::path p(getExePath());
    return p.parent_path().wstring();
}

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// ---- SHA-256 ----
constexpr uint32_t kShaK[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

inline uint32_t ror32(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

void shaBlock(uint32_t h[8], const uint8_t* p) {
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
               (uint32_t(p[i * 4 + 2]) << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        w[i] = w[i - 16] +
               (ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               w[i - 7] +
               (ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10));
    }
    std::memcpy(s, h, sizeof(s));
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = s[7] + (ror32(s[4], 6) ^ ror32(s[4], 11) ^ ror32(s[4], 25)) +
                      ((s[4] & s[5]) ^ (~s[4] & s[6])) + kShaK[i] + w[i];
        uint32_t t2 = (ror32(s[0], 2) ^ ror32(s[0], 13) ^ ror32(s[0], 22)) +
                      ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        std::memmove(s + 1, s, 7 * sizeof(uint32_t));
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) h[i] += s[i];
}

// ---- RFC 1951 Inflate (零外部依赖极简实现，参考 MrTangLuyao/sniplite MIT) ----
struct InfState {
    const uint8_t* in = nullptr;
    size_t inLen = 0, inPos = 0;
    uint64_t bits = 0;
    int nbits = 0;
    uint8_t* out = nullptr;
    size_t outLen = 0, outPos = 0;
};

constexpr int kFastBits = 10;

struct HuffTable {
    uint16_t count[16]{};
    uint16_t symbol[288]{};
    uint16_t fast[1 << kFastBits]{};
};

uint32_t takeBits(InfState& s, int n) {
    while (s.nbits < n && s.inPos < s.inLen) {
        s.bits |= static_cast<uint64_t>(s.in[s.inPos++]) << s.nbits;
        s.nbits += 8;
    }
    uint32_t v = static_cast<uint32_t>(s.bits) & ((1u << n) - 1u);
    s.bits >>= n;
    s.nbits -= n;
    return v;
}

void buildHuff(HuffTable& h, const uint8_t* lens, int n) {
    uint16_t offs[16]{};
    std::memset(h.count, 0, sizeof(h.count));
    for (int i = 0; i < n; ++i) h.count[lens[i]]++;
    h.count[0] = 0;
    offs[1] = 0;
    for (int l = 1; l < 15; ++l) offs[l + 1] = static_cast<uint16_t>(offs[l] + h.count[l]);
    for (int i = 0; i < n; ++i) {
        if (lens[i]) h.symbol[offs[lens[i]]++] = static_cast<uint16_t>(i);
    }
    uint16_t next[16]{};
    unsigned code = 0;
    for (int l = 1; l <= 15; ++l) {
        code = (code + h.count[l - 1]) << 1;
        next[l] = static_cast<uint16_t>(code);
    }
    std::memset(h.fast, 0, sizeof(h.fast));
    for (int i = 0; i < n; ++i) {
        int l = lens[i];
        if (!l) continue;
        unsigned c = next[l]++, r = 0;
        if (l > kFastBits) continue;
        for (int b = 0; b < l; ++b) r |= ((c >> b) & 1u) << (l - 1 - b);
        for (unsigned j = r; j < (1u << kFastBits); j += (1u << l)) {
            h.fast[j] = static_cast<uint16_t>((i << 4) | l);
        }
    }
}

int readHuff(InfState& s, const HuffTable& h) {
    while (s.nbits < kFastBits && s.inPos < s.inLen) {
        s.bits |= static_cast<uint64_t>(s.in[s.inPos++]) << s.nbits;
        s.nbits += 8;
    }
    uint16_t f = h.fast[s.bits & ((1u << kFastBits) - 1u)];
    if (f) {
        int len = f & 15;
        if (s.nbits < len) return -1;
        s.bits >>= len;
        s.nbits -= len;
        return f >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l <= 15; ++l) {
        if (s.nbits <= 0) {
            if (s.inPos >= s.inLen) return -1;
            s.bits |= static_cast<uint64_t>(s.in[s.inPos++]) << s.nbits;
            s.nbits += 8;
        }
        code |= static_cast<int>(s.bits & 1u);
        s.bits >>= 1;
        s.nbits--;
        int cnt = h.count[l];
        if (code - cnt < first) return h.symbol[index + (code - first)];
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

bool inflateBuffer(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen) {
    static const uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const uint16_t kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const uint8_t kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    static const uint8_t kOrd[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };

    InfState s{ src, srcLen, 0, 0, 0, dst, dstLen, 0 };
    HuffTable lit{}, dist{};
    bool finalBlock = false;

    while (!finalBlock) {
        finalBlock = takeBits(s, 1) != 0;
        uint32_t btype = takeBits(s, 2);
        if (s.nbits < 0 || btype == 3) return false;

        if (btype == 0) {
            int drop = s.nbits & 7;
            s.bits >>= drop;
            s.nbits -= drop;
            while (s.nbits >= 8) { s.inPos--; s.nbits -= 8; }
            s.bits = 0;
            if (s.inPos + 4 > s.inLen) return false;
            uint16_t len = rd16(s.in + s.inPos);
            uint16_t nlen = rd16(s.in + s.inPos + 2);
            s.inPos += 4;
            if ((len ^ 0xFFFFu) != nlen) return false;
            if (s.inPos + len > s.inLen || s.outPos + len > s.outLen) return false;
            std::memcpy(s.out + s.outPos, s.in + s.inPos, len);
            s.inPos += len;
            s.outPos += len;
            continue;
        }

        if (btype == 1) {
            uint8_t l[288], d[32];
            for (int i = 0; i < 144; ++i) l[i] = 8;
            for (int i = 144; i < 256; ++i) l[i] = 9;
            for (int i = 256; i < 280; ++i) l[i] = 7;
            for (int i = 280; i < 288; ++i) l[i] = 8;
            for (int i = 0; i < 32; ++i) d[i] = 5;
            buildHuff(lit, l, 288);
            buildHuff(dist, d, 32);
        } else {
            int hlit = static_cast<int>(takeBits(s, 5)) + 257;
            int hdist = static_cast<int>(takeBits(s, 5)) + 1;
            int hclen = static_cast<int>(takeBits(s, 4)) + 4;
            if (s.nbits < 0 || hlit > 286 || hdist > 30) return false;
            uint8_t cl[19]{};
            for (int i = 0; i < hclen; ++i) cl[kOrd[i]] = static_cast<uint8_t>(takeBits(s, 3));
            if (s.nbits < 0) return false;
            HuffTable ch{};
            buildHuff(ch, cl, 19);

            uint8_t lens[286 + 32]{};
            int total = hlit + hdist;
            for (int i = 0; i < total;) {
                int sym = readHuff(s, ch);
                if (sym < 0) return false;
                if (sym < 16) {
                    lens[i++] = static_cast<uint8_t>(sym);
                } else {
                    uint8_t val = 0;
                    int rep = 0;
                    if (sym == 16) {
                        if (i == 0) return false;
                        val = lens[i - 1];
                        rep = static_cast<int>(takeBits(s, 2)) + 3;
                    } else if (sym == 17) {
                        rep = static_cast<int>(takeBits(s, 3)) + 3;
                    } else {
                        rep = static_cast<int>(takeBits(s, 7)) + 11;
                    }
                    if (s.nbits < 0 || i + rep > total) return false;
                    while (rep--) lens[i++] = val;
                }
            }
            buildHuff(lit, lens, hlit);
            buildHuff(dist, lens + hlit, hdist);
        }

        for (;;) {
            int sym = readHuff(s, lit);
            if (sym < 0) return false;
            if (sym < 256) {
                if (s.outPos >= s.outLen) return false;
                s.out[s.outPos++] = static_cast<uint8_t>(sym);
            } else if (sym == 256) {
                break;
            } else {
                int li = sym - 257;
                if (li >= 29) return false;
                size_t len = kLenBase[li] + takeBits(s, kLenExtra[li]);
                int di = readHuff(s, dist);
                if (di < 0 || di >= 30) return false;
                size_t d = kDistBase[di] + takeBits(s, kDistExtra[di]);
                if (s.nbits < 0 || d == 0 || d > s.outPos || s.outPos + len > s.outLen) return false;
                for (size_t k = 0; k < len; ++k) {
                    s.out[s.outPos] = s.out[s.outPos - d];
                    s.outPos++;
                }
            }
        }
    }
    return s.outPos == s.outLen;
}

bool readOverlayTable(HANDLE hFile, uint64_t fileSize, std::vector<OverlayEntry>& entries) {
    if (fileSize < sizeof(OverlayFooter)) return false;
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(fileSize - sizeof(OverlayFooter));
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;

    OverlayFooter footer{};
    DWORD got = 0;
    if (!ReadFile(hFile, &footer, sizeof(footer), &got, nullptr) || got != sizeof(footer)) return false;
    if (std::memcmp(footer.magic, kFooterMagic, sizeof(kFooterMagic)) != 0) return false;
    if (footer.entryCount == 0 || footer.entryCount > 32) return false;

    const uint64_t tableBytes = static_cast<uint64_t>(footer.entryCount) * sizeof(OverlayEntry);
    if (footer.tableOffset + tableBytes > fileSize - sizeof(OverlayFooter)) return false;

    pos.QuadPart = static_cast<LONGLONG>(footer.tableOffset);
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;

    entries.resize(footer.entryCount);
    if (!ReadFile(hFile, entries.data(), static_cast<DWORD>(tableBytes), &got, nullptr) || got != tableBytes) {
        entries.clear();
        return false;
    }
    return true;
}

std::wstring utf8ToWide(const char* s, size_t n) {
    if (!s || n == 0) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring w(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), w.data(), wlen);
    return w;
}

std::wstring hexPrefix8(const uint8_t sha[32]) {
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02x%02x%02x%02x", sha[0], sha[1], sha[2], sha[3]);
    return buf;
}

} // namespace

void computeSha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    uint8_t tail[128]{};
    size_t whole = len & ~static_cast<size_t>(63);
    size_t rest = len - whole;
    size_t pad = (rest < 56) ? 64 : 128;
    for (size_t i = 0; i < whole; i += 64) shaBlock(h, data + i);
    if (rest > 0) std::memcpy(tail, data + whole, rest);
    tail[rest] = 0x80;
    uint64_t totalBits = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) tail[pad - 1 - i] = static_cast<uint8_t>(totalBits >> (i * 8));
    for (size_t i = 0; i < pad; i += 64) shaBlock(h, tail + i);
    for (int i = 0; i < 32; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - (i % 4) * 8));
}

std::wstring getAppDataRoot() {
    return (std::filesystem::path(getExeDir()) / L"data").wstring();
}

bool extractZipMemoryToDir(const uint8_t* zipData, size_t zipSize, const std::wstring& destDir,
                           std::wstring* outErr) {
    auto fail = [&](const wchar_t* msg) {
        if (outErr) *outErr = msg;
        return false;
    };
    if (!zipData || zipSize < 22) return fail(L"ZIP 数据损坏");

    // 从尾部反向扫描 EOCD (0x06054b50)
    size_t searchStart = (zipSize > 65557) ? (zipSize - 65557) : 0;
    size_t eocdPos = SIZE_MAX;
    for (size_t i = zipSize - 22; ; --i) {
        if (rd32(zipData + i) == 0x06054b50u) {
            eocdPos = i;
            break;
        }
        if (i == searchStart) break;
    }
    if (eocdPos == SIZE_MAX) return fail(L"未找到 ZIP 结尾目录");

    uint16_t totalEntries = rd16(zipData + eocdPos + 10);
    uint32_t cdSize = rd32(zipData + eocdPos + 12);
    uint32_t cdOff  = rd32(zipData + eocdPos + 16);
    if (static_cast<uint64_t>(cdOff) + cdSize > zipSize) return fail(L"ZIP 中央目录越界");

    std::error_code ec;
    std::filesystem::path basePath(destDir);
    std::filesystem::create_directories(basePath, ec);

    size_t pos = cdOff;
    for (uint16_t idx = 0; idx < totalEntries; ++idx) {
        if (pos + 46 > zipSize || rd32(zipData + pos) != 0x02014b50u) {
            return fail(L"ZIP 中央目录项损坏");
        }
        uint16_t method  = rd16(zipData + pos + 10);
        uint32_t compSz  = rd32(zipData + pos + 20);
        uint32_t uncompSz = rd32(zipData + pos + 24);
        uint16_t nameLen = rd16(zipData + pos + 28);
        uint16_t extraLen = rd16(zipData + pos + 30);
        uint16_t cmtLen  = rd16(zipData + pos + 32);
        uint32_t lfhOff  = rd32(zipData + pos + 42);
        if (pos + 46 + nameLen + extraLen + cmtLen > zipSize) return fail(L"ZIP 目录长度越界");

        std::wstring relName = utf8ToWide(reinterpret_cast<const char*>(zipData + pos + 46), nameLen);
        pos += 46 + nameLen + extraLen + cmtLen;

        if (relName.empty() || relName.back() == L'/' || relName.back() == L'\\') continue;
        // 剥离单层顶目录前缀（例如 ocr/onnxruntime.dll -> onnxruntime.dll），并防止路径穿越
        for (auto& ch : relName) if (ch == L'/') ch = L'\\';
        if (relName.find(L"..") != std::wstring::npos || relName[0] == L'\\' || relName.find(L':') != std::wstring::npos) {
            continue;
        }
        size_t slash = relName.find(L'\\');
        if (slash != std::wstring::npos) {
            relName = relName.substr(slash + 1);
            if (relName.empty()) continue;
        }

        if (static_cast<uint64_t>(lfhOff) + 30 > zipSize || rd32(zipData + lfhOff) != 0x04034b50u) {
            return fail(L"ZIP 本地文件头损坏");
        }
        uint16_t lfhNameLen  = rd16(zipData + lfhOff + 26);
        uint16_t lfhExtraLen = rd16(zipData + lfhOff + 28);
        size_t dataOff = static_cast<size_t>(lfhOff) + 30 + lfhNameLen + lfhExtraLen;
        if (dataOff + compSz > zipSize) return fail(L"ZIP 文件数据越界");
        if (uncompSz > 512ull * 1024 * 1024 ||
            (method == 8 && compSz > 0 && static_cast<uint64_t>(uncompSz) / compSz > 1000)) {
            return fail(L"ZIP 文件解压尺寸异常");
        }

        std::vector<uint8_t> outBuf(uncompSz);
        if (method == 0) {
            if (compSz != uncompSz) return fail(L"ZIP Stored 大小不一致");
            if (uncompSz > 0) std::memcpy(outBuf.data(), zipData + dataOff, uncompSz);
        } else if (method == 8) {
            if (!inflateBuffer(zipData + dataOff, compSz, outBuf.data(), uncompSz)) {
                return fail(L"ZIP Deflate 解压失败");
            }
        } else {
            return fail(L"不支持的 ZIP 压缩算法");
        }

        std::filesystem::path target = basePath / relName;
        std::filesystem::create_directories(target.parent_path(), ec);
        std::filesystem::path tmpFile = target;
        tmpFile += L".tmp";

        HANDLE hf = CreateFileW(tmpFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return fail(L"写入释放文件失败");
        DWORD written = 0;
        bool writeOk = (uncompSz == 0) ||
                       (WriteFile(hf, outBuf.data(), uncompSz, &written, nullptr) && written == uncompSz);
        CloseHandle(hf);
        if (!writeOk) {
            DeleteFileW(tmpFile.c_str());
            return fail(L"写入释放文件不完整");
        }
        if (!MoveFileExW(tmpFile.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpFile.c_str());
            return fail(L"释放组件文件失败");
        }
    }
    return true;
}

bool hasEmbeddedPack(const char* packName) {
    if (!packName) return false;
    HANDLE hf = CreateFileW(getExePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    std::vector<OverlayEntry> entries;
    bool found = false;
    if (GetFileSizeEx(hf, &fsz) && readOverlayTable(hf, static_cast<uint64_t>(fsz.QuadPart), entries)) {
        for (const auto& e : entries) {
            if (std::strncmp(e.name, packName, sizeof(e.name)) == 0) {
                found = true;
                break;
            }
        }
    }
    CloseHandle(hf);
    return found;
}

bool isValidPackDir(const char* packName, const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || std::filesystem::is_empty(dir, ec)) return false;
    if (std::strcmp(packName, "translate") == 0) {
        return std::filesystem::is_regular_file(dir / L"bergamot.dll", ec) &&
               std::filesystem::is_directory(dir / L"models", ec);
    }
    if (std::strcmp(packName, "ocr") == 0) {
        return std::filesystem::is_regular_file(dir / L"onnxruntime.dll", ec);
    }
    return true;
}

std::wstring getTranslateMissingHint() {
    std::filesystem::path dir = std::filesystem::path(getExeDir()) / L"translate";
    return L"未检测到离线翻译依赖，请将 translate 依赖文件夹放到程序同目录：\r\n" +
           dir.wstring() +
           L"\r\n（目录内需包含 bergamot.dll 与 models 文件夹）";
}

bool ensurePackReady(const char* packName, std::wstring& outDir, std::wstring* outErr) {
    std::wstring wPack = utf8ToWide(packName, std::strlen(packName));
    std::error_code ec;

    // 1. 优先允许 EXE 同目录直接摆放组件文件夹（如 <exeDir>\translate 或 <exeDir>\ocr），
    //    同时防呆兼容解压多套一层子目录（如 <exeDir>\translate\translate\）
    std::filesystem::path beside = std::filesystem::path(getExeDir()) / wPack;
    if (isValidPackDir(packName, beside)) {
        outDir = beside.wstring();
        return true;
    }
    if (isValidPackDir(packName, beside / wPack)) {
        outDir = (beside / wPack).wstring();
        return true;
    }

    // 2. 检查当前 EXE 尾部 PE Overlay 是否内嵌该子包
    HANDLE hf = CreateFileW(getExePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER fsz{};
        std::vector<OverlayEntry> entries;
        if (GetFileSizeEx(hf, &fsz) && readOverlayTable(hf, static_cast<uint64_t>(fsz.QuadPart), entries)) {
            for (const auto& e : entries) {
                if (std::strncmp(e.name, packName, sizeof(e.name)) != 0) continue;
                std::filesystem::path dest = std::filesystem::path(getAppDataRoot()) / L"runtime" /
                                             (wPack + L"_" + hexPrefix8(e.sha256));
                std::filesystem::path readyFlag = dest / L".ready";
                if (std::filesystem::exists(readyFlag, ec)) {
                    CloseHandle(hf);
                    outDir = dest.wstring();
                    return true;
                }
                if (e.offset + e.size > static_cast<uint64_t>(fsz.QuadPart) || e.size > 512ull * 1024 * 1024) {
                    CloseHandle(hf);
                    if (outErr) *outErr = L"内嵌组件包索引异常";
                    return false;
                }
                std::vector<uint8_t> zipBuf(static_cast<size_t>(e.size));
                LARGE_INTEGER pos{};
                pos.QuadPart = static_cast<LONGLONG>(e.offset);
                DWORD totalRead = 0;
                bool readOk = SetFilePointerEx(hf, pos, nullptr, FILE_BEGIN) != FALSE;
                while (readOk && totalRead < e.size) {
                    DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(16 * 1024 * 1024, e.size - totalRead));
                    DWORD got = 0;
                    if (!ReadFile(hf, zipBuf.data() + totalRead, chunk, &got, nullptr) || got == 0) {
                        readOk = false;
                        break;
                    }
                    totalRead += got;
                }
                CloseHandle(hf);
                if (!readOk) {
                    if (outErr) *outErr = L"读取 EXE 内嵌组件失败";
                    return false;
                }
                uint8_t actualSha[32]{};
                computeSha256(zipBuf.data(), zipBuf.size(), actualSha);
                if (std::memcmp(actualSha, e.sha256, 32) != 0) {
                    if (outErr) *outErr = L"内嵌组件 SHA-256 校验失败";
                    return false;
                }
                if (!extractZipMemoryToDir(zipBuf.data(), zipBuf.size(), dest.wstring(), outErr)) {
                    return false;
                }
                // 写入就绪标记，后续秒开跳过解压
                HANDLE rf = CreateFileW(readyFlag.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (rf != INVALID_HANDLE_VALUE) CloseHandle(rf);
                outDir = dest.wstring();
                return true;
            }
        }
        CloseHandle(hf);
    }

    // 3. 兜底检查 runtime\<packName>（外部下载安装的离线包目录）
    std::filesystem::path downloaded = std::filesystem::path(getAppDataRoot()) / L"runtime" / wPack;
    if (isValidPackDir(packName, downloaded)) {
        outDir = downloaded.wstring();
        return true;
    }

    if (outErr) {
        if (std::strcmp(packName, "translate") == 0) {
            *outErr = getTranslateMissingHint();
        } else {
            *outErr = L"未找到本地组件包，请确认已放置在程序目录或使用完整版 EXE";
        }
    }
    return false;
}

} // namespace yg
