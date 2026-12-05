cmake_minimum_required(VERSION 3.16)

# Supported targets: macOS 10.15 Catalina+ (universal arm64/x86_64) and Windows 10 1903+ (x64).
if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "10.15" CACHE STRING "Minimum macOS version")
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "macOS architectures")
endif()

project(SixtyFPS VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
    # Windows 10 1903 (19H1) is the minimum: Windows.Graphics.Capture CreateForWindow.
    add_compile_definitions(_WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000007 NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    if(MSVC)
        add_compile_options(/utf-8 /MP)
    endif()
endif()

# Work around a broken Command Line Tools install where an incomplete
# /Library/Developer/CommandLineTools/usr/include/c++/v1 shadows the SDK's libc++ headers.
if(APPLE)
    set(_clt_cxx "/Library/Developer/CommandLineTools/usr/include/c++/v1")
    if(EXISTS "${_clt_cxx}" AND NOT EXISTS "${_clt_cxx}/vector")
        execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(EXISTS "${_sdk}/usr/include/c++/v1/vector")
            message(STATUS "Using SDK libc++ headers (incomplete CommandLineTools libc++ detected)")
            add_compile_options("$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-nostdinc++;-isystem;${_sdk}/usr/include/c++/v1>")
        endif()
    endif()
endif()

# ---- ncnn (built from source with Vulkan; see third_party/README.md) ----
if(APPLE)
    set(NCNN_PREFIX "${CMAKE_SOURCE_DIR}/third_party/ncnn-mac" CACHE PATH "ncnn install prefix")
else()
    set(NCNN_PREFIX "${CMAKE_SOURCE_DIR}/third_party/ncnn-win" CACHE PATH "ncnn install prefix")
endif()
find_package(ncnn REQUIRED PATHS "${NCNN_PREFIX}/lib/cmake/ncnn" NO_DEFAULT_PATH)

# ---- RIFE (vendored from nihui/rife-ncnn-vulkan, MIT) ----
set(RIFE_DIR ${CMAKE_SOURCE_DIR}/core/rife)
set(RIFE_SHADER_HEADERS)
foreach(shader
        rife_preproc rife_postproc rife_preproc_tta rife_postproc_tta
        rife_flow_tta_avg rife_v2_flow_tta_avg rife_v4_flow_tta_avg
        rife_flow_tta_temporal_avg rife_v2_flow_tta_temporal_avg rife_v4_flow_tta_temporal_avg
        rife_out_tta_temporal_avg rife_v4_timestep rife_v4_timestep_tta
        warp warp_pack4 warp_pack8)
    set(hdr ${CMAKE_CURRENT_BINARY_DIR}/shaders/${shader}.comp.hex.h)
    add_custom_command(
        OUTPUT ${hdr}
        COMMAND ${CMAKE_COMMAND} -DSHADER_SRC=${RIFE_DIR}/${shader}.comp -DSHADER_COMP_HEADER=${hdr}
                -P ${RIFE_DIR}/generate_shader_comp_header.cmake
        DEPENDS ${RIFE_DIR}/${shader}.comp
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/shaders
        COMMENT "Embedding shader ${shader}.comp"
        VERBATIM)
    list(APPEND RIFE_SHADER_HEADERS ${hdr})
endforeach()
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/shaders)
add_custom_target(rife_shaders DEPENDS ${RIFE_SHADER_HEADERS})

add_library(sixtyfps_core STATIC
    ${RIFE_DIR}/rife.cpp
    ${RIFE_DIR}/warp.cpp
    core/Interpolator.cpp
    core/FlowNet.cpp)
add_dependencies(sixtyfps_core rife_shaders)
target_include_directories(sixtyfps_core
    PUBLIC core
    PRIVATE ${RIFE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/shaders)
target_link_libraries(sixtyfps_core PUBLIC ncnn)

# ---- Benchmark CLI (milestone 1) ----
add_executable(sixtyfps_bench core/Benchmark.cpp)
target_include_directories(sixtyfps_bench PRIVATE ${RIFE_DIR})
target_link_libraries(sixtyfps_bench PRIVATE sixtyfps_core)

# Hybrid motion path check: FlowNet + CPU warp vs full RIFE (see core/FlowTest.cpp).
add_executable(sixtyfps_flowtest core/FlowTest.cpp)
target_include_directories(sixtyfps_flowtest PRIVATE ${RIFE_DIR})
target_link_libraries(sixtyfps_flowtest PRIVATE sixtyfps_core)

# Ship models + Vulkan driver next to the binaries.
set(RUNTIME_DIR $<TARGET_FILE_DIR:sixtyfps_bench>)
add_custom_command(TARGET sixtyfps_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/models ${RUNTIME_DIR}/models)
if(APPLE)
    add_custom_command(TARGET sixtyfps_bench POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy
                ${CMAKE_SOURCE_DIR}/third_party/moltenvk/libMoltenVK.dylib
                ${CMAKE_SOURCE_DIR}/third_party/moltenvk/MoltenVK_icd.json
                ${RUNTIME_DIR})
endif()

# ---- macOS engine: capture -> Core ML motion -> Metal warp/blend overlay ----
if(APPLE)
    enable_language(OBJCXX)
    add_library(sixtyfps_engine STATIC
        platform/mac/EngineMac.mm
        platform/mac/HotkeyMac.mm
        platform/mac/Capture_SCK.mm
        platform/mac/Capture_CGWindow.mm
        platform/mac/FlowEngine.mm)
    target_include_directories(sixtyfps_engine PUBLIC platform PRIVATE core platform/mac)
    target_compile_options(sixtyfps_engine PRIVATE -fobjc-arc)
    target_link_libraries(sixtyfps_engine PUBLIC
        "-framework AppKit" "-framework Metal" "-framework QuartzCore" "-framework CoreVideo"
        "-framework CoreMedia" "-framework CoreML" "-framework CoreGraphics" "-framework ImageIO"
        "-framework Carbon"
        "-weak_framework ScreenCaptureKit") # absent on 10.15-12.2; guarded with @available

    # Command-line front end (testing, benchmarking, frame dumps).
    add_executable(sixtyfps_mac platform/mac/cli_main.mm)
    target_compile_options(sixtyfps_mac PRIVATE -fobjc-arc)
    target_link_libraries(sixtyfps_mac PRIVATE sixtyfps_engine)
    add_custom_command(TARGET sixtyfps_mac POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/models/coreml
                $<TARGET_FILE_DIR:sixtyfps_mac>/models/coreml)
endif()

# ---- Windows engine: WGC capture -> ncnn/Vulkan motion -> D3D11 warp/blend in a DirectComposition overlay ----
if(WIN32)
    add_library(sixtyfps_engine STATIC
        platform/win/EngineWin.cpp
        platform/win/HotkeyWin.cpp)
    target_include_directories(sixtyfps_engine PUBLIC platform PRIVATE core platform/win)
    target_compile_options(sixtyfps_engine PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/permissive- /bigobj>)
    target_link_libraries(sixtyfps_engine PUBLIC sixtyfps_core
        d3d11 dxgi d3dcompiler dcomp dwmapi windowsapp version user32)
endif()

# ---- Desktop app (Qt 5.15: the last Qt that supports macOS 10.15 / Windows 10 1809+) ----
# macOS dev: -DCMAKE_PREFIX_PATH=/opt/homebrew/opt/qt@5  (Homebrew's Qt only runs on the build
# machine's macOS; release builds need a Qt 5.15 built with deployment target 10.15.)
find_package(Qt5 5.15 COMPONENTS Widgets QUIET)
if(Qt5_FOUND)
    set(CMAKE_AUTOMOC ON)
    set(CMAKE_AUTORCC ON)
endif()
if(Qt5_FOUND AND APPLE)
    add_executable(SixtyFPS MACOSX_BUNDLE
        app/main.cpp app/TrayApp.cpp app/TrayApp.h app/WindowPicker.cpp app/WindowPicker.h
        assets/icon/60FPS.icns)
    set_source_files_properties(assets/icon/60FPS.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_link_libraries(SixtyFPS PRIVATE sixtyfps_engine Qt5::Widgets)
    # Homebrew's Qt is single-architecture; release builds with a universal Qt pass "arm64;x86_64".
    set(SIXTYFPS_APP_ARCHS "${CMAKE_HOST_SYSTEM_PROCESSOR}" CACHE STRING "Architectures for the 60FPS.app (must match Qt)")
    set_target_properties(SixtyFPS PROPERTIES OSX_ARCHITECTURES "${SIXTYFPS_APP_ARCHS}")
    set_target_properties(SixtyFPS PROPERTIES
        OUTPUT_NAME "60FPS"
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/app/Info.plist.in
        MACOSX_BUNDLE_GUI_IDENTIFIER app.sixtyfps.SixtyFPS
        MACOSX_BUNDLE_BUNDLE_NAME 60FPS
        MACOSX_BUNDLE_ICON_FILE 60FPS.icns
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
        MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION})
    add_custom_command(TARGET SixtyFPS POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/models/coreml
                $<TARGET_BUNDLE_CONTENT_DIR:SixtyFPS>/Resources/models/coreml
        # Ad-hoc sign with a stable identity (the bundle id) so the Screen Recording permission
        # survives rebuilds; the default ad-hoc identity is the code hash (see tools/package_mac.sh).
        COMMAND codesign --force --sign - "-r=designated => identifier \"app.sixtyfps.SixtyFPS\""
                $<TARGET_BUNDLE_DIR:SixtyFPS>
        VERBATIM)
elseif(Qt5_FOUND AND WIN32)
    add_executable(SixtyFPS WIN32
        app/main.cpp app/TrayApp.cpp app/TrayApp.h app/WindowPicker.cpp app/WindowPicker.h
        app/app.qrc app/app.rc)
    target_link_libraries(SixtyFPS PRIVATE sixtyfps_engine Qt5::Widgets)
    set_target_properties(SixtyFPS PROPERTIES OUTPUT_NAME "60FPS")
    add_custom_command(TARGET SixtyFPS POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/models/rife-v4.6
                $<TARGET_FILE_DIR:SixtyFPS>/models/rife-v4.6)
elseif(NOT Qt5_FOUND)
    message(STATUS "Qt 5.15 not found: skipping the 60FPS desktop app (set CMAKE_PREFIX_PATH to your Qt)")
endif()
