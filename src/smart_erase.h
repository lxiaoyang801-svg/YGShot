#pragma once
#include "common.h"
#include "capture.h"

namespace yg {

// 纯 C++20 内容识别智能消除（对标 PS Content-Aware Fill，零第三方库）：
// - 阶段 1：边界 BFS 初值 + 超松弛拉普拉斯调和扩散（纯色/渐变/界面背景零接缝）
// - 阶段 2：背景复杂度自适应检测 + 多尺度 PatchMatch 纹理块匹配重建（线条/壁纸/照片自然续接）
// 输出 outPatch 为 32bpp BGRA 预乘 Alpha 局部补丁（边缘 2px 柔和羽化），对应图像坐标系 outRect。
bool computeSmartEraseRect(const ImageBuffer& fullImg, const D2D1_RECT_F& normRect,
                           ImageBuffer& outPatch, RECT& outRect);

bool computeSmartEraseStroke(const ImageBuffer& fullImg, const std::vector<D2D1_POINT_2F>& points,
                             float brushDiameter, ImageBuffer& outPatch, RECT& outRect);

} // namespace yg
