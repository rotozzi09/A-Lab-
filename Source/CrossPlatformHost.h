#pragma once

#include "NativeBankLoader.h"
#include "Sf2Engine.h"
#include "OrganEngine.h"
#include "MasterFxChain.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nord {

// Cross-platform pure C++17 audio host wrapper (Windows WASAPI/ASIO/JUCE, macOS, Linux).
// Zero Objective-C / CoreAudio dependencies. Uses a lock-free single-consumer MIDI command ring
// so noteOn/noteOff/sustain never contend with the audio thread, and defers bank frees outside audio.
class CrossPlatformHost {
public:
    static constexpr size_t kNumSlots = kNumSf2Sections; // 7 independent slots (Organ, PianoA/B, SynthA/B, SynthC/StringsA, StringsB)
    static constexpr size_t kMidiQueueCapacity = 256;

    explicit CrossPlatformHost(double sampleRate = 48000.0, size_t maxScratchFrames = 4096);
    ~CrossPlatformHost() = default;

    CrossPlatformHost(const CrossPlatformHost&) = delete;
    CrossPlatformHost& operator=(const CrossPlatformHost&) = delete;

    void setSampleRate(double sampleRate);
    double getSampleRate() const noexcept { return sampleRate_.load(std::memory_order_relaxed); }

    void setStudioMode(bool studio);
    bool isStudioMode() const noexcept { return studioMode_.load(std::memory_order_relaxed); }

    void setAudioFileDecoder(AudioFileDecodeFn fn);

    // Loading/unloading (call from non-audio threads; disk decode runs outside mutex_).
    NativeLoadResult loadBankSync(Sf2SectionKind section,
                                  const std::string& path,
                                  int bank = 0,
                                  int preset = 0);

    void loadBankAsync(Sf2SectionKind section,
                       const std::string& path,
                       int bank,
                       int preset,
                       NativeLoadCallback callback);

    void unloadSlot(Sf2SectionKind section);
    bool hasSlot(Sf2SectionKind section) const;
    void selectPreset(Sf2SectionKind section, int bank, int preset);
    std::vector<NativePresetInfo> getPresets(Sf2SectionKind section) const;

    // Per-section mix and expressive controls
    void setSectionGain(Sf2SectionKind section, float gain);
    void setPitchBendSemitones(Sf2SectionKind section, float semitones);
    void setModWheel(Sf2SectionKind section, float value);
    void setPianoParams(float bright, bool softRelease);
    void setSynthParams(float cutoff, float attackSec, float releaseSec);

    // Master & per-section FX controls
    void setFxParam(const std::string& param, float value, const std::string& strValue = "", const std::string& section = "", const std::string& layer = "");

    // Dedicated Tonewheel Organ controls
    void setOrganBar(int manual, int index, int level);
    void setOrganModel(int manual, const std::string& model);
    void setOrganPerc(bool on, bool third, bool fast);
    void setOrganVib(int mode);
    void setOrganRotary(int mode);
    void setOrganDrive(float drive);
    void organNoteOn(int manual, int midiNote);
    void organNoteOff(int manual, int midiNote);
    void organAllOff();

    // MIDI / note events (enqueued via lock-free consumer ring; safe during live play).
    void noteOn(Sf2SectionKind section, int midiNote, float velocity);
    void noteOff(Sf2SectionKind section, int midiNote);
    void setSustain(Sf2SectionKind section, bool down);
    void allNotesOff(Sf2SectionKind section);
    void allNotesOff();

    // Call periodically from UI/worker thread to destroy banks retired by the audio thread.
    void reclaimRetiredBanks();

    // Real-time safe block render (zero allocations, zero frees, FTZ/DAZ enabled).
    // If outL/outR are provided they receive the summed stereo mix of all 7 buses.
    void renderStereo(float* outL, float* outR, int numFrames, double sampleRate = 0.0);

    // Real-time safe independent 7-bus render.
    void renderSplit(const Sf2RenderBuses& buses, int numFrames, double sampleRate = 0.0);

private:
    enum class MidiCmdType : uint8_t {
        NoteOn = 0,
        NoteOff,
        Sustain,
        AllOffSection,
        AllOffAll
    };

    struct MidiCmd {
        MidiCmdType type = MidiCmdType::NoteOff;
        Sf2SectionKind section = Sf2SectionKind::PianoA;
        int midiNote = 0;
        float value = 0.0f;
        bool flag = false;
    };

    struct SlotState {
        std::shared_ptr<const Sf2Bank> bank;
        int bankNum = 0;
        int presetNum = 0;
        bool sustainDown = false;
        float gain = 0.896f; // matches 0.8 * 0.8 * 1.4 default fader level
        float bendSemis = 0.0f;
        float modWheel = 0.0f;
    };

    void pushMidiCmd(const MidiCmd& cmd) noexcept;
    void drainMidiQueueLocked() noexcept;
    void applyLoadedBank(Sf2SectionKind section, const NativeLoadResult& res, int bank, int preset);
    Sf2RenderParams buildParamsLocked(double sampleRate) const noexcept;

    mutable std::mutex mutex_;
    std::mutex cmdProducerMutex_; // producer-only; audio thread never touches this mutex
    std::array<MidiCmd, kMidiQueueCapacity> cmdRing_{};
    std::atomic<uint32_t> cmdWrite_{0};
    std::atomic<uint32_t> cmdRead_{0};

    NativeBankLoader loader_;
    Sf2VoicePool pool_;
    OrganEngine organ_;
    MasterFxChain fx_;
    std::array<SlotState, kNumSlots> slots_{};

    std::atomic<double> sampleRate_{48000.0};
    std::atomic<bool> studioMode_{false};
    float pianoBright_ = 0.5f;
    bool pianoSoftRelease_ = false;
    float synthCutoff_ = 1.0f;
    float synthAttack_ = 0.002f;
    float synthRelease_ = 0.14f;

    size_t maxScratchFrames_ = 4096;
    std::vector<float> scratchOrganL_, scratchOrganR_;
    std::vector<float> scratchPianoAL_, scratchPianoAR_;
    std::vector<float> scratchPianoBL_, scratchPianoBR_;
    std::vector<float> scratchSynthAL_, scratchSynthAR_;
    std::vector<float> scratchSynthBL_, scratchSynthBR_;
    std::vector<float> scratchSynthCL_, scratchSynthCR_;
    std::vector<float> scratchStringsBL_, scratchStringsBR_;
    std::vector<float> scratchModL_, scratchModR_;
};

} // namespace nord
