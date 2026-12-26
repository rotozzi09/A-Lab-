cmake_minimum_required(VERSION 3.20)
project(WorkestraNativeAudio VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(APPLE AND NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "Build Universal Binary for Apple Silicon and Intel Macs" FORCE)
endif()

# stb (Ogg Vorbis decoder for SF3 and standalone .ogg fallback)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/stb/stb_vorbis.c")
    set(stb_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/stb")
else()
    include(FetchContent)
    FetchContent_Declare(
        stb
        GIT_REPOSITORY https://github.com/nothings/stb.git
        GIT_TAG        master
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(stb)
endif()

option(NORD_ENABLE_JUCE "Build with JUCE AudioFormatManager integration for WAV/AIFF/FLAC/OGG/MP3" OFF)
option(NORD_ENABLE_AVX2 "Enable AVX2/FMA instructions when compiling for x86_64 hosts" OFF)
option(NORD_BUILD_TESTS "Build standalone C++ host smoke test executable" OFF)
option(NORD_BUILD_WINDOWS_APP "Build native Windows WorkestraPiano.exe desktop application (WebView2 + WASAPI + MIDI)" OFF)
option(NORD_BUILD_PLUGIN_EXAMPLES "Reserved for JUCE plugin/app targets" OFF)

if(NORD_ENABLE_JUCE)
    FetchContent_Declare(
        JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG        8.0.4
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(JUCE)
endif()

add_library(WorkestraNativeAudio STATIC)

target_sources(WorkestraNativeAudio PRIVATE
    Source/Sf2Engine.h
    Source/Sf2Engine.cpp
    Source/NordBankDecoder.h
    Source/NordBankDecoder.cpp
    Source/SfzParser.h
    Source/SfzParser.cpp
    Source/NativeBankLoader.h
    Source/NativeBankLoader.cpp
    Source/CrossPlatformHost.h
    Source/CrossPlatformHost.cpp
    Source/StbVorbisImpl.c
)

target_include_directories(WorkestraNativeAudio
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/Source"
    PRIVATE
        "${stb_SOURCE_DIR}"
)

target_compile_definitions(WorkestraNativeAudio
    PUBLIC
        NORD_HAS_STB_VORBIS=1
)

if(MSVC)
    target_compile_options(WorkestraNativeAudio PRIVATE /W3 /O2 /EHsc /utf-8)
    if(NORD_ENABLE_AVX2)
        target_compile_options(WorkestraNativeAudio PRIVATE /arch:AVX2)
    endif()
    target_compile_definitions(WorkestraNativeAudio PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(WorkestraNativeAudio PRIVATE -O3 -Wall -Wextra)
    if(NORD_ENABLE_AVX2 AND (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"))
        target_compile_options(WorkestraNativeAudio PRIVATE -mavx2 -mfma)
    endif()
endif()

if(NORD_ENABLE_JUCE)
    target_compile_definitions(WorkestraNativeAudio PUBLIC NORD_HAS_JUCE=1)
    target_link_libraries(WorkestraNativeAudio
        PUBLIC
            juce::juce_core
            juce::juce_audio_basics
            juce::juce_audio_formats
    )
endif()

# Cross-platform threads for NativeBankLoader worker thread
find_package(Threads REQUIRED)
target_link_libraries(WorkestraNativeAudio PUBLIC Threads::Threads)

if(APPLE)
    target_link_libraries(WorkestraNativeAudio PUBLIC "-framework AudioToolbox" "-framework CoreAudio" "-framework Foundation")
endif()

if(WIN32 AND NORD_BUILD_WINDOWS_APP)
    set(WV2_DIR "${CMAKE_CURRENT_BINARY_DIR}/webview2")
    if(NOT EXISTS "${WV2_DIR}/build/native/include/WebView2.h")
        file(DOWNLOAD
            "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40"
            "${CMAKE_CURRENT_BINARY_DIR}/webview2.zip"
            TLS_VERIFY ON
        )
        file(MAKE_DIRECTORY "${WV2_DIR}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E tar xf "${CMAKE_CURRENT_BINARY_DIR}/webview2.zip"
            WORKING_DIRECTORY "${WV2_DIR}"
            RESULT_VARIABLE WV2_UNPACK_RES
        )
        if(NOT WV2_UNPACK_RES EQUAL 0)
            message(FATAL_ERROR "Failed to extract Microsoft.Web.WebView2 package")
        endif()
    endif()

    add_executable(WorkestraPiano WIN32
        windows/WorkestraPianoWin.cpp
        windows/WorkestraPiano.rc
    )
    target_include_directories(WorkestraPiano PRIVATE "${WV2_DIR}/build/native/include")
    target_link_libraries(WorkestraPiano PRIVATE
        WorkestraNativeAudio
        "${WV2_DIR}/build/native/x64/WebView2Loader.dll.lib"
        ole32 oleaut32 uuid avrt winmm dwmapi comdlg32 shell32 shlwapi propsys
        mfplat mfreadwrite mfuuid user32 gdi32
    )
    if(MSVC)
        target_compile_options(WorkestraPiano PRIVATE /W3 /O2 /EHsc /utf-8)
        if(NORD_ENABLE_AVX2)
            target_compile_options(WorkestraPiano PRIVATE /arch:AVX2)
        endif()
        target_compile_definitions(WorkestraPiano PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    endif()

    add_custom_command(TARGET WorkestraPiano POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${WV2_DIR}/build/native/x64/WebView2Loader.dll"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebView2Loader.dll"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/index.html"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/index.html"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/manifest.json"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/manifest.json"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/css"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/css"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/js"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/js"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/public/favicon.ico"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/favicon.ico"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/public/apple-touch-icon.png"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/apple-touch-icon.png"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/public/assets"
            "$<TARGET_FILE_DIR:WorkestraPiano>/WebUI/assets"
    )
endif()

if(NORD_BUILD_TESTS)
    enable_testing()
    add_executable(WorkestraAudioCheck Source/SmokeTest.cpp)
    target_link_libraries(WorkestraAudioCheck PRIVATE WorkestraNativeAudio)
    add_test(NAME WorkestraAudioCheck COMMAND WorkestraAudioCheck)
endif()
