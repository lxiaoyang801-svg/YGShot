#pragma once
#include "common.h"
#include <mutex>

namespace yg {

struct HistoryEntry {
    uint64_t id = 0;
    int64_t timestampSec = 0;
    std::wstring timeStr;     // 如 L"2026-12-05 17:45:12"
    int width = 0;
    int height = 0;
    std::wstring tag;               // 来源默认标签，如 L"截图" / L"长截图"
    std::wstring ocrText;           // 关联的 OCR 原文
    std::wstring transText;         // 关联的离线译文
    std::vector<std::wstring> tags; // 用户自定义多标签（第 9 列，'|' 分隔）
    std::wstring group;             // 图片所属自定义分组（第 10 列，与标签独立）
};

// 轻量零依赖持久化截图历史管理器（UTF-8 TSV 原子索引 + PNG 原图 + JPG 缩略图）
class HistoryStore {
public:
    static HistoryStore& instance();

    // 初始化/从磁盘加载索引（自动跳过已被删除的条目）
    void load();

    // 记录一张截图（同步写原图与缩略图并更新索引；若已有现成 PNG 文件可直接复用避免二次压缩）
    uint64_t record(const ImageBuffer& img,
                    const std::wstring& tag = L"截图",
                    const std::wstring& ocrText = L"",
                    const std::wstring& transText = L"",
                    const std::wstring& existingPngPath = L"");

    // 后台异步记录截图到收藏夹（零阻塞 UI 线程，落盘完成后执行回调）
    void recordAsync(ImageBuffer img,
                     std::wstring tag = L"截图",
                     std::wstring ocrText = L"",
                     std::wstring transText = L"",
                     std::function<void(uint64_t)> onDone = nullptr,
                     std::wstring existingPngPath = L"");

    // 更新指定记录关联的 OCR 或译文文本（非空参数才会覆盖）
    bool updateTexts(uint64_t id, const std::wstring& ocrText, const std::wstring& transText);

    // 整体设置指定记录的自定义标签列表
    bool setTags(uint64_t id, const std::vector<std::wstring>& tags);

    // 设置指定记录所属的自定义分组（空字符串表示移出分组）
    bool setGroup(uint64_t id, const std::wstring& group);

    // 重命名或删除自定义分组（newName 为空表示清除该分组归属）
    void renameOrClearGroup(const std::wstring& oldName, const std::wstring& newName);

    // 多关键词即时检索（支持时间/尺寸/标签/OCR/译文模糊匹配，按最新在前返回）
    std::vector<HistoryEntry> search(const std::wstring& query) const;

    bool remove(uint64_t id);
    void clearAll();

    std::wstring rootDir() const;
    std::wstring imagePathOf(uint64_t id) const;
    std::wstring thumbPathOf(uint64_t id) const;

    // 仅供自动化测试隔离目录使用
    void setCustomRoot(const std::wstring& dir);

private:
    HistoryStore() = default;
    void ensureLoadedLocked();
    void saveIndexLocked() const;
    void pruneOldLocked();

    static constexpr size_t kMaxEntries = 300;

    mutable std::mutex mtx_;
    bool loaded_ = false;
    std::wstring customRoot_;
    std::vector<HistoryEntry> entries_; // 按时间倒序（最新在 entries_[0]）
};

// CLI 历史记录持久化与检索自测入口（`YG截图.exe --history-test`）
int runHistorySelfTestCli();

} // namespace yg
