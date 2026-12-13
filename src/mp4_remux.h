#pragma once
#include "common.h"
#include "video_timeline.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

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

// 多源顺序拼接：把若干段 MP4 的原生 H.264 压缩样本按顺序直拷进一个新 MP4，
// 只重基时间戳（outBaseNs 累加），零重编码，像素逐字节不变。
// 段必须同尺寸/同帧率/同编码参数，且新段以 IDR 起始（独立 SinkWriter 天然满足）。
// writeAudio 可选：全部视频样本写完后、Finalize 之前调用，由调用方一次性写入连续音频轨，
// 避免 AAC 帧在段边界被切开。返回 false 时 dstPath 半成品会被删除。
struct ConcatSegmentOptions {
    std::vector<std::wstring> srcPaths;
    std::wstring dstPath;
    std::atomic<bool>* cancel = nullptr;
    std::function<void(int)> onProgress;
    std::function<bool(IMFSinkWriter* writer, DWORD audioStream)> writeAudio;
};

bool concatSegmentFiles(const ConcatSegmentOptions& opt);

// 零重编码拼接前的一致性闸门：尺寸/帧率/profile/level/SPS-PPS 必须逐项一致，
// 否则压缩域混拼会用第一段的 avcC 解后面所有段，直接花屏。失败时 outReason 给出第一处差异。
bool probeConcatCompatibility(const std::vector<std::wstring>& paths, std::string& outReason);

// CLI 诊断：YGShot.exe --concat-compat-test=<pathA>|<pathB>
int runConcatCompatTestCli(const std::wstring& args);

} // namespace yg
