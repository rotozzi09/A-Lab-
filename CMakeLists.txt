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

if(NORD_BUILD_TESTS)
    enable_testing()
    add_executable(WorkestraAudioCheck Source/SmokeTest.cpp)
    target_link_libraries(WorkestraAudioCheck PRIVATE WorkestraNativeAudio)
    add_test(NAME WorkestraAudioCheck COMMAND WorkestraAudioCheck)
endif()
