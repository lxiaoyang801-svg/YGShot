#pragma once
#include "video_timeline.h"

#include <string>

namespace yg {

// 剪辑器「保存并关闭」在「剪辑过 + 没导出过」时落盘的导出项目规格。
// 纯文本 UTF-8 行式 key=value + 区间行；双击可回到剪辑器重新导出，
// CLI (--export-project) 可用同一项目反复调整导出设置并统计耗时/出错率。
struct ExportProjectSpec {
    VideoEditProject proj;
    int recResolution = 0;  // 导出设置覆盖（对应 AppSettings::recResolution）
    int gifFps = 15;        // 对应 AppSettings::gifFps
    int gifResolution = 0;  // 对应 AppSettings::gifResolution
};

bool writeExportProject(const std::wstring& path, const ExportProjectSpec& spec);
bool readExportProject(const std::wstring& path, ExportProjectSpec& out);

// HKCU 文件关联：.ygproj -> YGShot.exe --open-project="%1"（仅当前用户，不动 HKLM）
bool registerYgprojAssociation();

int runExportProjectTestCli();
int runExportProjectCli(const std::wstring& cmdLine);

}
