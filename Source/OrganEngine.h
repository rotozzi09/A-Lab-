#pragma once

#include <array>
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <string>
#include <cstring>

namespace nord {

inline float fastTanh(float x) noexcept {
    if (x <= -3.0f) return -1.0f;
    if (x >= 3.0f) return 1.0f;
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

inline double midiToHz(int note, double centsOffset = 0.0) noexcept {
    return 440.0 * std::pow(2.0, ((static_cast<double>(note) - 69.0) + centsOffset / 100.0) / 12.0);
}

class SineTable {
public:
    static constexpr size_t kSize = 2048;
    SineTable() noexcept {
        constexpr double kTwoPi = 6.28318530717958647692;
        for (size_t i = 0; i <= kSize; ++i) {
            table_[i] = static_cast<float>(std::sin(kTwoPi * static_cast<double>(i) / static_cast<double>(kSize)));
        }
    }

    inline float lookup(double phase01) const noexcept {
        double p = phase01 - std::floor(phase01);
        double idxF = p * static_cast<double>(kSize);
        size_t idx0 = static_cast<size_t>(idxF) & (kSize - 1);
        float frac = static_cast<float>(idxF - static_cast<double>(idx0));
        return table_[idx0] * (1.0f - frac) + table_[idx0 + 1] * frac;
    }

private:
    std::array<float, kSize + 1> table_{};
};

enum class OrganModel : uint8_t {
    B3 = 0,
    Vox = 1,
    Farf = 2,
    Pipe1 = 3,
    Pipe2 = 4,
    Bass = 5
};

struct OrganVoice {
    bool active = false;
    bool releasing = false;
    int manual = 0;
    int note = 60;
    float env = 0.0f;
    std::array<double, 9> phases{};
    std::array<double, 9> freqs{};
    std::array<float, 9> gains{};

    bool percActive = false;
    double percPhase = 0.0;
    double percFreq = 0.0;
    float percEnv = 0.0f;
    float clickEnv = 0.0f;
};

class OrganEngine {
public:
    OrganEngine() noexcept {
        bars[0] = {{8, 8, 8, 0, 0, 0, 0, 0, 0}};
        bars[1] = {{8, 3, 8, 0, 0, 0, 0, 0, 0}};
        recomputeAllGains(false);
    }

    void setBar(int manual, int index, int level) noexcept {
        if (index < 0 || index >= 9) return;
        const int m = (manual != 0) ? 1 : 0;
        bars[m][index] = std::max(0, std::min(8, level));
        recomputeAllGains(studioMode_);
    }

    void setModel(int manual, const std::string& model) noexcept {
        const int m = (manual != 0) ? 1 : 0;
        OrganModel next = OrganModel::B3;
        if (model == "vox") next = OrganModel::Vox;
        else if (model == "farf") next = OrganModel::Farf;
        else if (model == "pipe1") next = OrganModel::Pipe1;
        else if (model == "pipe2") next = OrganModel::Pipe2;
        else if (model == "bass") next = OrganModel::Bass;
        models[m] = next;
        recomputeAllGains(studioMode_);
    }

    void setPerc(bool on, bool third, bool fast) noexcept {
        percOn = on;
        percThird = third;
        percFast = fast;
        recomputeAllGains(studioMode_);
    }

    void setVibMode(int mode) noexcept { vibMode = std::max(0, std::min(6, mode)); }
    void setDrive(float val) noexcept { drive = std::clamp(val, 0.0f, 1.0f); }
    void setRotaryMode(int mode) noexcept { rotaryMode = std::max(0, std::min(2, mode)); }
    void setStudioMode(bool s) noexcept {
        studioMode_ = s;
        recomputeAllGains(s);
    }

    void noteOn(int manual, int note) noexcept {
        manual = (manual != 0) ? 1 : 0;
        bool anyHeld = false;
        const int maxVoices = studioMode_ ? 32 : 24;
        OrganVoice* freeSlot = nullptr;
        OrganVoice* releasingSlot = nullptr;

        for (int idx = 0; idx < maxVoices; ++idx) {
            auto& v = voices_[idx];
            if (v.active) {
                if (!v.releasing) {
                    anyHeld = true;
                    if (v.manual == manual && v.note == note) return; // already held
                } else {
                    if (!releasingSlot) releasingSlot = &v;
                    if (v.manual == manual && v.note == note) {
                        freeSlot = &v;
                        break;
                    }
                }
            } else if (!freeSlot) {
                freeSlot = &v;
            }
        }
        OrganVoice* slot = freeSlot ? freeSlot : (releasingSlot ? releasingSlot : &voices_[0]);

        slot->active = true;
        slot->releasing = false;
        slot->manual = manual;
        slot->note = note;
        slot->env = 0.0f;
        slot->clickEnv = (models[manual] == OrganModel::B3) ? 0.32f : 0.0f;

        const double baseHz = midiToHz(note);
        const int w8 = note - 36 + 13;
        for (int i = 0; i < 9; ++i) {
            int w = w8 + kWheelOffset[i];
            double mult = kHarmRatio[i];
            while (w < 1) { w += 12; mult *= 2.0; }
            while (w > 91) { w -= 12; mult *= 0.5; }
            slot->freqs[i] = baseHz * mult;
            slot->phases[i] = static_cast<double>(i) * 0.11;
        }
        recomputeGainsForVoice(*slot, studioMode_);

        if (percOn && !anyHeld) {
            slot->percActive = true;
            slot->percFreq = baseHz * (percThird ? 3.0 : 2.0);
            slot->percPhase = 0.0;
            slot->percEnv = 0.85f;
        } else {
            slot->percActive = false;
        }
    }

    void noteOff(int manual, int note) noexcept {
        manual = (manual != 0) ? 1 : 0;
        for (auto& v : voices_) {
            if (v.active && v.manual == manual && v.note == note) {
                v.releasing = true;
            }
        }
    }

    void allOff() noexcept {
        for (auto& v : voices_) {
            if (v.active) v.releasing = true;
        }
    }

    void renderSplit(float* organOutL, float* organOutR,
                     float* rotaryOutL, float* rotaryOutR,
                     int frames, double sampleRate, float sectionGain, bool splitRotary) noexcept {
        if (sectionGain <= 0.0001f || frames <= 0) return;
        bool anyVoice = false;
        for (const auto& v : voices_) {
            if (v.active) { anyVoice = true; break; }
        }
        if (!anyVoice) return;

        const float sr = static_cast<float>(std::max(8000.0, sampleRate));
        constexpr float kTwoPi = 6.28318530717958647692f;
        const float atkStep = 1.0f / std::max(1.0f, 0.004f * sr);
        const float relCoeff = std::exp(-1.0f / std::max(1.0f, 0.006f * sr));
        const float clickDecay = std::exp(-1.0f / std::max(1.0f, 0.002f * sr));
        const float percDecay = std::exp(-1.0f / std::max(1.0f, (percFast ? 0.08f : 0.28f) * sr));
        const float percDropGain = (percOn && models[0] == OrganModel::B3) ? 0.707f : 1.0f;
        const float driveGain = 1.25f + drive * 6.5f;
        const float driveNorm = 1.0f / std::max(0.5f, fastTanh(driveGain));

        const float targetHorn = rotaryMode == 2 ? 6.75f : 0.83f;
        const float targetDrum = rotaryMode == 2 ? 5.90f : 0.67f;
        const float hornRamp = 1.0f / std::max(1.0f, (rotaryMode == 2 ? 0.45f : 0.75f) * sr);
        const float drumRamp = 1.0f / std::max(1.0f, (rotaryMode == 2 ? 1.50f : 1.80f) * sr);
        const float xoAlpha = 1.0f - std::exp(-kTwoPi * 800.0f / sr);

        constexpr int kChunk = 256;
        float dryBuf[kChunk];
        const double invSR = 1.0 / static_cast<double>(sr);

        int offset = 0;
        while (offset < frames) {
            const int nFrames = std::min(kChunk, frames - offset);
            std::memset(dryBuf, 0, sizeof(float) * static_cast<size_t>(nFrames));

            for (auto& v : voices_) {
                if (!v.active) continue;

                const OrganModel m = models[v.manual];
                const float mGain = manualGains[v.manual] * 0.14f;
                const double percInc = v.percFreq * invSR;
                double barIncs[9];
                for (int i = 0; i < 9; ++i) barIncs[i] = v.freqs[i] * invSR;

                for (int s = 0; s < nFrames; ++s) {
                    if (!v.releasing) {
                        v.env = std::min(1.0f, v.env + atkStep);
                    } else {
                        v.env *= relCoeff;
                        if (v.env < 1e-4f) {
                            v.active = false;
                            break;
                        }
                    }

                    float tone = 0.0f;
                    for (int i = 0; i < 9; ++i) {
                        const float g = v.gains[i];
                        if (g <= 1e-4f) continue;
                        double ph = v.phases[i] + barIncs[i];
                        if (ph >= 1.0) ph -= std::floor(ph);
                        v.phases[i] = ph;

                        float oscOut = sineTable_.lookup(ph);
                        if (m == OrganModel::Vox) {
                            oscOut = fastTanh(oscOut * 2.4f) * 0.75f;
                        } else if (m == OrganModel::Farf) {
                            double ph2 = ph * 2.0;
                            ph2 -= std::floor(ph2);
                            double ph3 = ph * 3.0;
                            ph3 -= std::floor(ph3);
                            oscOut = (oscOut + 0.45f * sineTable_.lookup(ph2) + 0.25f * sineTable_.lookup(ph3)) * 0.65f;
                        } else if (m == OrganModel::Pipe1) {
                            double ph2 = ph * 2.0;
                            ph2 -= std::floor(ph2);
                            oscOut = (oscOut * 0.82f + 0.18f * sineTable_.lookup(ph2));
                        } else if (m == OrganModel::Pipe2) {
                            double ph3 = ph * 3.0;
                            ph3 -= std::floor(ph3);
                            double ph5 = ph * 5.0;
                            ph5 -= std::floor(ph5);
                            oscOut = (oscOut * 0.68f + 0.22f * sineTable_.lookup(ph3) + 0.10f * sineTable_.lookup(ph5));
                        } else if (m == OrganModel::Bass) {
                            oscOut = fastTanh(oscOut * 1.6f) * 0.88f;
                        }
                        tone += oscOut * g;
                    }

                    float voiceOut = tone * v.env * mGain;
                    if (v.clickEnv > 1e-4f) {
                        voiceOut += nextNoise() * v.clickEnv * 0.18f;
                        v.clickEnv *= clickDecay;
                    }
                    if (v.percActive) {
                        v.percPhase += percInc;
                        if (v.percPhase >= 1.0) v.percPhase -= 1.0;
                        voiceOut += sineTable_.lookup(v.percPhase) * v.percEnv * 0.22f;
                        v.percEnv *= percDecay;
                        if (v.percEnv < 1e-4f) v.percActive = false;
                    }

                    dryBuf[s] += voiceOut;
                }
            }

            float* orgL = organOutL ? (organOutL + offset) : nullptr;
            float* orgR = organOutR ? (organOutR + offset) : nullptr;
            float* rotL = rotaryOutL ? (rotaryOutL + offset) : nullptr;
            float* rotR = rotaryOutR ? (rotaryOutR + offset) : nullptr;

            for (int s = 0; s < nFrames; ++s) {
                float drySample = dryBuf[s] * percDropGain;
                vibBuf[vibWrite] = drySample;
                if (vibMode > 0) {
                    vibLfoPhase += 6.9 * invSR;
                    if (vibLfoPhase >= 1.0) vibLfoPhase -= 1.0;
                    const double modSamples = (0.0012 + 0.00042 * sineTable_.lookup(vibLfoPhase)) * static_cast<double>(sr);
                    const int dInt = static_cast<int>(modSamples);
                    const float frac = static_cast<float>(modSamples - static_cast<double>(dInt));
                    const int idx0 = (vibWrite - dInt + 1024) & 1023;
                    const int idx1 = (idx0 - 1 + 1024) & 1023;
                    const float delayed = vibBuf[idx0] * (1.0f - frac) + vibBuf[idx1] * frac;
                    drySample = (vibMode == 1) ? delayed : (0.65f * drySample + 0.65f * delayed);
                }
                vibWrite = (vibWrite + 1) & 1023;

                const float preamped = fastTanh((drySample - 0.025f * drySample * drySample) * driveGain) * driveNorm * 0.92f;

                float outSampleL = preamped;
                float outSampleR = preamped;
                if (rotaryMode > 0) {
                    hornFreq += (targetHorn - hornFreq) * hornRamp;
                    drumFreq += (targetDrum - drumFreq) * drumRamp;
                    hornPhase += hornFreq * invSR;
                    if (hornPhase >= 1.0) hornPhase -= 1.0;
                    drumPhase += drumFreq * invSR;
                    if (drumPhase >= 1.0) drumPhase -= 1.0;

                    lpState1 += xoAlpha * (preamped - lpState1);
                    lpState2 += xoAlpha * (lpState1 - lpState2);
                    const float drumSig = lpState2;
                    const float hornSig = preamped - drumSig;

                    const float hSin = sineTable_.lookup(hornPhase);
                    const float dSin = sineTable_.lookup(drumPhase);
                    outSampleL = hornSig * (0.58f + 0.42f * hSin) + drumSig * (0.82f + 0.18f * dSin);
                    outSampleR = hornSig * (0.58f - 0.42f * hSin) + drumSig * (0.82f - 0.18f * dSin);
                }

                if (splitRotary) {
                    if (orgL && orgR) {
                        orgL[s] += preamped * sectionGain;
                        orgR[s] += preamped * sectionGain;
                    }
                    if (rotL && rotR) {
                        rotL[s] += outSampleL * sectionGain;
                        rotR[s] += outSampleR * sectionGain;
                    }
                } else {
                    if (orgL && orgR) {
                        orgL[s] += outSampleL * sectionGain;
                        orgR[s] += outSampleR * sectionGain;
                    }
                }
            }

            offset += nFrames;
        }
    }

private:
    inline float nextNoise() noexcept {
        rng_ = rng_ * 1664525u + 1013904223u;
        return (static_cast<int32_t>(rng_) / 2147483648.0f);
    }

    void recomputeGainsForVoice(OrganVoice& v, bool studioMode) noexcept {
        const auto& b = bars[v.manual];
        const OrganModel m = models[v.manual];
        const float leak = (studioMode && m == OrganModel::B3) ? std::pow(10.0f, -50.0f / 20.0f) : 0.0f;
        for (int i = 0; i < 9; ++i) {
            int lvl = b[i];
            if (m == OrganModel::Bass) {
                if (i == 0 && lvl == 0) lvl = 8;
                if (i == 2 && lvl == 0) lvl = 6;
            }
            if (percOn && m == OrganModel::B3 && i == 8) lvl = 0;
            const float amp = lvl > 0 ? std::pow(10.0f, ((lvl - 8) * 3.0f) / 20.0f) : 0.0f;
            v.gains[i] = amp + leak;
        }
    }

    void recomputeAllGains(bool studioMode) noexcept {
        for (auto& v : voices_) {
            if (v.active) recomputeGainsForVoice(v, studioMode);
        }
    }

    static constexpr int kWheelOffset[9] = {-12, 7, 0, 12, 19, 24, 28, 31, 36};
    static constexpr double kHarmRatio[9] = {0.5, 1.5, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 8.0};

    SineTable sineTable_;
    std::array<std::array<int, 9>, 2> bars{{{8, 8, 8, 0, 0, 0, 0, 0, 0}, {8, 3, 8, 0, 0, 0, 0, 0, 0}}};
    std::array<OrganModel, 2> models{OrganModel::B3, OrganModel::B3};
    std::array<float, 2> manualGains{1.0f, 1.0f};

    bool percOn = false;
    bool percThird = false;
    bool percFast = false;
    int vibMode = 0;
    float drive = 0.3f;
    int rotaryMode = 0;
    bool studioMode_ = false;

    std::array<OrganVoice, 32> voices_{};
    uint32_t rng_ = 0x12345678u;

    double vibLfoPhase = 0.0;
    std::array<float, 1024> vibBuf{};
    int vibWrite = 0;

    double hornPhase = 0.0;
    double drumPhase = 0.0;
    float hornFreq = 0.83f;
    float drumFreq = 0.67f;

    float lpState1 = 0.0f;
    float lpState2 = 0.0f;
};

} // namespace nord
