#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nord {

enum class Sf2SectionKind : uint8_t {
    Organ = 0,
    PianoA,
    PianoB,
    SynthA,
    SynthB,
    SynthC
};

struct Sf2SampleHeader {
    std::string name;
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t loopStart = 0;
    uint32_t loopEnd = 0;
    uint32_t sampleRate = 44100;
    uint8_t originalPitch = 60;
    int8_t correction = 0;
    uint16_t sampleLink = 0;
    uint16_t sampleType = 1; // 1=mono, 2=right, 4=left, 8=linked, 0x10=Vorbis(SF3)
};

struct Sf2Zone {
    int keyLo = 0;
    int keyHi = 127;
    int velLo = 0;
    int velHi = 127;
    int sampleId = -1;
    uint32_t sampleRate = 44100;
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t loopStart = 0;
    uint32_t loopEnd = 0;
    int sampleModes = 0; // 0=no loop, 1=continuous, 3=loop while held
    int rootKey = 60;
    int coarseTune = 0;
    int fineTune = 0;
    int chCorrection = 0;
    int scaleTuning = 100;
    float attenuationGain = 1.0f;
    float pan = 0.0f; // -1.0 (L) .. +1.0 (R)
    float filterFcHz = 19900.0f;
    float attackSec = 0.002f;
    float holdSec = 0.0f;
    float decaySec = 0.01f;
    float sustainLevel = 1.0f;
    float releaseSec = 0.08f;
    uint16_t sampleType = 1;
    uint16_t sampleLink = 0;
};

struct Sf2Preset {
    std::string name;
    int bank = 0;
    int preset = 0;
    std::vector<Sf2Zone> zones;
};

class Sf2Bank {
public:
    Sf2Bank() = default;

    static std::shared_ptr<const Sf2Bank> createDecodedBank(
        std::string sourceId,
        std::string bankName,
        std::vector<int16_t> samples,
        std::vector<Sf2Preset> presets);

    static std::shared_ptr<const Sf2Bank> parseFromMemory(
        const std::string& sourceId,
        const void* rawData,
        size_t sizeBytes,
        std::string* outError = nullptr);

    const std::string& getSourceId() const noexcept { return sourceId_; }
    const std::string& getBankName() const noexcept { return bankName_; }
    const std::vector<int16_t>& getSamples() const noexcept { return samples_; }
    const std::vector<Sf2SampleHeader>& getSampleHeaders() const noexcept { return sampleHeaders_; }
    const std::vector<Sf2Preset>& getPresets() const noexcept { return presets_; }
    bool has24BitExtension() const noexcept { return hasSm24_; }
    bool empty() const noexcept { return samples_.empty() || presets_.empty(); }

    const Sf2Preset* findPreset(int bank, int preset) const;

private:
    std::string sourceId_;
    std::string bankName_;
    std::vector<int16_t> samples_;
    std::vector<uint8_t> samples24Lsb_; // optional sm24 LSB bytes for 24-bit SF2
    bool hasSm24_ = false;
    std::vector<Sf2SampleHeader> sampleHeaders_;
    std::vector<Sf2Preset> presets_;
};

struct Sf2Voice {
    bool active = false;
    bool held = false;
    bool releasing = false;
    int midiNote = 0;
    Sf2SectionKind section = Sf2SectionKind::PianoA;
    std::shared_ptr<const Sf2Bank> bank;
    Sf2Zone zone;
    double position = 0.0;
    double stepBase = 44100.0;
    float velocityGain = 1.0f;
    int envStage = 0; // 0=idle, 1=attack, 2=hold, 3=decay, 4=sustain, 5=release
    float envLevel = 0.0f;
    float holdElapsedSec = 0.0f;
    float filterZ = 0.0f;
};

class Sf2VoicePool {
public:
    static constexpr size_t kMaxVoices = 128;

    Sf2VoicePool() = default;

    void reset();

    void triggerNote(Sf2SectionKind section,
                     const std::shared_ptr<const Sf2Bank>& bank,
                     int bankNum,
                     int presetNum,
                     int midiNote,
                     float velocity);

    void releaseNote(int midiNote, bool sustainDown);
    void releaseNote(Sf2SectionKind section, int midiNote, bool sustainDown);
    void releaseSustained();
    void releaseSustained(Sf2SectionKind section);
    void stopSection(Sf2SectionKind section);

    void render(float* organOutL,
                float* organOutR,
                float* pianoOutL,
                float* pianoOutR,
                float* synthOutL,
                float* synthOutR,
                int numSamples,
                double hostSampleRate,
                float pitchBendRatio,
                float organLevel,
                float pianoLevelA,
                float pianoLevelB,
                float pianoBright,
                bool pianoSoftRelease,
                float synthLevelA,
                float synthLevelB,
                float synthLevelC,
                float synthCutoff,
                float synthAttack,
                float synthRelease);

private:
    Sf2Voice* allocateVoice();
    std::array<Sf2Voice, kMaxVoices> voices_{};
};

} // namespace nord
