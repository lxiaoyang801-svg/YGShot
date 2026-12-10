#pragma once
#include "common.h"

namespace yg {

struct WindowCandidate {
    RECT rect; // 相对虚拟桌面左上角的物理像素坐标
    HWND hwnd;
};

// 抓取整个虚拟桌面（多显示器）为 32bpp BGRA 缓冲区（优先 DXGI 高速通道，异常自动回退 GDI）
bool captureVirtualScreen(RECT& outVirtualBounds, ImageBuffer& outImage, bool requireFreshFrame = false);

// 仅使用 GDI BitBlt 抓取整个虚拟桌面（兜底与性能基准对比使用）
bool captureVirtualScreenGdi(RECT& outVirtualBounds, ImageBuffer& outImage);

// 枚举顶层可见窗口（按 Z-Order 从前到后），用于截图悬停自动吸附。
// exclude 只放「自己的遮罩/工具条」这类必须跳过、否则永远命中自己的句柄；
// 不要放整个进程 —— 设置窗口、预览窗口这些正常窗口用户是要能框的。
std::vector<WindowCandidate> enumerateTopWindows(const RECT& virtualBounds,
                                                 const std::vector<HWND>& exclude = {});

// 裁切图像子区域
ImageBuffer cropImage(const ImageBuffer& src, const RECT& rc);

// 写入图像到剪贴板（同时写入 CF_DIB 与 PNG 格式以兼容所有应用）
bool copyImageToClipboard(HWND owner, const ImageBuffer& img);

// 写入文本到剪贴板
bool copyTextToClipboard(HWND owner, const std::wstring& text);

// 使用 WIC 保存图像到指定路径（支持 .png / .jpg / .bmp；可在后台 I/O 线程安全调用）
bool saveImageToFile(const std::wstring& path, const ImageBuffer& img);

// 使用 WIC 读取图像文件为 32bpp BGRA 缓冲区
bool loadImageFromFile(const std::wstring& path, ImageBuffer& outImg);

// 从本 EXE 内嵌的 PNG 资源解码为 32bpp BGRA 缓冲区（单文件便携，不依赖外部图片文件）
bool loadImageFromPngResource(int resId, ImageBuffer& outImg);

// 仅弹出系统另存为对话框获取目标路径（不阻塞写盘）
bool pickSaveImagePath(HWND owner, std::wstring& outPath);

// 弹出系统另存为对话框并同步保存图像
bool saveImageWithDialog(HWND owner, const ImageBuffer& img, std::wstring* outPath = nullptr);

// 投递后台磁盘 I/O 任务（单工作线程顺序执行，线程内独立初始化 COM/WIC，彻底不阻塞 UI）
void enqueueBackgroundIo(std::function<void()> task);

// 排空并安全关闭后台磁盘 I/O 线程（程序退出前调用，确保全部图片与收藏记录完整落盘）
void flushBackgroundIo();

// 从剪贴板读取图片；若剪贴板为纯文本则自动渲染成文本卡片位图
bool readClipboardImageOrText(ImageBuffer& outImg);

} // namespace yg
