cmake_minimum_required(VERSION 3.20)
project(YGShot VERSION 1.2.0 LANGUAGES C CXX)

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
    src/translate_worker.cpp
    src/scroll_capture.cpp
    src/history.cpp
    src/lang.cpp
    src/settings.cpp
    src/settings_window.cpp
    src/qr_scanner.cpp
    src/presenter.cpp
    res/app.rc
)

target_include_directories(YGShot PRIVATE src)

target_compile_definitions(YGShot PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

if(MSVC)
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
    uuid
    shlwapi
    imm32
    uxtheme
)
