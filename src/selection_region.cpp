#include "selection_region.h"
#include "annotation.h"
#include <algorithm>

namespace yg {

namespace {

RECT sanitizeRect(const RECT& r) {
    RECT n = normalizeRect(r.left, r.top, r.right, r.bottom);
    return n;
}

bool rectValid(const RECT& r) {
    return r.right > r.left && r.bottom > r.top;
}

ComPtr<ID2D1PathGeometry> unionRectListToPath(ID2D1Factory* factory, const std::vector<RECT>& list) {
    if (!factory || list.empty()) return nullptr;

    // 先收集有效矩形，构造初始几何体
    std::vector<RECT> valid;
    valid.reserve(list.size());
    for (const RECT& r : list) {
        if (rectValid(r)) valid.push_back(r);
    }
    if (valid.empty()) return nullptr;

    ComPtr<ID2D1PathGeometry> acc;
    {
        ComPtr<ID2D1RectangleGeometry> firstGeo;
        D2D1_RECT_F rf = D2D1::RectF(
            static_cast<float>(valid[0].left), static_cast<float>(valid[0].top),
            static_cast<float>(valid[0].right), static_cast<float>(valid[0].bottom));
        if (FAILED(factory->CreateRectangleGeometry(rf, &firstGeo)) || !firstGeo) return nullptr;

        if (valid.size() == 1) {
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(factory->CreatePathGeometry(&acc)) || FAILED(acc->Open(&sink))) return nullptr;
            sink->BeginFigure(D2D1::Point2F(rf.left, rf.top), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(rf.right, rf.top));
            sink->AddLine(D2D1::Point2F(rf.right, rf.bottom));
            sink->AddLine(D2D1::Point2F(rf.left, rf.bottom));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            return acc;
        }

        // 多矩形路径：将第 0 个与第 1..N-1 个依次做 D2D1_COMBINE_MODE_UNION，自动消融所有重叠接缝
        ComPtr<ID2D1Geometry> cur = firstGeo;
        for (size_t i = 1; i < valid.size(); ++i) {
            D2D1_RECT_F nextRf = D2D1::RectF(
                static_cast<float>(valid[i].left), static_cast<float>(valid[i].top),
                static_cast<float>(valid[i].right), static_cast<float>(valid[i].bottom));
            ComPtr<ID2D1RectangleGeometry> nextGeo;
            if (FAILED(factory->CreateRectangleGeometry(nextRf, &nextGeo)) || !nextGeo) continue;

            ComPtr<ID2D1PathGeometry> merged;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(factory->CreatePathGeometry(&merged)) || FAILED(merged->Open(&sink))) {
                return nullptr;
            }
            HRESULT hr = cur->CombineWithGeometry(
                nextGeo.Get(), D2D1_COMBINE_MODE_UNION, nullptr,
                0.05f, sink.Get());
            sink->Close();
            if (FAILED(hr)) return nullptr;
            cur = merged;
            acc = std::move(merged);
        }
    }
    return acc;
}

} // namespace

void SelectionRegion::setSingle(const RECT& r) {
    rects_.clear();
    RECT n = sanitizeRect(r);
    if (rectValid(n)) {
        rects_.push_back(n);
    }
}

bool SelectionRegion::addRect(const RECT& r) {
    RECT n = sanitizeRect(r);
    if (!rectValid(n)) return false;
    rects_.push_back(n);
    return true;
}

bool SelectionRegion::removeAt(int idx) {
    if (idx < 0 || idx >= static_cast<int>(rects_.size())) return false;
    rects_.erase(rects_.begin() + idx);
    return true;
}

RECT SelectionRegion::rectAt(int idx) const {
    if (idx < 0 || idx >= static_cast<int>(rects_.size())) return RECT{};
    return rects_[static_cast<size_t>(idx)];
}

void SelectionRegion::setRectAt(int idx, const RECT& r) {
    if (idx < 0 || idx >= static_cast<int>(rects_.size())) return;
    RECT n = sanitizeRect(r);
    if (rectValid(n)) {
        rects_[static_cast<size_t>(idx)] = n;
    }
}

RECT SelectionRegion::boundingRect() const {
    if (rects_.empty()) return RECT{};
    RECT u = rects_[0];
    for (size_t i = 1; i < rects_.size(); ++i) {
        u.left   = std::min(u.left, rects_[i].left);
        u.top    = std::min(u.top, rects_[i].top);
        u.right  = std::max(u.right, rects_[i].right);
        u.bottom = std::max(u.bottom, rects_[i].bottom);
    }
    return u;
}

bool SelectionRegion::contains(POINT pt) const {
    for (const RECT& r : rects_) {
        if (PtInRect(&r, pt)) return true;
    }
    return false;
}

int SelectionRegion::hitTestSubRect(POINT pt) const {
    for (int i = static_cast<int>(rects_.size()) - 1; i >= 0; --i) {
        if (PtInRect(&rects_[static_cast<size_t>(i)], pt)) {
            return i;
        }
    }
    return -1;
}

void SelectionRegion::translateAt(int idx, int dx, int dy, const RECT& clampBounds) {
    if (idx < 0 || idx >= static_cast<int>(rects_.size())) return;
    RECT& r = rects_[static_cast<size_t>(idx)];
    const int w = rectW(r);
    const int h = rectH(r);
    const int maxL = std::max<int>(clampBounds.left, clampBounds.right - w);
    const int maxT = std::max<int>(clampBounds.top, clampBounds.bottom - h);
    int nl = std::clamp<int>(r.left + dx, clampBounds.left, maxL);
    int nt = std::clamp<int>(r.top + dy, clampBounds.top, maxT);
    r = RECT{ nl, nt, nl + w, nt + h };
}

void SelectionRegion::translateAll(int dx, int dy, const RECT& clampBounds) {
    if (rects_.empty()) return;
    RECT u = boundingRect();
    const int uw = rectW(u);
    const int uh = rectH(u);
    const int maxL = std::max<int>(clampBounds.left, clampBounds.right - uw);
    const int maxT = std::max<int>(clampBounds.top, clampBounds.bottom - uh);
    int nl = std::clamp<int>(u.left + dx, clampBounds.left, maxL);
    int nt = std::clamp<int>(u.top + dy, clampBounds.top, maxT);
    int adx = nl - u.left;
    int ady = nt - u.top;
    if (adx == 0 && ady == 0) return;
    for (RECT& r : rects_) {
        OffsetRect(&r, adx, ady);
    }
}

ComPtr<ID2D1PathGeometry> SelectionRegion::buildUnionGeometry(ID2D1Factory* factory,
                                                              const RECT* extraPreview) const {
    if (!factory) return nullptr;
    if (!extraPreview || !rectValid(*extraPreview)) {
        return unionRectListToPath(factory, rects_);
    }
    std::vector<RECT> combined = rects_;
    combined.push_back(sanitizeRect(*extraPreview));
    return unionRectListToPath(factory, combined);
}

ComPtr<ID2D1PathGeometry> SelectionRegion::buildOutsideMaskGeometry(ID2D1Factory* factory,
                                                                    float fullW, float fullH,
                                                                    ID2D1Geometry* unionGeo) {
    if (!factory || fullW <= 0.0f || fullH <= 0.0f) return nullptr;
    ComPtr<ID2D1RectangleGeometry> fullRect;
    if (FAILED(factory->CreateRectangleGeometry(D2D1::RectF(0.0f, 0.0f, fullW, fullH), &fullRect)) || !fullRect) {
        return nullptr;
    }
    ComPtr<ID2D1PathGeometry> out;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&out)) || FAILED(out->Open(&sink))) {
        return nullptr;
    }
    if (!unionGeo) {
        sink->BeginFigure(D2D1::Point2F(0.0f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(fullW, 0.0f));
        sink->AddLine(D2D1::Point2F(fullW, fullH));
        sink->AddLine(D2D1::Point2F(0.0f, fullH));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        return out;
    }
    HRESULT hr = fullRect->CombineWithGeometry(
        unionGeo, D2D1_COMBINE_MODE_EXCLUDE, nullptr, 0.05f, sink.Get());
    sink->Close();
    if (FAILED(hr)) return nullptr;
    return out;
}

bool SelectionRegion::buildPixelMask(const RECT& bounds, std::vector<uint8_t>& outMask) const {
    const int w = rectW(bounds);
    const int h = rectH(bounds);
    if (w <= 0 || h <= 0 || rects_.empty()) {
        outMask.clear();
        return false;
    }
    outMask.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    for (const RECT& r : rects_) {
        const int x0 = std::clamp<int>(r.left - bounds.left, 0, w);
        const int y0 = std::clamp<int>(r.top - bounds.top, 0, h);
        const int x1 = std::clamp<int>(r.right - bounds.left, x0, w);
        const int y1 = std::clamp<int>(r.bottom - bounds.top, y0, h);
        if (x1 <= x0 || y1 <= y0) continue;
        for (int y = y0; y < y1; ++y) {
            std::memset(outMask.data() + static_cast<size_t>(y) * w + x0, 1, static_cast<size_t>(x1 - x0));
        }
    }
    return true;
}

SelectionRegion::CompactionPlan SelectionRegion::buildCompactionPlan(const RECT& clampBounds, int spacing) const {
    CompactionPlan plan;
    if (rects_.empty()) return plan;
    spacing = std::max(0, spacing);

    RECT bounds = boundingRect();
    bounds.left   = std::clamp<int>(bounds.left, clampBounds.left, clampBounds.right);
    bounds.top    = std::clamp<int>(bounds.top, clampBounds.top, clampBounds.bottom);
    bounds.right  = std::clamp<int>(bounds.right, bounds.left, clampBounds.right);
    bounds.bottom = std::clamp<int>(bounds.bottom, bounds.top, clampBounds.bottom);
    const int sw = rectW(bounds);
    const int sh = rectH(bounds);
    if (sw <= 0 || sh <= 0) return plan;

    plan.sourceBounds = bounds;

    std::vector<RECT> localRects;
    localRects.reserve(rects_.size());
    std::vector<CompactionBand> rawCols;
    std::vector<CompactionBand> rawRows;
    rawCols.reserve(rects_.size());
    rawRows.reserve(rects_.size());

    for (const RECT& r : rects_) {
        int x0 = std::clamp<int>(r.left - bounds.left, 0, sw);
        int y0 = std::clamp<int>(r.top - bounds.top, 0, sh);
        int x1 = std::clamp<int>(r.right - bounds.left, x0, sw);
        int y1 = std::clamp<int>(r.bottom - bounds.top, y0, sh);
        if (x1 <= x0 || y1 <= y0) continue;
        localRects.push_back(RECT{ x0, y0, x1, y1 });
        rawCols.push_back(CompactionBand{ x0, x1, 0 });
        rawRows.push_back(CompactionBand{ y0, y1, 0 });
    }
    if (localRects.empty()) return plan;

    auto mergeBands = [&](std::vector<CompactionBand>& bands) -> std::vector<CompactionBand> {
        std::sort(bands.begin(), bands.end(), [](const CompactionBand& a, const CompactionBand& b) {
            return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
        });
        std::vector<CompactionBand> merged;
        for (const auto& b : bands) {
            if (!merged.empty() && b.begin <= merged.back().end) {
                merged.back().end = std::max(merged.back().end, b.end);
            } else {
                merged.push_back(b);
            }
        }
        int dst = 0;
        for (auto& b : merged) {
            b.destination = dst;
            dst += (b.end - b.begin) + spacing;
        }
        return merged;
    };

    plan.columns = mergeBands(rawCols);
    plan.rows = mergeBands(rawRows);
    if (plan.columns.empty() || plan.rows.empty()) return plan;

    plan.outputWidth = plan.columns.back().destination + (plan.columns.back().end - plan.columns.back().begin);
    plan.outputHeight = plan.rows.back().destination + (plan.rows.back().end - plan.rows.back().begin);
    if (plan.outputWidth <= 0 || plan.outputHeight <= 0) return plan;

    for (const auto& b : plan.columns) {
        if (b.destination != b.begin) plan.changed = true;
    }
    for (const auto& b : plan.rows) {
        if (b.destination != b.begin) plan.changed = true;
    }

    auto findBand = [](const std::vector<CompactionBand>& bands, int coord) -> size_t {
        for (size_t i = 0; i < bands.size(); ++i) {
            if (coord >= bands[i].begin && coord < bands[i].end) return i;
        }
        return 0;
    };

    // 将每个子矩形映射到其所在 (colBand, rowBand) 单元格，并合并同格内的拷贝区域
    const size_t nCols = plan.columns.size();
    const size_t nRows = plan.rows.size();
    std::vector<bool> cellHas(nCols * nRows, false);
    std::vector<RECT> cellRect(nCols * nRows, RECT{});
    plan.compactRects.reserve(localRects.size());

    for (const RECT& lr : localRects) {
        size_t ci = findBand(plan.columns, lr.left);
        size_t ri = findBand(plan.rows, lr.top);
        const auto& cb = plan.columns[ci];
        const auto& rb = plan.rows[ri];
        const int dx = cb.destination - cb.begin;
        const int dy = rb.destination - rb.begin;
        plan.compactRects.push_back(RECT{ lr.left + dx, lr.top + dy, lr.right + dx, lr.bottom + dy });

        size_t cellIdx = ri * nCols + ci;
        if (!cellHas[cellIdx]) {
            cellHas[cellIdx] = true;
            cellRect[cellIdx] = lr;
        } else {
            cellRect[cellIdx].left   = std::min(cellRect[cellIdx].left, lr.left);
            cellRect[cellIdx].top    = std::min(cellRect[cellIdx].top, lr.top);
            cellRect[cellIdx].right  = std::max(cellRect[cellIdx].right, lr.right);
            cellRect[cellIdx].bottom = std::max(cellRect[cellIdx].bottom, lr.bottom);
        }
    }

    for (size_t ri = 0; ri < nRows; ++ri) {
        const auto& rb = plan.rows[ri];
        for (size_t ci = 0; ci < nCols; ++ci) {
            size_t cellIdx = ri * nCols + ci;
            if (!cellHas[cellIdx]) continue;
            const auto& cb = plan.columns[ci];
            const RECT& sr = cellRect[cellIdx];
            POINT dp{ sr.left + (cb.destination - cb.begin), sr.top + (rb.destination - rb.begin) };
            plan.tiles.push_back(CompactionTile{ sr, dp });
        }
    }
    return plan;
}

bool imageHasTransparency(const ImageBuffer& img) {
    if (img.empty()) return false;
    const uint8_t* p = img.pixels.data();
    const size_t n = img.pixels.size();
    for (size_t i = 3; i < n; i += 4) {
        if (p[i] < 255) return true;
    }
    return false;
}

ImageBuffer flattenAlphaOnWhite(const ImageBuffer& src) {
    if (src.empty() || !imageHasTransparency(src)) return src;
    ImageBuffer out;
    out.width = src.width;
    out.height = src.height;
    out.pixels.resize(src.pixels.size());
    const uint8_t* s = src.pixels.data();
    uint8_t* d = out.pixels.data();
    const size_t n = src.pixels.size();
    for (size_t i = 0; i < n; i += 4) {
        const uint32_t a = s[i + 3];
        if (a == 255) {
            d[i + 0] = s[i + 0];
            d[i + 1] = s[i + 1];
            d[i + 2] = s[i + 2];
            d[i + 3] = 255;
        } else if (a == 0) {
            d[i + 0] = 255;
            d[i + 1] = 255;
            d[i + 2] = 255;
            d[i + 3] = 255;
        } else {
            const uint32_t inv = 255 - a;
            d[i + 0] = static_cast<uint8_t>((s[i + 0] * a + 255 * inv + 127) / 255);
            d[i + 1] = static_cast<uint8_t>((s[i + 1] * a + 255 * inv + 127) / 255);
            d[i + 2] = static_cast<uint8_t>((s[i + 2] * a + 255 * inv + 127) / 255);
            d[i + 3] = 255;
        }
    }
    return out;
}

int runRegionSelfTestCli() {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int failCode = 0;

    // 构造 200x200 彩色测试底图（纯蓝绿底色，Alpha=255）
    ImageBuffer screen;
    screen.width = 200;
    screen.height = 200;
    screen.pixels.resize(200ull * 200ull * 4ull);
    for (int y = 0; y < 200; ++y) {
        for (int x = 0; x < 200; ++x) {
            size_t i = (static_cast<size_t>(y) * 200 + x) * 4;
            screen.pixels[i + 0] = 200; // B
            screen.pixels[i + 1] = 150; // G
            screen.pixels[i + 2] = 60;  // R
            screen.pixels[i + 3] = 255; // A
        }
    }

    auto pxAt = [](const ImageBuffer& img, int x, int y, uint8_t& b, uint8_t& g, uint8_t& r, uint8_t& a) {
        size_t i = (static_cast<size_t>(y) * img.width + x) * 4;
        b = img.pixels[i + 0];
        g = img.pixels[i + 1];
        r = img.pixels[i + 2];
        a = img.pixels[i + 3];
    };

    // 1. 重叠两矩形生成 L 形异形透明图
    SelectionRegion reg;
    reg.setSingle(RECT{ 20, 20, 100, 120 }); // 80x100
    reg.addRect(RECT{ 60, 80, 160, 160 });   // 100x80，与第一块重叠 [60..100, 80..120]
    RECT u = reg.boundingRect();
    if (u.left != 20 || u.top != 20 || u.right != 160 || u.bottom != 160) failCode = 1;

    AnnotationDocument doc;
    ImageBuffer lShape = doc.compose(screen, reg);
    if (failCode == 0 && (lShape.width != 140 || lShape.height != 140 || !imageHasTransparency(lShape))) failCode = 2;
    if (failCode == 0) {
        uint8_t b, g, r, a;
        // 右上角空白 (相对坐标 120, 10 -> 原图 140, 30) 必须全透明 (0,0,0,0)
        pxAt(lShape, 120, 10, b, g, r, a);
        if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 3;
        // 左下角空白 (相对坐标 10, 120 -> 原图 30, 140) 必须全透明
        pxAt(lShape, 10, 120, b, g, r, a);
        if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 4;
        // 重叠中心 (相对坐标 60, 80 -> 原图 80, 100) 必须不透明原色
        pxAt(lShape, 60, 80, b, g, r, a);
        if (a != 255 || b != 200 || g != 150 || r != 60) failCode = 5;
    }

    // 2. 叠加满铺水印 + 跨区红色矩形标注：验证导出裁剪不污染透明空白角落
    if (failCode == 0 && gfx().init()) {
        Annotation wm;
        wm.type = ToolType::Watermark;
        wm.text = L"YGShot";
        wm.colorRgb = 0xEF4444;
        wm.watermarkOpacity = 0.6f;
        doc.add(wm);

        Annotation rectAnn;
        rectAnn.type = ToolType::Rect;
        rectAnn.colorRgb = 0xEF4444;
        rectAnn.strokeWidth = 6.0f;
        rectAnn.start = D2D1::Point2F(20.0f, 20.0f);
        rectAnn.end   = D2D1::Point2F(160.0f, 160.0f);
        doc.add(rectAnn);

        ImageBuffer annotated = doc.compose(screen, reg);
        if (annotated.width != 140 || annotated.height != 140 || !imageHasTransparency(annotated)) failCode = 6;
        if (failCode == 0) {
            uint8_t b, g, r, a;
            // 右上角与左下角透明空白区即便被矩形/水印覆盖经过，仍必须绝对全透明 (0,0,0,0)
            pxAt(annotated, 139, 0, b, g, r, a);
            if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 7;
            pxAt(annotated, 0, 139, b, g, r, a);
            if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 8;
        }
    }

    // 3. 验证 flattenAlphaOnWhite 透明区变纯白，不透明区保留原值
    if (failCode == 0) {
        ImageBuffer flat = flattenAlphaOnWhite(lShape);
        if (imageHasTransparency(flat)) failCode = 9;
        uint8_t b, g, r, a;
        pxAt(flat, 120, 10, b, g, r, a);
        if (b != 255 || g != 255 || r != 255 || a != 255) failCode = 10;
        pxAt(flat, 60, 80, b, g, r, a);
        if (b != 200 || g != 150 || r != 60 || a != 255) failCode = 11;
    }

    // 4. 验证分离两块自动紧凑消隙合并（Snow Shot LayoutCompaction 同款）
    if (failCode == 0) {
        SelectionRegion sep;
        sep.setSingle(RECT{ 10, 20, 60, 70 });   // 50x50
        sep.addRect(RECT{ 130, 20, 190, 70 });   // 60x50，横向中间隔 70px 空白
        AnnotationDocument emptyDoc;
        ImageBuffer merged = emptyDoc.compose(screen, sep);
        // 压缩掉中间 70px 纯空白列带后，应拼成严丝合缝的 110x50 完整图（无透明空隙）
        if (merged.width != 110 || merged.height != 50 || imageHasTransparency(merged)) failCode = 15;

        // 对角分离两块：中间纯空白行带与列带均被压掉，拼成 100x100 紧凑图，右上/左下两角保持透明
        SelectionRegion diag;
        diag.setSingle(RECT{ 10, 10, 60, 60 });   // 50x50
        diag.addRect(RECT{ 130, 130, 180, 180 }); // 50x50，对角间隔 70px
        ImageBuffer diagImg = emptyDoc.compose(screen, diag);
        if (diagImg.width != 100 || diagImg.height != 100 || !imageHasTransparency(diagImg)) failCode = 16;
        if (failCode == 0) {
            uint8_t b, g, r, a;
            pxAt(diagImg, 25, 25, b, g, r, a); // 左上块中心
            if (a != 255) failCode = 17;
            pxAt(diagImg, 75, 75, b, g, r, a); // 右下块中心（已紧靠到 (50,50)）
            if (a != 255) failCode = 18;
            pxAt(diagImg, 75, 25, b, g, r, a); // 右上空白角
            if (a != 0 || b != 0 || g != 0 || r != 0) failCode = 19;
        }
    }

    // 5. 验证在已合并异形透明图上二次叠加水印与标注 (composeOnMerged) 严格保留空白透明
    if (failCode == 0 && gfx().init()) {
        auto plan = reg.buildCompactionPlan(RECT{ 0, 0, 200, 200 }, 0);
        SelectionRegion localReg;
        for (const RECT& cr : plan.compactRects) localReg.addRect(cr);
        AnnotationDocument postDoc;
        Annotation wm;
        wm.type = ToolType::Watermark;
        wm.text = L"MERGED";
        wm.colorRgb = 0xEF4444;
        wm.watermarkOpacity = 0.7f;
        postDoc.add(wm);
        Annotation box;
        box.type = ToolType::Rect;
        box.colorRgb = 0xEF4444;
        box.strokeWidth = 6.0f;
        box.start = D2D1::Point2F(100.0f, 100.0f);
        box.end   = D2D1::Point2F(240.0f, 240.0f);
        postDoc.add(box);

        ImageBuffer postOut = postDoc.composeOnMerged(lShape, RECT{ 100, 100, 240, 240 }, localReg);
        if (postOut.width != 140 || postOut.height != 140 || !imageHasTransparency(postOut)) failCode = 20;
        if (failCode == 0) {
            uint8_t b, g, r, a;
            pxAt(postOut, 139, 0, b, g, r, a);
            if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 21;
            pxAt(postOut, 0, 139, b, g, r, a);
            if (b != 0 || g != 0 || r != 0 || a != 0) failCode = 22;
            pxAt(postOut, 60, 80, b, g, r, a);
            if (a != 255) failCode = 23;
        }
    }

    // 6. 验证子区域移动与按索引删除（退回单选区）
    if (failCode == 0) {
        reg.translateAt(1, 10, 10, RECT{ 0, 0, 200, 200 });
        RECT r1 = reg.rectAt(1);
        if (r1.left != 70 || r1.top != 90 || r1.right != 170 || r1.bottom != 170) failCode = 12;
        if (!reg.removeAt(1) || reg.isMulti() || reg.size() != 1) failCode = 13;
        AnnotationDocument emptyDoc;
        ImageBuffer singleOut = emptyDoc.compose(screen, reg);
        if (singleOut.width != 80 || singleOut.height != 100 || imageHasTransparency(singleOut)) failCode = 14;
    }

    gfx().release();
    if (SUCCEEDED(comHr)) CoUninitialize();
    return failCode;
}

} // namespace yg
