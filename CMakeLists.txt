cmake_minimum_required(VERSION 3.20)
project(YGShot VERSION 1.6.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 静态链接 MSVC 运行时 (/MT)，实现真正免安装单 EXE
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# 第三方轻量二维码解码库 quirc (ISC 协议，纯 C 零依赖)
add_library(quirc STATIC
    third_party/quirc/quirc.c
    third_party/quirc/decode.c
    third_party/quirc/identify.c
    third_party/quirc/version_db.c
)
target_include_directories(quirc PUBLIC third_party/quirc)
if(MSVC)
    target_compile_options(quirc PRIVATE /W0 $<$<CONFIG:Release>:/O2 /Oi /Gy /Gw /GL>)
endif()

add_executable(YGShot WIN32
    src/main.cpp
    src/tray.cpp
    src/capture.cpp
    src/dxgi_capture.cpp
    src/smart_selector.cpp
    src/selection_region.cpp
    src/smart_erase.cpp
    src/annotation.cpp
    src/overlay.cpp
    src/pin.cpp
    src/overlay_pack.cpp
    src/ocr_engine.cpp
    src/ocr_worker.cpp
    src/ocr_panel.cpp
    src/ocr_overlay_layer.cpp
    src/translate_engine.cpp
    src/translate_online.cpp
    src/translate_worker.cpp
    src/scroll_capture.cpp
    src/scroll_simd.cpp
    src/history.cpp
    src/lang.cpp
    src/settings.cpp
    src/settings_window.cpp
    src/qr_scanner.cpp
    src/presenter.cpp
    src/gif_encoder.cpp
    src/wgc_capture.cpp
    src/wgc_monitor_capture.cpp
    src/gpu_compositor.cpp
    src/video_timeline.cpp
    src/screen_recorder.cpp
    src/recorder_ui.cpp
    src/video_editor.cpp
    src/export_bench.cpp
    src/mp4_remux.cpp
    src/mp4_segment_writer.cpp
    src/export_project.cpp
    res/app.rc
)

# 统一版本号唯一入口：只需修改上方 project(YGShot VERSION x.y.z)
# 自动生成 app_version.h（供 C++ 与 app.rc 共用）和 app.manifest
set(YGSHOT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(res/app_version.h.in "${YGSHOT_GEN_DIR}/app_version.h" @ONLY)
configure_file(res/app.manifest.in "${YGSHOT_GEN_DIR}/app.manifest" @ONLY)
set_source_files_properties(res/app.rc PROPERTIES
    OBJECT_DEPENDS "${YGSHOT_GEN_DIR}/app_version.h;${YGSHOT_GEN_DIR}/app.manifest"
)

target_include_directories(YGShot PRIVATE src "${YGSHOT_GEN_DIR}")

# 开发期性能探针开关（默认关闭，产品包不包含任何探针代码）：
#   cmake -DYGSHOT_ENABLE_BENCH=ON  → 编译出 --rec-bench= 启动耗时基准
option(YGSHOT_ENABLE_BENCH "Build dev-only benchmark CLIs (--rec-bench)" OFF)

target_compile_definitions(YGShot PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

if(YGSHOT_ENABLE_BENCH)
    target_compile_definitions(YGShot PRIVATE YGSHOT_ENABLE_BENCH=1)
endif()

if(MSVC)
    # AVX2 加速单元单独开 /arch:AVX2；该 TU 的入口只在运行期确认 CPU 支持后才被调用，
    # 其余文件保持默认指令集，老机器不会踩到非法指令。
    set_source_files_properties(src/scroll_simd.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    target_compile_options(YGShot PRIVATE
        /utf-8
        /W4
        /permissive-
        /Zc:__cplusplus
        $<$<CONFIG:Release>:/O2 /Oi /Gy /Gw /GL>
    )
    target_link_options(YGShot PRIVATE
        /MANIFEST:NO
        /DELAYLOAD:d2d1.dll
        /DELAYLOAD:d3d11.dll
        /DELAYLOAD:dxgi.dll
        /DELAYLOAD:DWrite.dll
        /DELAYLOAD:OLEAUT32.dll
        /DELAYLOAD:dwmapi.dll
        /DELAYLOAD:COMDLG32.dll
        /DELAYLOAD:MFPlat.DLL
        /DELAYLOAD:MFReadWrite.dll
        /DELAYLOAD:MF.dll
        $<$<CONFIG:Release>:/OPT:REF /OPT:ICF /LTCG>
    )
endif()

target_link_libraries(YGShot PRIVATE
    quirc
    delayimp
    advapi32
    user32
    gdi32
    dwmapi
    d2d1
    d3d11
    dxgi
    dwrite
    windowscodecs
    shell32
    comdlg32
    ole32
    oleaut32
    oleacc
    uuid
    shlwapi
    winhttp
    imm32
    uxtheme
    psapi
    mfplat
    mfreadwrite
    mf
    mfuuid
    propsys
    avrt
    winmm
)
