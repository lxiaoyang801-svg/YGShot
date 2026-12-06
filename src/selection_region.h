#pragma once
#include "common.h"

namespace yg {

// 多区域截图几何模型（参考 Snow Shot ScreenshotRegionGeometry）：
// - 编辑阶段保留独立子矩形列表 rects_，互不强制吞并，支持单独选中/移动/按 Delete 删除；
// - 渲染与导出阶段通过 Direct2D 原生几何布尔并集（CombineWithGeometry UNION）消除重叠内部接缝，
//   呈现融合的异形轮廓，并在导出/钉图时按合并掩码保留有效像素、空白处全透明 (Alpha=0)。
class SelectionRegion {
public:
    void clear() { rects_.clear(); }
    bool empty() const { return rects_.empty(); }
    int size() const { return static_cast<int>(rects_.size()); }
    bool isMulti() const { return rects_.size() > 1; }
    const std::vector<RECT>& rects() const { return rects_; }
    std::vector<RECT>& rectsMut() { return rects_; }

    void setSingle(const RECT& r);
    bool addRect(const RECT& r);
    bool removeAt(int idx);
    RECT rectAt(int idx) const;
    void setRectAt(int idx, const RECT& r);

    // 全部子区域合并后的外接包围盒
    RECT boundingRect() const;
    // 像素级点命中（命中任意一个子区域即返回 true）
    bool contains(POINT pt) const;
    // 从最新添加的子区域倒序命中测试，未命中返回 -1
    int hitTestSubRect(POINT pt) const;

    // 仅移动单个子区域（夹紧在 clampBounds 内）
    void translateAt(int idx, int dx, int dy, const RECT& clampBounds);
    // 整体平移所有子区域（按外接包围盒夹紧在 clampBounds 内，保持相对位置不变）
    void translateAll(int dx, int dy, const RECT& clampBounds);

    // 构造布尔并集后的 D2D 外轮廓路径（自动消除重叠矩形内部接缝；可选叠加正在拖拽的新区域预览）
    ComPtr<ID2D1PathGeometry> buildUnionGeometry(ID2D1Factory* factory,
                                                 const RECT* extraPreview = nullptr) const;

    // 构造“全屏扣除已合并选区”的反相遮罩几何体（用于一次性挖空全部多选区暗色蒙版）
    static ComPtr<ID2D1PathGeometry> buildOutsideMaskGeometry(ID2D1Factory* factory,
                                                              float fullW, float fullH,
                                                              ID2D1Geometry* unionGeo);

    // 生成尺寸为 rectW(bounds) * rectH(bounds) 的字节掩码（1=位于并集选区内，0=空白透明）
    bool buildPixelMask(const RECT& bounds, std::vector<uint8_t>& outMask) const;

    // Snow Shot 同款紧凑消隙合并规划（X/Y 轴区间投影 mergeBands）：
    // - 彼此重叠的区域合并为同一 band，完整保留异形轮廓；
    // - 彼此分离的区域自动压缩中间整条纯空白行/列，拼靠为一张紧凑合并图（空白角落仍保持 Alpha=0）。
    struct CompactionBand {
        int begin = 0;       // 相对 bounds 原点的起始像素（含）
        int end = 0;         // 相对 bounds 原点的结束像素（不含）
        int destination = 0; // 紧凑输出画布中的起始像素
    };
    struct CompactionTile {
        RECT srcLocal{};     // 相对 bounds 原点的源像素块
        POINT dstPos{};      // 紧凑输出画布中的目标左上角
    };
    struct CompactionPlan {
        RECT sourceBounds{};
        int outputWidth = 0;
        int outputHeight = 0;
        bool changed = false; // true 表示压缩掉了至少一条内部空白行/列
        std::vector<CompactionBand> columns;
        std::vector<CompactionBand> rows;
        std::vector<CompactionTile> tiles;
        std::vector<RECT> compactRects; // 各子选区映射到紧凑画布坐标后的矩形列表
    };
    CompactionPlan buildCompactionPlan(const RECT& clampBounds, int spacing = 0) const;

private:
    std::vector<RECT> rects_;
};

// 检测 32bpp BGRA 图像是否包含透明/半透明像素（Alpha < 255）
bool imageHasTransparency(const ImageBuffer& img);

// 将含透明通道的图像混合到纯白背景（供 OCR / 翻译 / 二维码 / JPG / CF_DIB 兜底复用，避免透明黑干扰）
ImageBuffer flattenAlphaOnWhite(const ImageBuffer& src);

// CLI 自动化自测：验证多选区布尔合并、重叠异形透明图、子区域移动/删除、含水印与标注的裁剪导出
int runRegionSelfTestCli();

} // namespace yg
