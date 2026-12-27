#include "CrossPlatformHost.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nord {

namespace {
size_t slotIdx(Sf2SectionKind s) noexcept {
    const size_t i = static_cast<size_t>(s);
    return (i < CrossPlatformHost::kNumSlots) ? i : 0;
}
} // namespace

CrossPlatformHost::CrossPlatformHost(double sampleRate, size_t maxScratchFrames)
    : maxScratchFrames_(std::max<size_t>(256, maxScratchFrames)) {
    sampleRate_.store(sampleRate > 8000.0 ? sampleRate : 48000.0, std::memory_order_relaxed);
    scratchOrganL_.assign(maxScratchFrames_, 0.0f);
    scratchOrganR_.assign(maxScratchFrames_, 0.0f);
    scratchPianoAL_.assign(maxScratchFrames_, 0.0f);
    scratchPianoAR_.assign(maxScratchFrames_, 0.0f);
    scratchPianoBL_.assign(maxScratchFrames_, 0.0f);
    scratchPianoBR_.assign(maxScratchFrames_, 0.0f);
    scratchSynthAL_.assign(maxScratchFrames_, 0.0f);
    scratchSynthAR_.assign(maxScratchFrames_, 0.0f);
    scratchSynthBL_.assign(maxScratchFrames_, 0.0f);
    scratchSynthBR_.assign(maxScratchFrames_, 0.0f);
    scratchSynthCL_.assign(maxScratchFrames_, 0.0f);
    scratchSynthCR_.assign(maxScratchFrames_, 0.0f);
    scratchStringsBL_.assign(maxScratchFrames_, 0.0f);
    scratchStringsBR_.assign(maxScratchFrames_, 0.0f);
    scratchModL_.assign(maxScratchFrames_, 0.0f);
    scratchModR_.assign(maxScratchFrames_, 0.0f);

    fx_.prepare(sampleRate_.load(std::memory_order_relaxed));
    pool_.setMaxActiveVoices(80);
#if defined(NORD_HAS_JUCE)
    loader_.setAudioFileDecoder(NativeBankLoader::makeJuceAudioFileDecoder());
#endif
}

void CrossPlatformHost::setSampleRate(double sampleRate) {
    if (sampleRate > 8000.0) {
        sampleRate_.store(sampleRate, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        fx_.prepare(sampleRate);
    }
}

void CrossPlatformHost::setStudioMode(bool studio) {
    studioMode_.store(studio, std::memory_order_relaxed);
    pool_.setMaxActiveVoices(studio ? 128 : 80);
    organ_.setStudioMode(studio);
}

void CrossPlatformHost::setAudioFileDecoder(AudioFileDecodeFn fn) {
    loader_.setAudioFileDecoder(std::move(fn));
}

void CrossPlatformHost::pushMidiCmd(const MidiCmd& cmd) noexcept {
    std::lock_guard<std::mutex> lock(cmdProducerMutex_);
    const uint32_t w = cmdWrite_.load(std::memory_order_relaxed);
    const uint32_t r = cmdRead_.load(std::memory_order_acquire);
    if (static_cast<uint32_t>(w - r) >= kMidiQueueCapacity) {
        return; // drop gracefully if queue temporarily saturated
    }
    cmdRing_[w % kMidiQueueCapacity] = cmd;
    cmdWrite_.store(w + 1, std::memory_order_release);
}

void CrossPlatformHost::drainMidiQueueLocked() noexcept {
    uint32_t r = cmdRead_.load(std::memory_order_relaxed);
    const uint32_t w = cmdWrite_.load(std::memory_order_acquire);
    while (r != w) {
        const MidiCmd& cmd = cmdRing_[r % kMidiQueueCapacity];
        const size_t idx = slotIdx(cmd.section);
        switch (cmd.type) {
            case MidiCmdType::NoteOn: {
                const auto& st = slots_[idx];
                if (st.bank && !st.bank->empty()) {
                    pool_.triggerNote(cmd.section, st.bank, st.bankNum, st.presetNum, cmd.midiNote, cmd.value);
                } else if (cmd.section == Sf2SectionKind::Organ) {
                    organ_.noteOn(0, cmd.midiNote);
                }
                break;
            }
            case MidiCmdType::NoteOff:
                if (cmd.section == Sf2SectionKind::Organ) {
                    organ_.noteOff(0, cmd.midiNote);
                }
                pool_.releaseNote(cmd.section, cmd.midiNote, slots_[idx].sustainDown);
                break;
            case MidiCmdType::Sustain:
                slots_[idx].sustainDown = cmd.flag;
                if (!cmd.flag) {
                    pool_.releaseSustained(cmd.section);
                }
                break;
            case MidiCmdType::AllOffSection:
                slots_[idx].sustainDown = false;
                if (cmd.section == Sf2SectionKind::Organ) {
                    organ_.allOff();
                }
                pool_.stopSection(cmd.section);
                break;
            case MidiCmdType::AllOffAll:
                for (auto& s : slots_) s.sustainDown = false;
                organ_.allOff();
                pool_.reset();
                break;
        }
        ++r;
    }
    cmdRead_.store(r, std::memory_order_release);
}

void CrossPlatformHost::applyLoadedBank(Sf2SectionKind section,
                                        const NativeLoadResult& res,
                                        int bank,
                                        int preset) {
    if (res.status != NativeLoadStatus::Loaded || !res.bank) return;

    int chosenBank = bank;
    int chosenPreset = preset;
    if (!res.bank->findPreset(chosenBank, chosenPreset) && !res.presets.empty()) {
        chosenBank = res.presets.front().bank;
        chosenPreset = res.presets.front().preset;
    }

    const size_t idx = slotIdx(section);
    std::shared_ptr<const Sf2Bank> oldBank;
    std::array<std::shared_ptr<const Sf2Bank>, Sf2VoicePool::kRetiredCapacity> freed{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        drainMidiQueueLocked();
        pool_.releaseSection(section);
        oldBank = std::move(slots_[idx].bank);
        slots_[idx].bank = res.bank;
        slots_[idx].bankNum = chosenBank;
        slots_[idx].presetNum = chosenPreset;
        pool_.reclaimRetiredBanks(freed);
    }
}

NativeLoadResult CrossPlatformHost::loadBankSync(Sf2SectionKind section,
                                                 const std::string& path,
                                                 int bank,
                                                 int preset) {
    NativeLoadResult res = loader_.loadFromPath(path);
    if (res.status == NativeLoadStatus::Loaded && res.bank) {
        applyLoadedBank(section, res, bank, preset);
    }
    return res;
}

void CrossPlatformHost::loadBankAsync(Sf2SectionKind section,
                                      const std::string& path,
                                      int bank,
                                      int preset,
                                      NativeLoadCallback callback) {
    loader_.loadAsync(path, [this, section, bank, preset, cb = std::move(callback)](const NativeLoadResult& res) {
        if (res.status == NativeLoadStatus::Loaded && res.bank) {
            applyLoadedBank(section, res, bank, preset);
        }
        if (cb) cb(res);
    });
}

void CrossPlatformHost::unloadSlot(Sf2SectionKind section) {
    const size_t idx = slotIdx(section);
    std::shared_ptr<const Sf2Bank> oldBank;
    std::array<std::shared_ptr<const Sf2Bank>, Sf2VoicePool::kRetiredCapacity> freed{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        drainMidiQueueLocked();
        pool_.releaseSection(section);
        oldBank = std::move(slots_[idx].bank);
        slots_[idx].bankNum = 0;
        slots_[idx].presetNum = 0;
        slots_[idx].sustainDown = false;
        pool_.reclaimRetiredBanks(freed);
    }
}

bool CrossPlatformHost::hasSlot(Sf2SectionKind section) const {
    const size_t idx = slotIdx(section);
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_[idx].bank != nullptr && !slots_[idx].bank->empty();
}

void CrossPlatformHost::selectPreset(Sf2SectionKind section, int bank, int preset) {
    const size_t idx = slotIdx(section);
    std::lock_guard<std::mutex> lock(mutex_);
    slots_[idx].bankNum = bank;
    slots_[idx].presetNum = preset;
}

std::vector<NativePresetInfo> CrossPlatformHost::getPresets(Sf2SectionKind section) const {
    const size_t idx = slotIdx(section);
    std::shared_ptr<const Sf2Bank> bank;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bank = slots_[idx].bank;
    }
    std::vector<NativePresetInfo> out;
    if (!bank) return out;
    const auto& presets = bank->getPresets();
    out.reserve(presets.size());
    for (const auto& p : presets) {
        out.push_back({p.bank, p.preset, p.name});
    }
    return out;
}

void CrossPlatformHost::setSectionGain(Sf2SectionKind section, float gain) {
    const size_t idx = slotIdx(section);
    std::lock_guard<std::mutex> lock(mutex_);
    slots_[idx].gain = std::clamp(gain, 0.0f, 2.0f);
}

void CrossPlatformHost::setPitchBendSemitones(Sf2SectionKind section, float semitones) {
    const size_t idx = slotIdx(section);
    std::lock_guard<std::mutex> lock(mutex_);
    slots_[idx].bendSemis = std::clamp(semitones, -24.0f, 24.0f);
}

void CrossPlatformHost::setModWheel(Sf2SectionKind section, float value) {
    const size_t idx = slotIdx(section);
    std::lock_guard<std::mutex> lock(mutex_);
    slots_[idx].modWheel = std::clamp(value, 0.0f, 1.0f);
}

void CrossPlatformHost::setPianoParams(float bright, bool softRelease) {
    std::lock_guard<std::mutex> lock(mutex_);
    pianoBright_ = std::clamp(bright, 0.0f, 1.0f);
    pianoSoftRelease_ = softRelease;
}

void CrossPlatformHost::setSynthParams(float cutoff, float attackSec, float releaseSec) {
    std::lock_guard<std::mutex> lock(mutex_);
    synthCutoff_ = std::clamp(cutoff, 0.02f, 1.0f);
    synthAttack_ = std::clamp(attackSec, 0.001f, 2.0f);
    synthRelease_ = std::clamp(releaseSec, 0.01f, 4.0f);
}

void CrossPlatformHost::setFxParam(const std::string& param, float value, const std::string& strValue, const std::string& section, const std::string& layer) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (param == "master") {
        fx_.setMaster(value * value * 1.75f);
    } else if (param == "bass") {
        fx_.setBass(value);
    } else if (param == "mid") {
        fx_.setMid(value);
    } else if (param == "treble") {
        fx_.setTreble(value);
    } else if (param == "comp") {
        fx_.setComp(value);
    } else if (param == "chorus") {
        fx_.setChorus(value);
    } else if (param == "delay") {
        fx_.setDelay(value);
    } else if (param == "delayTime") {
        fx_.setDelayTime(value);
    } else if (param == "delayFeedback") {
        fx_.setDelayFeedback(value);
    } else if (param == "delayMode") {
        fx_.setDelayMode(strValue);
    } else if (param == "reverb") {
        fx_.setReverb(value);
    } else if (param == "reverbSize") {
        fx_.setReverbSize(value);
    } else if (param == "reverbTone") {
        fx_.setReverbTone(value);
    } else if (param == "reverbType") {
        fx_.setReverbType(strValue);
    } else if (param == "mod1Type") {
        fx_.setMod1Type(strValue);
    } else if (param == "mod1Rate") {
        fx_.setMod1Rate(value);
    } else if (param == "mod1Amount") {
        fx_.setMod1Amount(value);
    } else if (param == "modSend") {
        fx_.setModSend(MasterFxChain::sectionFromName(section), value);
    } else if (param == "ampType") {
        fx_.setAmpType(MasterFxChain::sectionFromName(section), strValue);
    } else if (param == "ampDrive") {
        fx_.setAmpDrive(MasterFxChain::sectionFromName(section), value);
    } else if (param == "stringsCutoff") {
        fx_.setStringsCutoff(layer == "B" ? 1 : 0, value);
    } else if (param == "synthCutoff") {
        synthCutoff_ = std::clamp(value, 0.02f, 1.0f);
    } else if (param == "timbre") {
        fx_.setPianoTimbre(static_cast<int>(std::llround(value)));
    }
}

void CrossPlatformHost::setOrganBar(int manual, int index, int level) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setBar(manual, index, level);
}

void CrossPlatformHost::setOrganModel(int manual, const std::string& model) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setModel(manual, model);
}

void CrossPlatformHost::setOrganPerc(bool on, bool third, bool fast) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setPerc(on, third, fast);
}

void CrossPlatformHost::setOrganVib(int mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setVibMode(mode);
}

void CrossPlatformHost::setOrganRotary(int mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setRotaryMode(mode);
}

void CrossPlatformHost::setOrganDrive(float drive) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.setDrive(drive);
}

void CrossPlatformHost::organNoteOn(int manual, int midiNote) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.noteOn(manual, midiNote);
}

void CrossPlatformHost::organNoteOff(int manual, int midiNote) {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.noteOff(manual, midiNote);
}

void CrossPlatformHost::organAllOff() {
    std::lock_guard<std::mutex> lock(mutex_);
    organ_.allOff();
}

void CrossPlatformHost::noteOn(Sf2SectionKind section, int midiNote, float velocity) {
    MidiCmd cmd;
    cmd.type = MidiCmdType::NoteOn;
    cmd.section = section;
    cmd.midiNote = midiNote;
    cmd.value = std::clamp(velocity, 0.01f, 1.0f);
    pushMidiCmd(cmd);
}

void CrossPlatformHost::noteOff(Sf2SectionKind section, int midiNote) {
    MidiCmd cmd;
    cmd.type = MidiCmdType::NoteOff;
    cmd.section = section;
    cmd.midiNote = midiNote;
    pushMidiCmd(cmd);
}

void CrossPlatformHost::setSustain(Sf2SectionKind section, bool down) {
    MidiCmd cmd;
    cmd.type = MidiCmdType::Sustain;
    cmd.section = section;
    cmd.flag = down;
    pushMidiCmd(cmd);
}

void CrossPlatformHost::allNotesOff(Sf2SectionKind section) {
    MidiCmd cmd;
    cmd.type = MidiCmdType::AllOffSection;
    cmd.section = section;
    pushMidiCmd(cmd);
}

void CrossPlatformHost::allNotesOff() {
    MidiCmd cmd;
    cmd.type = MidiCmdType::AllOffAll;
    pushMidiCmd(cmd);
}

void CrossPlatformHost::reclaimRetiredBanks() {
    if (!pool_.hasRetiredBanks()) return;
    std::array<std::shared_ptr<const Sf2Bank>, Sf2VoicePool::kRetiredCapacity> freed{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool_.reclaimRetiredBanks(freed);
    }
}

Sf2RenderParams CrossPlatformHost::buildParamsLocked(double sampleRate) const noexcept {
    Sf2RenderParams params;
    params.hostSampleRate = (sampleRate > 8000.0) ? sampleRate : sampleRate_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kNumSlots; ++i) {
        params.sectionGains[i] = slots_[i].gain;
        const float semis = slots_[i].bendSemis;
        params.pitchBendRatios[i] = (semis == 0.0f) ? 1.0f : std::pow(2.0f, semis / 12.0f);
        params.modWheels[i] = slots_[i].modWheel;
    }
    params.pianoBright = pianoBright_;
    params.pianoSoftRelease = pianoSoftRelease_;
    params.synthCutoff = synthCutoff_;
    params.synthAttack = synthAttack_;
    params.synthRelease = synthRelease_;
    params.maxActiveVoices = studioMode_.load(std::memory_order_relaxed) ? 128 : 80;
    params.useHermiteInterpolation = studioMode_.load(std::memory_order_relaxed);
    return params;
}

void CrossPlatformHost::renderSplit(const Sf2RenderBuses& buses, int numFrames, double sampleRate) {
    if (numFrames <= 0) return;
    ScopedFlushDenormals ftzGuard;

    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return;

    drainMidiQueueLocked();
    const Sf2RenderParams params = buildParamsLocked(sampleRate);
    pool_.renderSplit(buses, params, numFrames);
}

void CrossPlatformHost::renderStereo(float* outL, float* outR, int numFrames, double sampleRate) {
    if (numFrames <= 0 || !outL || !outR) return;
    ScopedFlushDenormals ftzGuard;

    const size_t total = static_cast<size_t>(numFrames);
    std::memset(outL, 0, sizeof(float) * total);
    std::memset(outR, 0, sizeof(float) * total);

    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return;

    drainMidiQueueLocked();
    const Sf2RenderParams params = buildParamsLocked(sampleRate);
    int offset = 0;
    while (offset < numFrames) {
        const int chunk = std::min(numFrames - offset, static_cast<int>(maxScratchFrames_));
        const size_t bytes = sizeof(float) * static_cast<size_t>(chunk);
        std::memset(scratchOrganL_.data(), 0, bytes);
        std::memset(scratchOrganR_.data(), 0, bytes);
        std::memset(scratchPianoAL_.data(), 0, bytes);
        std::memset(scratchPianoAR_.data(), 0, bytes);
        std::memset(scratchPianoBL_.data(), 0, bytes);
        std::memset(scratchPianoBR_.data(), 0, bytes);
        std::memset(scratchSynthAL_.data(), 0, bytes);
        std::memset(scratchSynthAR_.data(), 0, bytes);
        std::memset(scratchSynthBL_.data(), 0, bytes);
        std::memset(scratchSynthBR_.data(), 0, bytes);
        std::memset(scratchSynthCL_.data(), 0, bytes);
        std::memset(scratchSynthCR_.data(), 0, bytes);
        std::memset(scratchStringsBL_.data(), 0, bytes);
        std::memset(scratchStringsBR_.data(), 0, bytes);
        std::memset(scratchModL_.data(), 0, bytes);
        std::memset(scratchModR_.data(), 0, bytes);

        Sf2RenderBuses buses;
        buses.organL = scratchOrganL_.data();
        buses.organR = scratchOrganR_.data();
        buses.pianoAL = scratchPianoAL_.data();
        buses.pianoAR = scratchPianoAR_.data();
        buses.pianoBL = scratchPianoBL_.data();
        buses.pianoBR = scratchPianoBR_.data();
        buses.synthAL = scratchSynthAL_.data();
        buses.synthAR = scratchSynthAR_.data();
        buses.synthBL = scratchSynthBL_.data();
        buses.synthBR = scratchSynthBR_.data();
        buses.synthCL = scratchSynthCL_.data();
        buses.synthCR = scratchSynthCR_.data();
        buses.stringsBL = scratchStringsBL_.data();
        buses.stringsBR = scratchStringsBR_.data();

        pool_.renderSplit(buses, params, chunk);

        const auto& organSlot = slots_[slotIdx(Sf2SectionKind::Organ)];
        if (!organSlot.bank || organSlot.bank->empty()) {
            organ_.renderSplit(buses.organL, buses.organR, nullptr, nullptr, chunk, params.hostSampleRate, organSlot.gain, false);
        }

        // Per-section inline processors (Piano Timbre EQ, Strings Cutoff A/B, Amp/Drive, Mod1 sends)
        fx_.processPianoTimbre(scratchPianoAL_.data(), scratchPianoAR_.data(), chunk);
        fx_.processPianoTimbre(scratchPianoBL_.data(), scratchPianoBR_.data(), chunk);
        fx_.processStringsFilter(0, scratchSynthCL_.data(), scratchSynthCR_.data(), chunk);
        fx_.processStringsFilter(1, scratchStringsBL_.data(), scratchStringsBR_.data(), chunk);

        fx_.processSectionAmp(MasterFxChain::SecOrgan, scratchOrganL_.data(), scratchOrganR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecPiano, scratchPianoAL_.data(), scratchPianoAR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecPiano, scratchPianoBL_.data(), scratchPianoBR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecSynthA, scratchSynthAL_.data(), scratchSynthAR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecSynthB, scratchSynthBL_.data(), scratchSynthBR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecStringsA, scratchSynthCL_.data(), scratchSynthCR_.data(), chunk);
        fx_.processSectionAmp(MasterFxChain::SecStringsB, scratchStringsBL_.data(), scratchStringsBR_.data(), chunk);

        fx_.accumulateModSend(MasterFxChain::SecOrgan, scratchOrganL_.data(), scratchOrganR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecPiano, scratchPianoAL_.data(), scratchPianoAR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecPiano, scratchPianoBL_.data(), scratchPianoBR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecSynthA, scratchSynthAL_.data(), scratchSynthAR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecSynthB, scratchSynthBL_.data(), scratchSynthBR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecStringsA, scratchSynthCL_.data(), scratchSynthCR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);
        fx_.accumulateModSend(MasterFxChain::SecStringsB, scratchStringsBL_.data(), scratchStringsBR_.data(), scratchModL_.data(), scratchModR_.data(), chunk);

        float* dstL = outL + offset;
        float* dstR = outR + offset;
        for (int i = 0; i < chunk; ++i) {
            dstL[i] = scratchOrganL_[i] + scratchPianoAL_[i] + scratchPianoBL_[i] +
                      scratchSynthAL_[i] + scratchSynthBL_[i] + scratchSynthCL_[i] + scratchStringsBL_[i];
            dstR[i] = scratchOrganR_[i] + scratchPianoAR_[i] + scratchPianoBR_[i] +
                      scratchSynthAR_[i] + scratchSynthBR_[i] + scratchSynthCR_[i] + scratchStringsBR_[i];
        }

        // Master FX chain (Mod1 -> Chorus -> Compressor -> 3-Band EQ -> Delay -> Reverb)
        fx_.processMaster(dstL, dstR, scratchModL_.data(), scratchModR_.data(), chunk, false);

        const float masterG = fx_.getMaster();
        for (int i = 0; i < chunk; ++i) {
            dstL[i] = MasterFxChain::softLimit(dstL[i] * masterG);
            dstR[i] = MasterFxChain::softLimit(dstR[i] * masterG);
        }
        offset += chunk;
    }
}

} // namespace nord
