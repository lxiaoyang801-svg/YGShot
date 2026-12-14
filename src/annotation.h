#pragma once
#include "common.h"
#include "selection_region.h"

#include <array>
#include <cmath>

namespace yg {

enum class ToolType {
    None = 0,
    Rect,
    Ellipse,
    Triangle,
    Line,
    Arrow,
    Distance,
    Angle,
    Pen,
    Highlighter,
    Mosaic,
    Blur,
    SmartErase,
    Magnifier,
    Step,
    Text,
    Watermark,
};

// 箭头路径形态：直线 / 折线（中间点为拐点）/ 曲线（中间点在曲线上）
enum class ArrowKind { Straight = 0, Elbow, Curved };

// 放大镜倍率统一范围：截图侧 / 画布侧 / 绘制端共用一份，杜绝两边各写一遍
inline constexpr float kMinZoom = 1.5f;
inline constexpr float kMaxZoom = 8.0f;

// 字号统一范围（文字 / 水印）：截图侧与画布侧共用，杜绝一侧 120 一侧 96
inline constexpr float kMinFontSize = 12.0f;
inline constexpr float kMaxFontSize = 120.0f;

// 马赛克/模糊画笔涂抹模式的统一笔刷直径（逻辑像素，随滑块 1..20 平滑变化）
inline float maskBrushDiameter(float strokeWidth) {
    return std::clamp(strokeWidth * 3.8f + 12.0f, 16.0f, 96.0f);
}

// ── 可旋转标注通用几何（文字 / 箭头 / 形状 / 序号 / 气泡等所有标注共用）──────────
// 角度单位为度，正方向顺时针（与 D2D Matrix3x2F::Rotation 一致）。
// 约定：rc 恒为「未旋转的局部矩形」，c 恒为 rc 的中心；屏幕/世界坐标与局部坐标互转只走下面两个函数。
// 由两点生成规范化矩形（截图侧 / 画布侧 / 绘制端共用一份 inline 定义）
inline D2D1_RECT_F makeNormRectF(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y),
                       std::max(a.x, b.x), std::max(a.y, b.y));
}
inline D2D1_POINT_2F rectCenterF(D2D1_RECT_F r) {
    return D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
}

inline D2D1_POINT_2F rotateAroundPoint(D2D1_POINT_2F p, D2D1_POINT_2F c, float angleDeg) {
    if (angleDeg == 0.0f) return p;
    const float a = angleDeg * 3.14159265358979323846f / 180.0f;
    const float cs = std::cos(a), sn = std::sin(a);
    const float dx = p.x - c.x, dy = p.y - c.y;
    return D2D1::Point2F(c.x + dx * cs - dy * sn, c.y + dx * sn + dy * cs);
}

// 世界 → 局部（逆旋转，命中判定用）；局部 → 世界（正旋转，手柄 / IME / 系统光标定位用）
inline D2D1_POINT_2F toLocalPoint(D2D1_POINT_2F p, D2D1_POINT_2F c, float angleDeg) {
    return rotateAroundPoint(p, c, -angleDeg);
}
inline D2D1_POINT_2F toWorldPoint(D2D1_POINT_2F p, D2D1_POINT_2F c, float angleDeg) {
    return rotateAroundPoint(p, c, angleDeg);
}

// 矩形绕自身中心旋转后的 AABB（供 boundsOf / 选中框范围用）
inline D2D1_RECT_F rotatedRectAabb(D2D1_RECT_F r, float angleDeg) {
    if (angleDeg == 0.0f) return r;
    const D2D1_POINT_2F c = rectCenterF(r);
    const D2D1_POINT_2F pts[4] = {
        rotateAroundPoint(D2D1::Point2F(r.left, r.top), c, angleDeg),
        rotateAroundPoint(D2D1::Point2F(r.right, r.top), c, angleDeg),
        rotateAroundPoint(D2D1::Point2F(r.right, r.bottom), c, angleDeg),
        rotateAroundPoint(D2D1::Point2F(r.left, r.bottom), c, angleDeg),
    };
    float x0 = pts[0].x, x1 = x0, y0 = pts[0].y, y1 = y0;
    for (const auto& p : pts) {
        x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
        y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
    }
    return D2D1::RectF(x0, y0, x1, y1);
}

// 任意矩形标注的顶部旋转手柄：局部顶部中点外移 dist，再随角度一起转
inline D2D1_POINT_2F rotateHandlePos(D2D1_RECT_F localRc, float angleDeg, float dist) {
    const D2D1_POINT_2F c = rectCenterF(localRc);
    return rotateAroundPoint(D2D1::Point2F(c.x, localRc.top - dist), c, angleDeg);
}

// 旋转后的右下角（缩放手柄命中 / 绘制）
inline D2D1_POINT_2F rotatedCorner(D2D1_RECT_F localRc, float angleDeg) {
    return rotateAroundPoint(D2D1::Point2F(localRc.right, localRc.bottom),
                             rectCenterF(localRc), angleDeg);
}

// 点是否命中旋转后的矩形（含 pad 容差）：把点逆旋转回局部坐标系再判
inline bool hitRotatedRect(D2D1_POINT_2F pt, D2D1_RECT_F localRc, float angleDeg, float pad = 0.0f) {
    const D2D1_POINT_2F q = toLocalPoint(pt, rectCenterF(localRc), angleDeg);
    return q.x >= localRc.left - pad && q.x <= localRc.right + pad &&
           q.y >= localRc.top - pad && q.y <= localRc.bottom + pad;
}

// 拖拽旋转步长：不按 Shift 时 1:1 连续跟手，按住 Shift 时 ×0.1 精细微调（Shift 不吸附角度）
inline float rotationStep(float deltaDeg, bool fine) {
    return deltaDeg * (fine ? 0.1f : 1.0f);
}

// ── 可旋转标注（文字 / 矩形 / 椭圆）与方形圆角共用几何（截图侧与画布侧共用一份）──────
// 三者共用 textAngle 旋转角，遵守本文件顶部「可旋转标注通用几何」约定，不再另开字段。
inline bool isRotatableToolOrdinal(int toolOrdinal) {
    return toolOrdinal == static_cast<int>(ToolType::Text) ||
           toolOrdinal == static_cast<int>(ToolType::Rect) ||
           toolOrdinal == static_cast<int>(ToolType::Ellipse);
}
inline D2D1_RECT_F expandRectF(D2D1_RECT_F r, float pad) {
    return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}
// 相邻两角半径之和不得超过短边，否则路径自交；统一钳到 min(w,h)/2
inline float cornerRadiusLimit(D2D1_RECT_F r) {
    return std::max(0.0f, std::min(r.right - r.left, r.bottom - r.top) * 0.5f);
}
// 四角内部控制点：沿 45° 对角线向内 inset + 该角圆角半径，再随整体旋转映射到世界坐标（顺序 TL,TR,BR,BL）
inline std::array<D2D1_POINT_2F, 4> cornerHandlePositions(D2D1_RECT_F localRc, float inset,
                                                          const std::array<float, 4>& radii, float angleDeg) {
    const D2D1_POINT_2F c = rectCenterF(localRc);
    const float d[4] = {
        (inset + radii[0]) * 0.70710678f, (inset + radii[1]) * 0.70710678f,
        (inset + radii[2]) * 0.70710678f, (inset + radii[3]) * 0.70710678f
    };
    return {
        toWorldPoint(D2D1::Point2F(localRc.left + d[0], localRc.top + d[0]), c, angleDeg),
        toWorldPoint(D2D1::Point2F(localRc.right - d[1], localRc.top + d[1]), c, angleDeg),
        toWorldPoint(D2D1::Point2F(localRc.right - d[2], localRc.bottom - d[2]), c, angleDeg),
        toWorldPoint(D2D1::Point2F(localRc.left + d[3], localRc.bottom - d[3]), c, angleDeg)
    };
}
// 鼠标（局部坐标）沿某个角的内向对角线投影：供「相对增量」拖动换算半径
inline float cornerRadiusProjection(D2D1_RECT_F r, int cornerIdx, D2D1_POINT_2F localPt) {
    constexpr float s = 0.70710678f;
    switch (cornerIdx) {
    case 0:  return ((localPt.x - r.left) + (localPt.y - r.top)) * s;
    case 1:  return ((r.right - localPt.x) + (localPt.y - r.top)) * s;
    case 2:  return ((r.right - localPt.x) + (r.bottom - localPt.y)) * s;
    default: return ((localPt.x - r.left) + (r.bottom - localPt.y)) * s;
    }
}

// 通用滚轮缩放步长：与具体标注组件无关，按滚轮方向给当前值 ±step 并钳制在 [minV, maxV]。
// 供文字字号 / 箭头尺寸 / 形状线宽 / 聚光灯半径 / 水印字号等所有组件复用。
inline float wheelScaleStep(float cur, int wheelDelta, float step, float minV, float maxV) {
    if (wheelDelta == 0) return cur;
    return std::clamp(cur + (wheelDelta > 0 ? step : -step), minV, maxV);
}

// ── 右下角整体缩放手柄（序号 / 放大镜 / 遮挡 / 画笔 / 角度 / 三角形 / 矩形 / 椭圆）──
// 文字用专属字号缩放手柄、箭头用三点控制、测量明确不要整体缩放、智能擦除已烘焙像素补丁缩放会错位，均不在此列。
// 按枚举序号判定：截图侧 ToolType 与画布侧 Tool 的前 17 项逐项一致，故两侧可共用一份判定
inline bool hasCornerResizeOrdinal(int toolOrdinal) {
    return toolOrdinal == static_cast<int>(ToolType::Step) ||
           toolOrdinal == static_cast<int>(ToolType::Magnifier) ||
           toolOrdinal == static_cast<int>(ToolType::Mosaic) ||
           toolOrdinal == static_cast<int>(ToolType::Blur) ||
           toolOrdinal == static_cast<int>(ToolType::Pen) ||
           toolOrdinal == static_cast<int>(ToolType::Highlighter) ||
           toolOrdinal == static_cast<int>(ToolType::Triangle) ||
           toolOrdinal == static_cast<int>(ToolType::Angle) ||
           toolOrdinal == static_cast<int>(ToolType::Rect) ||
           toolOrdinal == static_cast<int>(ToolType::Ellipse);
}
inline bool hasCornerResize(ToolType t) { return hasCornerResizeOrdinal(static_cast<int>(t)); }

// 以固定中心 c 按 factor 等比缩放一组坐标点与原尺寸；只吃标量，不依赖 Annotation/PresItem 结构，
// 截图与画布可共用同一份数学，杜绝两边各写一遍。
inline D2D1_POINT_2F scalePointAround(D2D1_POINT_2F p, D2D1_POINT_2F c, float factor) {
    return D2D1::Point2F(c.x + (p.x - c.x) * factor, c.y + (p.y - c.y) * factor);
}
inline float scaleClamped(float v, float factor, float minV, float maxV) {
    return std::clamp(v * factor, minV, maxV);
}
inline D2D1_POINT_2F cornerResizeHandlePos(D2D1_RECT_F bounds, D2D1_POINT_2F off, float pad) {
    return D2D1::Point2F(bounds.right + off.x + pad, bounds.bottom + off.y + pad);
}
// 右下角圆点「整体放大缩小」只缩放几何点；强度/线宽由滚轮单独控制，绝不在此耦合。
// 序号例外：其圆圈半径由 strokeWidth 派生，由调用方按 Step 类型显式缩放（与滚轮同效果）。
// angleEnd / arcR 只对 Angle 传、cornerRadii 只对 Rect 传（其余图元这些字段恒为 0，缩放会污染，故用可选指针隔离）。
inline void scaleItemGeometry(D2D1_POINT_2F c, float factor,
                               D2D1_POINT_2F& start, D2D1_POINT_2F& end,
                               std::vector<D2D1_POINT_2F>& points,
                               D2D1_POINT_2F* angleEnd = nullptr,
                               float* arcR = nullptr,
                               std::array<float, 4>* cornerRadii = nullptr) {
    start = scalePointAround(start, c, factor);
    end = scalePointAround(end, c, factor);
    for (auto& p : points) p = scalePointAround(p, c, factor);
    if (angleEnd) *angleEnd = scalePointAround(*angleEnd, c, factor);
    if (arcR && *arcR > 0.0f) *arcR = std::clamp(*arcR * factor, 12.0f, 400.0f);
    if (cornerRadii) for (float& r : *cornerRadii) r *= factor;
}

// ── 箭头形态通用几何（截图 / 画布 / 导出共用）──────────────────────────────
// 直线箭头的中间控制点显示在线段中点；折线/曲线使用已存储的 arrowMid。
inline D2D1_POINT_2F arrowMidPoint(D2D1_POINT_2F start, D2D1_POINT_2F end,
                                   D2D1_POINT_2F storedMid, ArrowKind kind) {
    if (kind == ArrowKind::Straight)
        return D2D1::Point2F((start.x + end.x) * 0.5f, (start.y + end.y) * 0.5f);
    return storedMid;
}

// 反推二次贝塞尔控制点，使曲线在 t=0.5 处恰好经过 mid（拖中间点才跟手）
inline D2D1_POINT_2F arrowCurveControl(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F mid) {
    return D2D1::Point2F(2.0f * mid.x - (a.x + b.x) * 0.5f,
                         2.0f * mid.y - (a.y + b.y) * 0.5f);
}

// 二次贝塞尔采样（起点 a / 控制点 c / 终点 b）：供 tapered 轮廓与命中判定复用。
// 杆身绘制走 AddQuadraticBezier 真曲线段，由 D2D 按像素细分，任意弯曲都圆滑。
inline std::vector<D2D1_POINT_2F> quadraticBezierPoints(D2D1_POINT_2F a, D2D1_POINT_2F c,
                                                       D2D1_POINT_2F b, int steps) {
    std::vector<D2D1_POINT_2F> p;
    p.reserve(static_cast<size_t>(steps) + 1);
    for (int k = 0; k <= steps; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(steps);
        const float u = 1.0f - t;
        p.push_back(D2D1::Point2F(u * u * a.x + 2.0f * u * t * c.x + t * t * b.x,
                                  u * u * a.y + 2.0f * u * t * c.y + t * t * b.y));
    }
    return p;
}

// 采样密度按控制多边形长度自适应：控制点越远（弯曲越大）段数越多，
// 杜绝固定 16 段折线在大弯曲处的可见折角。
inline int bezierSampleSteps(D2D1_POINT_2F a, D2D1_POINT_2F c, D2D1_POINT_2F b, int minSteps = 16) {
    const float poly = std::hypot(c.x - a.x, c.y - a.y) + std::hypot(b.x - c.x, b.y - c.y);
    return std::clamp(static_cast<int>(poly / 2.0f), minSteps, 512);
}

// 按形态采样路径点（含首尾）：供统一绘制与命中判定复用
inline std::vector<D2D1_POINT_2F> arrowPathPoints(D2D1_POINT_2F start, D2D1_POINT_2F end,
                                                  D2D1_POINT_2F mid, ArrowKind kind,
                                                  int curveSteps = 16) {
    if (kind == ArrowKind::Straight) return { start, end };
    if (kind == ArrowKind::Elbow)    return { start, mid, end };
    const D2D1_POINT_2F c = arrowCurveControl(start, end, mid);
    return quadraticBezierPoints(start, c, end,
                                 std::max(curveSteps, bezierSampleSteps(start, c, end)));
}

// ── 直线工具多锚点路径几何（截图 / 画布 / 导出共用）──────────────────────
// 锚点序列 = start + mids + end；mids 复用 Annotation::points / PresItem::pts。
// 每段中点有一个「拖出柄」，拖它就把该段一分为二，锚点数 +1，可无限细分。
inline std::vector<D2D1_POINT_2F> lineAnchorPoints(D2D1_POINT_2F start, D2D1_POINT_2F end,
                                                   const std::vector<D2D1_POINT_2F>& mids) {
    std::vector<D2D1_POINT_2F> p;
    p.reserve(mids.size() + 2);
    p.push_back(start);
    for (const auto& m : mids) p.push_back(m);
    p.push_back(end);
    return p;
}

struct CubicBezierSeg {
    D2D1_POINT_2F c1, c2, end;
};

// Catmull-Rom → 三次贝塞尔：曲线经过全部锚点且切线连续（等价 QPainterPath::cubicTo 串联）
inline std::vector<CubicBezierSeg> lineBezierSegments(const std::vector<D2D1_POINT_2F>& p) {
    std::vector<CubicBezierSeg> segs;
    if (p.size() < 2) return segs;
    segs.reserve(p.size() - 1);
    for (size_t i = 0; i + 1 < p.size(); ++i) {
        const D2D1_POINT_2F p0 = p[i == 0 ? 0 : i - 1];
        const D2D1_POINT_2F p1 = p[i];
        const D2D1_POINT_2F p2 = p[i + 1];
        const D2D1_POINT_2F p3 = p[i + 2 < p.size() ? i + 2 : p.size() - 1];
        segs.push_back({ D2D1::Point2F(p1.x + (p2.x - p0.x) / 6.0f, p1.y + (p2.y - p0.y) / 6.0f),
                         D2D1::Point2F(p2.x - (p3.x - p1.x) / 6.0f, p2.y - (p3.y - p1.y) / 6.0f),
                         p2 });
    }
    return segs;
}

inline D2D1_POINT_2F cubicBezierAt(D2D1_POINT_2F p1, D2D1_POINT_2F c1,
                                   D2D1_POINT_2F c2, D2D1_POINT_2F p2, float t) {
    const float u = 1.0f - t;
    return D2D1::Point2F(u * u * u * p1.x + 3.0f * u * u * t * c1.x + 3.0f * u * t * t * c2.x + t * t * t * p2.x,
                         u * u * u * p1.y + 3.0f * u * u * t * c1.y + 3.0f * u * t * t * c2.y + t * t * t * p2.y);
}

// 每段中点的拖出柄：折线取线段中点，曲线取该段贝塞尔 t=0.5（柄落在曲线上）
inline std::vector<D2D1_POINT_2F> lineMidHandles(const std::vector<D2D1_POINT_2F>& anchors, bool curved) {
    std::vector<D2D1_POINT_2F> h;
    if (anchors.size() < 2) return h;
    h.reserve(anchors.size() - 1);
    if (curved) {
        const auto segs = lineBezierSegments(anchors);
        for (size_t i = 0; i < segs.size(); ++i)
            h.push_back(cubicBezierAt(anchors[i], segs[i].c1, segs[i].c2, segs[i].end, 0.5f));
    } else {
        for (size_t i = 0; i + 1 < anchors.size(); ++i)
            h.push_back(D2D1::Point2F((anchors[i].x + anchors[i + 1].x) * 0.5f,
                                      (anchors[i].y + anchors[i + 1].y) * 0.5f));
    }
    return h;
}

// 路径采样点（含首尾）：曲线按段长自适应加密，折线直接返回锚点；供命中 / 包围盒复用
inline std::vector<D2D1_POINT_2F> lineSamplePoints(const std::vector<D2D1_POINT_2F>& anchors, bool curved) {
    if (!curved || anchors.size() < 2) return anchors;
    std::vector<D2D1_POINT_2F> out;
    out.push_back(anchors[0]);
    const auto segs = lineBezierSegments(anchors);
    for (size_t i = 0; i < segs.size(); ++i) {
        const auto& s = segs[i];
        const float chord = std::hypot(s.end.x - anchors[i].x, s.end.y - anchors[i].y);
        const int steps = std::clamp(static_cast<int>(chord / 3.0f), 12, 256);
        for (int k = 1; k <= steps; ++k)
            out.push_back(cubicBezierAt(anchors[i], s.c1, s.c2, s.end,
                                        static_cast<float>(k) / static_cast<float>(steps)));
    }
    return out;
}

// ── 三角形 → 可编辑多边形几何（截图 / 画布 / 导出共用）────────────────────
// pts 为空时由 start/end 派生等腰三角形 3 顶点；非空时 pts 即完整顶点序列（可无限加顶点）。
inline std::vector<D2D1_POINT_2F> triangleVertices(D2D1_POINT_2F start, D2D1_POINT_2F end,
                                                    const std::vector<D2D1_POINT_2F>& pts) {
    if (!pts.empty()) return pts;
    const float l = std::min(start.x, end.x), r = std::max(start.x, end.x);
    const float t = std::min(start.y, end.y), b = std::max(start.y, end.y);
    return { D2D1::Point2F((l + r) * 0.5f, t),
             D2D1::Point2F(l, b),
             D2D1::Point2F(r, b) };
}
// 闭合多边形每条边的中点拖出柄（含最后一条「末顶点→首顶点」闭合边，可无限细分）
inline std::vector<D2D1_POINT_2F> polygonMidHandles(const std::vector<D2D1_POINT_2F>& v) {
    std::vector<D2D1_POINT_2F> h;
    const size_t n = v.size();
    if (n < 3) return h;
    h.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const D2D1_POINT_2F& a = v[i];
        const D2D1_POINT_2F& b = v[(i + 1) % n];
        h.push_back(D2D1::Point2F((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f));
    }
    return h;
}

// RAII：在 D2D RenderTarget 上临时叠加「绕 c 旋转」变换，离开作用域自动恢复，杜绝漏恢复污染后续绘制
class ScopedRotation {
public:
    ScopedRotation(ID2D1RenderTarget* rt, float angleDeg, D2D1_POINT_2F c)
        : rt_(rt), active_(rt != nullptr && angleDeg != 0.0f) {
        if (active_) {
            rt_->GetTransform(&oldXf_);
            rt_->SetTransform(D2D1::Matrix3x2F::Rotation(angleDeg, c) * oldXf_);
        }
    }
    ~ScopedRotation() { if (active_) rt_->SetTransform(oldXf_); }
    ScopedRotation(const ScopedRotation&) = delete;
    ScopedRotation& operator=(const ScopedRotation&) = delete;
private:
    ID2D1RenderTarget* rt_;
    D2D1_MATRIX_3X2_F oldXf_{};
    bool active_;
};

enum class DistanceUnit {
    Mm = 0,
    Cm,
    M,
    Km,
    Px,
    Pt,
    In,
    Ft,
    Um,
};

enum class AngleRange {
    Deg180 = 0,
    Deg360,
};

enum class AngleUnit {
    Degree = 0,
    Radian,
};

// ── 角度弧几何（绘制 / 命中 / 弧中点拖柄共用一份，杜绝四处各算一遍）──────────
struct AngleArcInfo {
    double a1 = 0.0, a2 = 0.0, sweep = 0.0, midAng = 0.0;
    bool sweepCCW = true;
};
inline AngleArcInfo angleArcInfo(D2D1_POINT_2F v, D2D1_POINT_2F arm1,
                                 D2D1_POINT_2F arm2, AngleRange rangeMode) {
    constexpr double kPi = 3.14159265358979323846;
    AngleArcInfo g;
    g.a1 = std::atan2(static_cast<double>(arm1.y - v.y), static_cast<double>(arm1.x - v.x));
    g.a2 = std::atan2(static_cast<double>(arm2.y - v.y), static_cast<double>(arm2.x - v.x));
    double ccw = std::fmod(g.a1 - g.a2, 2.0 * kPi);
    if (ccw < 0.0) ccw += 2.0 * kPi;
    g.sweepCCW = true;
    g.sweep = ccw;
    if (rangeMode == AngleRange::Deg180 && ccw > kPi) {
        g.sweepCCW = false;
        g.sweep = 2.0 * kPi - ccw;
    }
    g.midAng = g.sweepCCW ? (g.a1 - g.sweep * 0.5) : (g.a1 + g.sweep * 0.5);
    return g;
}
// 弧半径上限：两条边中较短者（弧端点画在两边方向上，半径不得超过它）
inline float angleArcMaxRadius(D2D1_POINT_2F v, D2D1_POINT_2F arm1, D2D1_POINT_2F arm2) {
    return std::min(std::hypot(arm1.x - v.x, arm1.y - v.y),
                    std::hypot(arm2.x - v.x, arm2.y - v.y));
}
// 弧半径：overrideR>0 表示用户拖过弧柄，用记录值但不得超过较短边；否则按两边较短者自适应
inline float angleArcRadius(D2D1_POINT_2F v, D2D1_POINT_2F arm1, D2D1_POINT_2F arm2,
                            float dpiScale, float overrideR) {
    const float minLen = angleArcMaxRadius(v, arm1, arm2);
    if (overrideR > 0.0f) return std::min(overrideR, minLen);
    return std::min(std::clamp(minLen * 0.28f, 16.0f * dpiScale, 46.0f * dpiScale),
                    std::max(6.0f * dpiScale, minLen * 0.65f));
}
// 弧中点拖柄：角平分线方向 × 弧半径（与绘制的圆弧中点重合）
inline D2D1_POINT_2F angleArcHandlePos(D2D1_POINT_2F v, D2D1_POINT_2F arm1,
                                        D2D1_POINT_2F arm2, AngleRange rangeMode,
                                        float dpiScale, float overrideR) {
    const AngleArcInfo g = angleArcInfo(v, arm1, arm2, rangeMode);
    const float r = angleArcRadius(v, arm1, arm2, dpiScale, overrideR);
    return D2D1::Point2F(v.x + static_cast<float>(std::cos(g.midAng)) * r,
                         v.y + static_cast<float>(std::sin(g.midAng)) * r);
}

struct Annotation {
    ToolType type = ToolType::Rect;
    uint32_t colorRgb = 0xEF4444;
    float strokeWidth = 3.0f;
    float maskStrength = 3.0f; // 遮挡强度（马赛克块/模糊半径），与笔刷直径解耦；滚轮/滑块只改它
    float zoom = 2.0f; // 放大镜专用倍率（1.5x ~ 8.0x）
    bool magnifierRect = false; // 放大镜形态：false=圆形, true=方形框选
    DistanceUnit distUnit = DistanceUnit::Mm;
    int distDecimals = 2; // 距离小数位数：0=整数, 1/2/3 位小数
    bool distHasCustom = false;
    double distCustomValue = 0.0;
    AngleRange angleRange = AngleRange::Deg180;
    AngleUnit angleUnit = AngleUnit::Degree;
    int angleDecimals = 0; // 角度小数位数：0=整数, 1/2/3 位小数
    float angleArcR = 0.0f; // 角度圆弧半径（0=按两边长度自适应；拖弧中点后记录为固定值）
    D2D1_POINT_2F start{ 0.0f, 0.0f };
    D2D1_POINT_2F end{ 0.0f, 0.0f };
    D2D1_POINT_2F angleEnd{ 0.0f, 0.0f }; // 角度测量第二条边端点（start=顶点, end=边1端点, angleEnd=边2端点）
    // 箭头：中间控制点 / 路径形态 / 杆是否尾部收尖（默认直线等粗杆）
    D2D1_POINT_2F arrowMid{ 0.0f, 0.0f };
    ArrowKind arrowKind = ArrowKind::Straight;
    bool arrowTapered = false;
    std::vector<D2D1_POINT_2F> points;
    int stepNumber = 1;
    std::wstring text;
    std::wstring fontFamily = L"Microsoft YaHei UI";
    float fontSize = 22.0f;
    bool bold = true;
    bool italic = false;
    bool outline = false;
    uint32_t outlineColorRgb = 0xFFFFFF;
    float outlineWidth = 3.0f;
    float textAngle = 0.0f;         // 文字 / 矩形 / 椭圆共用旋转角度（度，绕各自局部矩形中心）
    // 方形四角独立圆角半径（TL,TR,BR,BL；0=直角，单位与坐标一致）：四角内部柄拖动改单角，Shift 联动四角
    std::array<float, 4> cornerRadii{};
    float watermarkAngle = -30.0f;  // 水印旋转角度（-180°..+180°）
    float watermarkOpacity = 0.25f; // 水印透明度（0.05..1.0）
    std::shared_ptr<const ImageBuffer> erasePatch; // 智能橡皮擦预计算局部修复补丁（COW 共享，撤销栈零像素拷贝）
    RECT eraseRect{};               // erasePatch 对应原图坐标
};

class AnnotationDocument {
public:
    void clear();
    void pushUndoSnapshot();
    bool undo();
    bool redo();
    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

    int add(Annotation item);
    void removeAt(int index);
    void moveAt(int index, float dx, float dy);

    int hitTest(D2D1_POINT_2F pt) const;
    D2D1_RECT_F boundsOf(const Annotation& a) const;
    int nextStepNumber() const;

    const std::vector<Annotation>& items() const { return items_; }
    std::vector<Annotation>& itemsMut() { return items_; }

    // 为 SmartErase 图元按当前底图生成内容识别填充补丁（自动叠加已有 SmartErase 层，支持连续抹除）
    void bakeSmartErase(Annotation& item, const ImageBuffer& baseImg) const;

    // 统一渲染单个图元（屏幕覆盖层 originOffset={0,0}，离屏导出 originOffset={-sel.left,-sel.top}）
    static void drawItem(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                         const Annotation& a, bool selected, D2D1_POINT_2F originOffset);

    // 统一文字布局与渲染（供图元显示、离屏合成与无框直绘编辑器共用，确保字体/粗体/斜体/描边完全一致）
    static D2D1_SIZE_F textBoundsFor(const std::wstring& text, float fontSize, bool bold, bool italic,
                                     const std::wstring& fontFamily = L"Microsoft YaHei UI");
    // 原始文字度量（未做最小宽高裁剪）；内部带小容量缓存，命中时不新建任何 DWrite 对象。
    // 度量失败返回 { -1, -1 }，由调用方决定兜底尺寸。
    static D2D1_SIZE_F textMetricsFor(const std::wstring& text, float fontSize, bool bold, bool italic,
                                      const std::wstring& fontFamily = L"Microsoft YaHei UI");
    static ComPtr<IDWriteTextLayout> createTextLayout(const std::wstring& text, float fontSize,
                                                      bool bold, bool italic,
                                                      const std::wstring& fontFamily = L"Microsoft YaHei UI");
    static void drawStyledText(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                               D2D1_POINT_2F pos, uint32_t colorRgb, bool outline,
                               uint32_t outlineColorRgb, float outlineWidth);
    // 闭合多边形描边（三角形工具的可编辑多角形共用，顶点序列由 triangleVertices 提供）
    static void drawPolygonShape(ID2D1RenderTarget* rt, const std::vector<D2D1_POINT_2F>& v,
                                  uint32_t colorRgb, float strokeWidth);
    // 方形四角独立圆角的闭合描边路径（截图 / 画布 / 导出共用；半径 0 的角退化为直线）
    static void drawRoundedRectShape(ID2D1RenderTarget* rt, D2D1_RECT_F r,
                                     const std::array<float, 4>& radii,
                                     uint32_t colorRgb, float strokeWidth);
    // 统一箭头绘制：截图 / 画布 / 导出共用。坐标为最终像素，swLogical 为逻辑线宽，dpi 为缩放比。
    // 杆用圆头描边（Tapered 时改渐宽填充），头部三角独立填充且尺寸与线宽解耦，杜绝放大成巨大实心楔形。
    static void drawArrow(ID2D1RenderTarget* rt, D2D1_POINT_2F start, D2D1_POINT_2F end,
                          D2D1_POINT_2F mid, uint32_t colorRgb, float swLogical, float dpi,
                          ArrowKind kind, bool tapered);
    // 统一直线绘制：折线依次 AddLine，曲线用 AddBezier 真几何段（经过全部锚点、切线连续）
    static void drawLinePath(ID2D1RenderTarget* rt, const std::vector<D2D1_POINT_2F>& anchors,
                             bool curved, uint32_t colorRgb, float swLogical, float dpi);
    struct DistanceInlineEditDraw {
        const std::wstring* editBuf = nullptr; // 非空表示原位编辑中，绘制 *editBuf + " " + unit
        size_t anchorPos = 0;                  // 选区起点索引（与 caretPos 构成选区范围）
        size_t caretPos = 0;                   // 光标在 editBuf 中的字符索引
        bool showFrame = true;                 // 是否绘制文字同款蓝色虚线编辑框
        bool caretVisible = true;              // 光标闪烁状态
    };
    static void drawDistanceMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
                                    uint32_t colorRgb, float strokeWidth,
                                    DistanceUnit unit = DistanceUnit::Mm, int decimals = 2,
                                    bool hasCustom = false, double customValue = 0.0,
                                    float dpiScale = 1.0f,
                                    const DistanceInlineEditDraw* inlineEdit = nullptr);
    static D2D1_RECT_F distanceLabelRect(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                         const std::wstring& labelText, float dpiScale = 1.0f);
    static size_t hitTestDistanceInlineCaret(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                             DistanceUnit unit, const std::wstring& editBuf,
                                             D2D1_POINT_2F clickPt, float dpiScale = 1.0f);
    static void drawAngleMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F vertex,
                                 D2D1_POINT_2F arm1, D2D1_POINT_2F arm2,
                                 bool hasSecondArm, uint32_t colorRgb, float strokeWidth,
                                 AngleRange rangeMode = AngleRange::Deg180,
                                 AngleUnit unit = AngleUnit::Degree,
                                 int decimals = 0, float dpiScale = 1.0f,
                                 float arcROverride = 0.0f);
    static void drawWatermarkTiled(ID2D1RenderTarget* rt, D2D1_RECT_F targetRect,
                                   const std::wstring& text, const std::wstring& fontFamily,
                                   float fontSize, uint32_t colorRgb,
                                   float angleDeg, float opacity, float dpiScale = 1.0f);

    // 将选区底图与全部矢量图元合成为最终 32bpp BGRA 图像
    ImageBuffer compose(const ImageBuffer& fullImg, const RECT& selRect) const;
    // 多选区合并合成：外接包围盒为画布，并集选区内保留原图与标注（含满铺水印），空白处全透明 (Alpha=0)
    ImageBuffer compose(const ImageBuffer& fullImg, const SelectionRegion& region) const;
    // 在已合并好的透明/异形底图上叠加新绘制的标注与满铺水印（严格保留原底图 Alpha 掩码，空白处绝对透明）
    ImageBuffer composeOnMerged(const ImageBuffer& mergedBase, const RECT& mergedScreenRect,
                                const SelectionRegion& localCompactRegion) const;

private:
    std::vector<Annotation> items_;
    std::vector<std::vector<Annotation>> undoStack_;
    std::vector<std::vector<Annotation>> redoStack_;
};

// 将 DirectWrite 字体家族名转为工具栏简短中文/可读标签
std::wstring friendlyFontLabel(const std::wstring& family);

// 弹出原生字体选择菜单（常用已安装字体 + “更多系统字体...”系统字体框），返回是否选中新字体
bool pickFontFamilyMenu(HWND owner, POINT screenPt, const std::wstring& currentFamily,
                        std::wstring& outFamily, const RECT* excludeScreenRect = nullptr);

// 距离工具：单位文案、数值格式化、输入解析、更多单位与小数位弹出菜单
const wchar_t* distanceUnitLabel(DistanceUnit unit);
std::wstring formatDistanceNumber(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue);
std::wstring formatDistanceLabel(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue);
std::wstring formatDistanceShortNumber(double val);
bool parseDistanceCustomInput(const std::wstring& input, bool& outHasCustom, double& outValue);
bool pickDistanceMoreUnitMenu(HWND owner, POINT screenPt, DistanceUnit currentUnit,
                              DistanceUnit& outUnit, const RECT* excludeScreenRect = nullptr);
bool pickDistanceDecimalsMenu(HWND owner, POINT screenPt, int currentDecimals,
                              int& outDecimals, const RECT* excludeScreenRect = nullptr);

// 角度测量：根据顶点与两射线端点计算弧度并格式化度数/弧度文案
double computeAngleMeasureRadians(D2D1_POINT_2F vertex, D2D1_POINT_2F arm1, D2D1_POINT_2F arm2, AngleRange rangeMode);
std::wstring formatAngleLabel(double radians, AngleUnit unit, int decimals);

} // namespace yg
