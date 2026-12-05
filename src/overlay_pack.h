#pragma once
#include "common.h"

namespace yg {

// 获取程序数据根目录：统一存放在 EXE 同目录 <exeDir>\data（全便携，不写系统盘 AppData）
std::wstring getAppDataRoot();

// 查询当前 EXE 尾部 PE Overlay 是否携带指定名称的子包（如 "ocr"、"translate"）
bool hasEmbeddedPack(const char* packName);

// 确保指定子包已就绪并返回其本地目录路径：
// 1. 优先检查 EXE 同目录 <packName> 文件夹（允许用户手工放置外置依赖，如 <exeDir>\translate\）
// 2. 若 EXE 尾部内嵌该子包，校验 SHA-256 并按需流式解压到 runtime\<packName>_<hash8>\
// 3. 若未内嵌则检查已下载的 runtime\<packName>\ 目录
bool ensurePackReady(const char* packName, std::wstring& outDir, std::wstring* outErr = nullptr);

// 返回离线翻译外置依赖缺失时的标准中文提示（包含当前 EXE 同目录 translate 路径）
std::wstring getTranslateMissingHint();

// 通用内存 ZIP 解压到目标目录（支持 Stored 与 Deflate，遍历 Central Directory，防路径穿越）
bool extractZipMemoryToDir(const uint8_t* zipData, size_t zipSize, const std::wstring& destDir,
                           std::wstring* outErr = nullptr);

// 计算内存块 SHA-256
void computeSha256(const uint8_t* data, size_t len, uint8_t out[32]);

} // namespace yg
