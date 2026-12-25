#pragma once

#include "Sf2Engine.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nord {

struct DecodedAudioFile {
    uint32_t sampleRate = 44100;
    uint32_t numChannels = 1;
    std::vector<float> left;
    std::vector<float> right; // empty if mono
};

// Callback injected by the host (JUCE AudioFormatManager, CoreAudio ExtAudioFile, etc.)
using AudioFileDecodeFn = std::function<bool(const std::string& filePath,
                                             DecodedAudioFile& outAudio,
                                             std::string& outError)>;

struct SfzRegion {
    std::string samplePath;
    int keyLo = 0;
    int keyHi = 127;
    int velLo = 0;
    int velHi = 127;
    int rootKey = 60;
    int transpose = 0;
    int tuneCents = 0;
    float pan = 0.0f;       // -1..+1
    float volumeDb = 0.0f;
    int loopMode = 0;       // 0=no_loop, 1=loop_continuous, 3=loop_sustain
    int64_t loopStart = -1;
    int64_t loopEnd = -1;
    float attackSec = 0.002f;
    float holdSec = 0.0f;
    float decaySec = 0.01f;
    float sustainLevel = 1.0f;
    float releaseSec = 0.08f;
    int64_t offset = 0;
    int64_t end = -1;
};

class SfzParser {
public:
    static std::shared_ptr<const Sf2Bank> parseFromFile(
        const std::string& sfzPath,
        const AudioFileDecodeFn& audioDecoder,
        std::string* outError = nullptr);

    static std::shared_ptr<const Sf2Bank> parseFromText(
        const std::string& sourceId,
        const std::string& baseDirectory,
        const std::string& sfzText,
        const AudioFileDecodeFn& audioDecoder,
        std::string* outError = nullptr);

    static bool parseNoteNumber(const std::string& token, int& outMidi);
};

} // namespace nord
