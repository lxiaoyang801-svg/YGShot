#include "history.h"
#include "capture.h"
#include "overlay_pack.h"
#include <ctime>
#include <filesystem>
#include <cwctype>

namespace yg {

namespace {

std::string wideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring escapeField(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\r') out += L"\\r";
        else if (c == L'\n') out += L"\\n";
        else out.push_back(c);
    }
    return out;
}

std::wstring unescapeField(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size()) {
            wchar_t nx = s[++i];
            if (nx == L't') out.push_back(L'\t');
            else if (nx == L'r') out.push_back(L'\r');
            else if (nx == L'n') out.push_back(L'\n');
            else out.push_back(nx);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::wstring toLowerW(const std::wstring& s) {
    std::wstring r = s;
    for (wchar_t& c : r) c = static_cast<wchar_t>(std::towlower(c));
    return r;
}

std::wstring trimTagW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    std::wstring out = s.substr(a, b - a);
    out.erase(std::remove(out.begin(), out.end(), L'|'), out.end());
    return out;
}

std::vector<std::wstring> splitTagsW(const std::wstring& raw) {
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t bar = raw.find(L'|', pos);
        std::wstring item = trimTagW(bar == std::wstring::npos ? raw.substr(pos) : raw.substr(pos, bar - pos));
        if (!item.empty()) {
            bool dup = false;
            for (const auto& ex : out) {
                if (_wcsicmp(ex.c_str(), item.c_str()) == 0) { dup = true; break; }
            }
            if (!dup) out.push_back(std::move(item));
        }
        if (bar == std::wstring::npos) break;
        pos = bar + 1;
    }
    return out;
}

std::wstring joinTagsW(const std::vector<std::wstring>& tags) {
    std::wstring out;
    for (size_t i = 0; i < tags.size(); ++i) {
        if (i > 0) out += L'|';
        out += tags[i];
    }
    return out;
}

ImageBuffer buildThumbnail(const ImageBuffer& src, int maxDim = 360) {
    if (src.empty()) return {};
    if (src.width <= maxDim && src.height <= maxDim) return src;
    float scale = std::min(static_cast<float>(maxDim) / src.width, static_cast<float>(maxDim) / src.height);
    int tw = std::max(1, static_cast<int>(std::lround(src.width * scale)));
    int th = std::max(1, static_cast<int>(std::lround(src.height * scale)));

    ImageBuffer dst;
    dst.width = tw;
    dst.height = th;
    dst.pixels.resize(static_cast<size_t>(tw) * th * 4);

    for (int y = 0; y < th; ++y) {
        int sy0 = (y * src.height) / th;
        int sy1 = std::max(sy0 + 1, ((y + 1) * src.height) / th);
        sy1 = std::min(sy1, src.height);
        int stepY = std::max(1, (sy1 - sy0) / 4);
        uint8_t* outRow = dst.pixels.data() + static_cast<size_t>(y) * tw * 4;
        for (int x = 0; x < tw; ++x) {
            int sx0 = (x * src.width) / tw;
            int sx1 = std::max(sx0 + 1, ((x + 1) * src.width) / tw);
            sx1 = std::min(sx1, src.width);
            int stepX = std::max(1, (sx1 - sx0) / 4);
            uint64_t sb = 0, sg = 0, sr = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy += stepY) {
                const uint8_t* inRow = src.pixels.data() + static_cast<size_t>(sy) * src.width * 4;
                for (int sx = sx0; sx < sx1; sx += stepX) {
                    sb += inRow[sx * 4 + 0];
                    sg += inRow[sx * 4 + 1];
                    sr += inRow[sx * 4 + 2];
                    ++cnt;
                }
            }
            if (cnt == 0) cnt = 1;
            outRow[x * 4 + 0] = static_cast<uint8_t>(sb / cnt);
            outRow[x * 4 + 1] = static_cast<uint8_t>(sg / cnt);
            outRow[x * 4 + 2] = static_cast<uint8_t>(sr / cnt);
            outRow[x * 4 + 3] = 255;
        }
    }
    return dst;
}

} // namespace

HistoryStore& HistoryStore::instance() {
    static HistoryStore inst;
    return inst;
}

void HistoryStore::setCustomRoot(const std::wstring& dir) {
    std::lock_guard<std::mutex> lock(mtx_);
    customRoot_ = dir;
    loaded_ = false;
    entries_.clear();
}

std::wstring HistoryStore::rootDir() const {
    if (!customRoot_.empty()) return customRoot_;
    return (std::filesystem::path(getAppDataRoot()) / L"history").wstring();
}

std::wstring HistoryStore::imagePathOf(uint64_t id) const {
    return (std::filesystem::path(rootDir()) / L"images" / (std::to_wstring(id) + L".png")).wstring();
}

std::wstring HistoryStore::thumbPathOf(uint64_t id) const {
    return (std::filesystem::path(rootDir()) / L"thumbs" / (std::to_wstring(id) + L".jpg")).wstring();
}

void HistoryStore::load() {
    std::lock_guard<std::mutex> lock(mtx_);
    loaded_ = false;
    ensureLoadedLocked();
}

void HistoryStore::ensureLoadedLocked() {
    if (loaded_) return;
    loaded_ = true;
    entries_.clear();

    std::filesystem::path root(rootDir());
    std::filesystem::path idxPath = root / L"index.tsv";
    HANDLE hf = CreateFileW(idxPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fsz{};
    std::string raw;
    if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 32 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(fsz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(hf, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr)) {
            raw.clear();
        } else {
            raw.resize(got);
        }
    }
    CloseHandle(hf);

    std::wstring content = utf8ToWide(raw);
    std::error_code ec;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find(L'\n', pos);
        std::wstring line = (nl == std::wstring::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (nl == std::wstring::npos) pos = content.size();
        else pos = nl + 1;
        if (line.empty()) continue;

        std::vector<std::wstring> cols;
        size_t p = 0;
        while (true) {
            size_t tab = line.find(L'\t', p);
            if (tab == std::wstring::npos) {
                cols.push_back(line.substr(p));
                break;
            }
            cols.push_back(line.substr(p, tab - p));
            p = tab + 1;
        }
        if (cols.size() < 8) continue;

        HistoryEntry e;
        e.id           = _wcstoui64(cols[0].c_str(), nullptr, 10);
        e.timestampSec = _wcstoi64(cols[1].c_str(), nullptr, 10);
        e.timeStr      = unescapeField(cols[2]);
        e.width        = _wtoi(cols[3].c_str());
        e.height       = _wtoi(cols[4].c_str());
        e.tag          = unescapeField(cols[5]);
        e.ocrText      = unescapeField(cols[6]);
        e.transText    = unescapeField(cols[7]);
        if (cols.size() >= 9) {
            e.tags     = splitTagsW(unescapeField(cols[8]));
        }
        if (cols.size() >= 10) {
            e.group    = unescapeField(cols[9]);
        }

        if (e.id == 0) continue;
        if (!std::filesystem::exists(imagePathOf(e.id), ec)) continue;
        entries_.push_back(std::move(e));
    }
}

void HistoryStore::saveIndexLocked() const {
    std::error_code ec;
    std::filesystem::path root(rootDir());
    std::filesystem::create_directories(root, ec);

    std::wstring buf;
    buf.reserve(entries_.size() * 128);
    for (const auto& e : entries_) {
        buf += std::to_wstring(e.id) + L'\t'
             + std::to_wstring(e.timestampSec) + L'\t'
             + escapeField(e.timeStr) + L'\t'
             + std::to_wstring(e.width) + L'\t'
             + std::to_wstring(e.height) + L'\t'
             + escapeField(e.tag) + L'\t'
             + escapeField(e.ocrText) + L'\t'
             + escapeField(e.transText) + L'\t'
             + escapeField(joinTagsW(e.tags)) + L'\t'
             + escapeField(e.group) + L"\r\n";
    }

    std::string u8 = wideToUtf8(buf);
    std::filesystem::path idxPath = root / L"index.tsv";
    std::filesystem::path tmpPath = root / L"index.tsv.tmp";
    HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    bool ok = u8.empty() || (WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &written, nullptr) && written == u8.size());
    CloseHandle(hf);
    if (ok) {
        MoveFileExW(tmpPath.c_str(), idxPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else {
        DeleteFileW(tmpPath.c_str());
    }
}

void HistoryStore::pruneOldLocked() {
    std::error_code ec;
    while (entries_.size() > kMaxEntries) {
        uint64_t oldId = entries_.back().id;
        entries_.pop_back();
        std::filesystem::remove(imagePathOf(oldId), ec);
        std::filesystem::remove(thumbPathOf(oldId), ec);
    }
}

uint64_t HistoryStore::record(const ImageBuffer& img,
                              const std::wstring& tag,
                              const std::wstring& ocrText,
                              const std::wstring& transText,
                              const std::wstring& existingPngPath) {
    if (img.empty()) return 0;

    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();

    std::error_code ec;
    std::filesystem::path root(rootDir());
    std::filesystem::create_directories(root / L"images", ec);
    std::filesystem::create_directories(root / L"thumbs", ec);

    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    uint64_t now100ns = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    uint64_t id = now100ns / 10000ull; // 毫秒级唯一 ID
    if (!entries_.empty() && id <= entries_.front().id) {
        id = entries_.front().id + 1;
    }

    std::wstring imgPath = imagePathOf(id);
    bool imgSaved = false;
    if (!existingPngPath.empty()) {
        const wchar_t* ext = PathFindExtensionW(existingPngPath.c_str());
        if (ext && _wcsicmp(ext, L".png") == 0) {
            imgSaved = (CopyFileW(existingPngPath.c_str(), imgPath.c_str(), FALSE) != FALSE);
        }
    }
    if (!imgSaved && !saveImageToFile(imgPath, img)) return 0;

    ImageBuffer thumb = buildThumbnail(img, 360);
    if (!thumb.empty()) {
        saveImageToFile(thumbPathOf(id), thumb);
    }

    std::time_t nowSec = std::time(nullptr);
    std::tm tmNow{};
    localtime_s(&tmNow, &nowSec);
    wchar_t tbuf[32]{};
    swprintf_s(tbuf, L"%04d-%02d-%02d %02d:%02d:%02d",
               tmNow.tm_year + 1900, tmNow.tm_mon + 1, tmNow.tm_mday,
               tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);

    HistoryEntry e;
    e.id = id;
    e.timestampSec = static_cast<int64_t>(nowSec);
    e.timeStr = tbuf;
    e.width = img.width;
    e.height = img.height;
    e.tag = tag.empty() ? L"截图" : tag;
    e.ocrText = ocrText;
    e.transText = transText;

    entries_.insert(entries_.begin(), std::move(e));
    pruneOldLocked();
    saveIndexLocked();
    return id;
}

void HistoryStore::recordAsync(ImageBuffer img,
                               std::wstring tag,
                               std::wstring ocrText,
                               std::wstring transText,
                               std::function<void(uint64_t)> onDone,
                               std::wstring existingPngPath) {
    if (img.empty()) return;
    auto sharedImg = std::make_shared<ImageBuffer>(std::move(img));
    enqueueBackgroundIo([this, sharedImg,
                         tag = std::move(tag),
                         ocrText = std::move(ocrText),
                         transText = std::move(transText),
                         existingPngPath = std::move(existingPngPath),
                         onDone = std::move(onDone)]() {
        uint64_t id = record(*sharedImg, tag, ocrText, transText, existingPngPath);
        if (onDone) onDone(id);
    });
}

bool HistoryStore::updateTexts(uint64_t id, const std::wstring& ocrText, const std::wstring& transText) {
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    for (auto& e : entries_) {
        if (e.id == id) {
            if (!ocrText.empty()) e.ocrText = ocrText;
            if (!transText.empty()) e.transText = transText;
            saveIndexLocked();
            return true;
        }
    }
    return false;
}

bool HistoryStore::setTags(uint64_t id, const std::vector<std::wstring>& tags) {
    std::vector<std::wstring> clean;
    for (const auto& raw : tags) {
        std::wstring t = trimTagW(raw);
        if (t.empty()) continue;
        bool dup = false;
        for (const auto& ex : clean) {
            if (_wcsicmp(ex.c_str(), t.c_str()) == 0) { dup = true; break; }
        }
        if (!dup) clean.push_back(std::move(t));
    }
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    for (auto& e : entries_) {
        if (e.id == id) {
            e.tags = std::move(clean);
            saveIndexLocked();
            return true;
        }
    }
    return false;
}

bool HistoryStore::setGroup(uint64_t id, const std::wstring& group) {
    std::wstring g = trimTagW(group);
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    for (auto& e : entries_) {
        if (e.id == id) {
            e.group = std::move(g);
            saveIndexLocked();
            return true;
        }
    }
    return false;
}

void HistoryStore::renameOrClearGroup(const std::wstring& oldName, const std::wstring& newName) {
    if (oldName.empty()) return;
    std::wstring cleanNew = trimTagW(newName);
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    bool changed = false;
    for (auto& e : entries_) {
        if (_wcsicmp(e.group.c_str(), oldName.c_str()) == 0) {
            e.group = cleanNew;
            changed = true;
        }
    }
    if (changed) saveIndexLocked();
}

std::vector<HistoryEntry> HistoryStore::search(const std::wstring& query) const {
    std::lock_guard<std::mutex> lock(mtx_);
    const_cast<HistoryStore*>(this)->ensureLoadedLocked();

    // 按空白拆分多关键词（AND 匹配），大小写不敏感
    std::vector<std::wstring> terms;
    std::wstring q = toLowerW(query);
    size_t i = 0;
    while (i < q.size()) {
        while (i < q.size() && (q[i] == L' ' || q[i] == L'\t')) ++i;
        size_t j = i;
        while (j < q.size() && q[j] != L' ' && q[j] != L'\t') ++j;
        if (j > i) terms.push_back(q.substr(i, j - i));
        i = j;
    }

    if (terms.empty()) return entries_;

    // 搜索严格按文件名（<id>.png）与标签（来源标签 + 全部自定义标签）匹配
    std::vector<HistoryEntry> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) {
        std::wstring fileName = std::to_wstring(e.id) + L".png";
        std::wstring allTags = e.tag;
        for (const auto& t : e.tags) {
            allTags += L" ";
            allTags += t;
        }
        std::wstring hay = toLowerW(fileName + L" " + allTags);
        bool matched = true;
        for (const auto& t : terms) {
            if (hay.find(t) == std::wstring::npos) {
                matched = false;
                break;
            }
        }
        if (matched) out.push_back(e);
    }
    return out;
}

bool HistoryStore::remove(uint64_t id) {
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    auto it = std::find_if(entries_.begin(), entries_.end(), [id](const HistoryEntry& e) { return e.id == id; });
    if (it == entries_.end()) return false;
    entries_.erase(it);
    std::error_code ec;
    std::filesystem::remove(imagePathOf(id), ec);
    std::filesystem::remove(thumbPathOf(id), ec);
    saveIndexLocked();
    return true;
}

void HistoryStore::clearAll() {
    std::lock_guard<std::mutex> lock(mtx_);
    ensureLoadedLocked();
    std::error_code ec;
    for (const auto& e : entries_) {
        std::filesystem::remove(imagePathOf(e.id), ec);
        std::filesystem::remove(thumbPathOf(e.id), ec);
    }
    entries_.clear();
    saveIndexLocked();
}

// ==================== CLI 历史持久化与检索自测 ====================

int runHistorySelfTestCli() {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::filesystem::path testRoot = std::filesystem::path(tmpDir) / L"YGShot_HistorySelfTest";
    std::error_code ec;
    std::filesystem::remove_all(testRoot, ec);

    auto& store = HistoryStore::instance();
    store.setCustomRoot(testRoot.wstring());

    ImageBuffer img;
    img.width = 160;
    img.height = 100;
    img.pixels.assign(static_cast<size_t>(160) * 100 * 4, 200);

    uint64_t id1 = store.record(img, L"截图", L"NVIDIA GeForce RTX 4090 驱动更新", L"NVIDIA GeForce RTX 4090 driver update");
    uint64_t id2 = store.record(img, L"长截图", L"项目进度会议纪要\r\n第二季度发布计划", L"");
    int code = 0;
    if (id1 == 0 || id2 == 0) {
        code = 10;
    } else {
        // 模拟给图片设置多标签和独立分组，重启后从磁盘重新加载验证
        store.setTags(id1, { L"工作", L"报销" });
        store.setGroup(id1, L"财务");
        store.setTags(id2, { L"资料" });
        store.load();
        auto all = store.search(L"");
        auto r1  = store.search(L"工作 报销");
        auto r2  = store.search(std::to_wstring(id2) + L".png");
        auto r3  = store.search(L"长截图 资料");
        if (all.size() != 2 || r1.size() != 1 || r1[0].id != id1 || r1[0].group != L"财务" ||
            r2.size() != 1 || r2[0].id != id2 || r3.size() != 1 || r3[0].id != id2) {
            code = 20;
        } else {
            store.renameOrClearGroup(L"财务", L"报销组");
            store.setTags(id1, { L"项目" });
            store.load();
            auto r4 = store.search(L"项目");
            auto r5 = store.search(L"报销");
            if (r4.size() != 1 || r4[0].id != id1 || r4[0].group != L"报销组" || !r5.empty()) {
                code = 30;
            }
        }
        store.clearAll();
        if (!store.search(L"").empty()) code = 40;
    }

    std::filesystem::remove_all(testRoot, ec);
    gfx().release();
    if (SUCCEEDED(comHr)) CoUninitialize();
    return code;
}

} // namespace yg
