cmake_minimum_required(VERSION 3.20)
project(Screenbox.MediaFoundation LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(Screenbox.MediaFoundation SHARED
    pch.h
    mf_api.h
    spatial_audio.h
    spatial_audio.cpp
    mf_player.h
    mf_player.cpp
    mf_api.cpp
)

target_compile_definitions(Screenbox.MediaFoundation PRIVATE
    SCREENBOX_MF_EXPORTS
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

target_compile_options(Screenbox.MediaFoundation PRIVATE
    /W4
    /permissive-
    /await
    /EHsc
    /bigobj
    /utf-8
    /Zc:inline
)

target_include_directories(Screenbox.MediaFoundation PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(Screenbox.MediaFoundation PRIVATE
    mfplat.lib
    mfreadwrite.lib
    mfuuid.lib
    mf.lib
    d3d11.lib
    dxgi.lib
    mmdevapi.lib
    ole32.lib
    oleaut32.lib
    propsys.lib
    windowscodecs.lib
    windowsapp.lib
    uuid.lib
    runtimeobject.lib
)

set_target_properties(Screenbox.MediaFoundation PROPERTIES
    OUTPUT_NAME "Screenbox.MediaFoundation"
    PREFIX ""
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
)
