#pragma once
#include "video_timeline.h"

#include <atomic>
#include <functional>
#include <string>

namespace yg {

// C1：仅"裁剪头尾 / 删除中间段"（无裁剪画面、无运镜、无变速、无摄像头、无点击波纹/按键 OSD、
// 输出分辨率与源一致）时，直接以 H.264 + AAC 压缩样本直拷重封装，完全不重编码，实现"秒出"。
//
// 语义：段起点会对齐到"距离最近的关键帧"（实测录制端 GOP 约 0.5~1 秒，因此每段起点最多偏差
// 半个 GOP 的画面，距离相同时优先保留更多画面），段尾精确不越界，解码绝对正确且绝不丢用户保留的内容。
//
// 返回 true  = 成功产出 dstPath（调用方直接把 partPath 挪到正式路径即可）
// 返回 false = 不满足条件 / 源不支持直拷 / 中途失败 / 被取消（调用方必须清掉 dstPath 半成品，
//              并回退到逐帧重编码路径）
bool tryRemuxTrimOnly(const VideoEditProject& proj,
                      const std::wstring& srcPath,
                      const std::wstring& dstPath,
                      std::atomic<bool>& cancel,
                      const std::function<void(int)>& onProgress);

} // namespace yg
