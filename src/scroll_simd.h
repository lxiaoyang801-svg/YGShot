#pragma once
#include <cstdint>

// 长截图的 AVX2 加速单元（本 TU 用 /arch:AVX2 编译，见 CMakeLists）。
// 调用前必须先确认 CPU 支持 AVX2（scroll_capture.cpp 里 cpuHasAvx2()），否则会执行非法指令。
namespace scrollsimd {

// BGRA → 亮度，dst[x] = (29*B + 150*G + 77*R + 128) >> 8，与 lumaOf 逐像素相同。
// 用于 makeGrayDown 的输入行与金字塔第 0 层（两处原来都在逐像素调 lumaOf）。
void lumaRow(const uint8_t* bgra, uint8_t* dst, int pixels);

}  // namespace scrollsimd
