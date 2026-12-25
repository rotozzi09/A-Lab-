Nord Stage 4 Native Decoders (C++/C, zero JUCE dependency)
==========================================================

Included files:
- Sf2Engine.h / Sf2Engine.cpp         (.sf2 / .sf3 parser & playback bank types, namespace nord)
- NordBankDecoder.h / .cpp            (.npno / .nsmp / .nsmp3 / .nsmp4 decoder)
- StbVorbisImpl.c                     (Ogg Vorbis decoder wrapper for .sf3 via stb_vorbis.c)

CMakeLists.txt setup:
1. Fetch stb via FetchContent:
   FetchContent_Declare(
       stb
       GIT_REPOSITORY https://github.com/nothings/stb.git
       GIT_TAG        master
       GIT_SHALLOW    TRUE
   )
   FetchContent_MakeAvailable(stb)

2. Add the 5 files to target_sources(... PRIVATE ...):
   Source/Sf2Engine.h
   Source/Sf2Engine.cpp
   Source/NordBankDecoder.h
   Source/NordBankDecoder.cpp
   Source/StbVorbisImpl.c

3. Add compile definition & include dir:
   target_compile_definitions(<TARGET> PUBLIC NORD_HAS_STB_VORBIS=1)
   target_include_directories(<TARGET> PRIVATE "${stb_SOURCE_DIR}")

Note:
- These 5 files handle .sf2, .sf3, .npno, .nsmp, .nsmp3, and .nsmp4.
- .sfz parsing is NOT inside these 5 files (in the original project it lives in PluginProcessor.cpp via parseSfzNativeFile), so keep/implement .sfz separately in your processor.
- .wav / .flac / .aiff / .ogg / .mp3 loading is handled via JUCE AudioFormatManager.
