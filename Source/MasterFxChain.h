#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace nord {

// Pure C++17 real-time-safe effects chain shared by macOS (CoreAudio) and Windows (WASAPI/ASIO).
// Zero heap allocations inside process*() methods; zero platform dependencies.
class MasterFxChain {
public:
    enum class ModType : uint8_t { Tremolo = 0, Pan, Chorus, Flanger, Phaser };
    enum class AmpType : uint8_t { Off = 0, Clean, Crunch, Tube };
    enum class DelayMode : uint8_t { Mono = 0, PingPong, Tape };
    enum class ReverbType : uint8_t { Room = 0, Stage, Hall, Plate, Spring };

    enum SectionIdx : size_t {
        SecOrgan = 0,
        SecPiano = 1,
        SecSynthA = 2,
        SecSynthB = 3,
        SecStringsA = 4,
        SecStringsB = 5,
        kNumFxSections = 6
    };

    explicit MasterFxChain(double sampleRate = 48000.0) {
        prepare(sampleRate);
    }

    void prepare(double sampleRate) {
        sr_ = std::max(8000.0, sampleRate);
        const size_t delayLen = static_cast<size_t>(sr_ * 2.2) + 8;
        delayBufL_.assign(delayLen, 0.0f);
        delayBufR_.assign(delayLen, 0.0f);
        delayWrite_ = 0;

        const size_t modLen = static_cast<size_t>(sr_ * 0.08) + 8;
        modBufL_.assign(modLen, 0.0f);
        modBufR_.assign(modLen, 0.0f);
        modWrite_ = 0;

        const size_t chLen = static_cast<size_t>(sr_ * 0.06) + 8;
        chorusBufL_.assign(chLen, 0.0f);
        chorusBufR_.assign(chLen, 0.0f);
        chorusWrite_ = 0;

        // Schroeder/Freeverb-style comb & allpass lengths scaled by sample rate
        constexpr int kBaseCombL[4] = {1116, 1188, 1277, 1356};
        constexpr int kBaseCombR[4] = {1139, 1211, 1300, 1379};
        constexpr int kBaseAp[2]    = {556, 441};
        const double scale = sr_ / 44100.0;
        for (int i = 0; i < 4; ++i) {
            combLenL_[i] = std::max(16, static_cast<int>(kBaseCombL[i] * scale));
            combLenR_[i] = std::max(16, static_cast<int>(kBaseCombR[i] * scale));
            combBufL_[i].assign(static_cast<size_t>(combLenL_[i]), 0.0f);
            combBufR_[i].assign(static_cast<size_t>(combLenR_[i]), 0.0f);
            combIdxL_[i] = 0;
            combIdxR_[i] = 0;
            combLpL_[i] = 0.0f;
            combLpR_[i] = 0.0f;
        }
        for (int i = 0; i < 2; ++i) {
            apLenL_[i] = std::max(16, static_cast<int>(kBaseAp[i] * scale));
            apLenR_[i] = std::max(16, static_cast<int>((kBaseAp[i] + 23) * scale));
            apBufL_[i].assign(static_cast<size_t>(apLenL_[i]), 0.0f);
            apBufR_[i].assign(static_cast<size_t>(apLenR_[i]), 0.0f);
            apIdxL_[i] = 0;
            apIdxR_[i] = 0;
        }

        resetStates();
        recomputeEQ();
        recomputeStringsFilters();
    }

    void resetStates() noexcept {
        std::fill(delayBufL_.begin(), delayBufL_.end(), 0.0f);
        std::fill(delayBufR_.begin(), delayBufR_.end(), 0.0f);
        delayLpL_ = delayLpR_ = 0.0f;
        std::fill(modBufL_.begin(), modBufL_.end(), 0.0f);
        std::fill(modBufR_.begin(), modBufR_.end(), 0.0f);
        std::fill(chorusBufL_.begin(), chorusBufL_.end(), 0.0f);
        std::fill(chorusBufR_.begin(), chorusBufR_.end(), 0.0f);
        for (int i = 0; i < 4; ++i) {
            std::fill(combBufL_[i].begin(), combBufL_[i].end(), 0.0f);
            std::fill(combBufR_[i].begin(), combBufR_[i].end(), 0.0f);
            combLpL_[i] = combLpR_[i] = 0.0f;
        }
        for (int i = 0; i < 2; ++i) {
            std::fill(apBufL_[i].begin(), apBufL_[i].end(), 0.0f);
            std::fill(apBufR_[i].begin(), apBufR_[i].end(), 0.0f);
        }
        for (auto& b : eqL_) b.reset();
        for (auto& b : eqR_) b.reset();
        timbreEqL_.reset();
        timbreEqR_.reset();
        for (int i = 0; i < 2; ++i) {
            strLp1L_[i] = strLp2L_[i] = 0.0f;
            strLp1R_[i] = strLp2R_[i] = 0.0f;
        }
        for (int i = 0; i < 4; ++i) {
            phaserL_[i] = phaserR_[i] = 0.0f;
        }
        compEnv_ = 0.0f;
    }

    // ---- Parameter setters ----
    void setMaster(float v) noexcept { master_ = std::clamp(v, 0.0f, 2.0f); }
    float getMaster() const noexcept { return master_; }
    void setBass(float v) noexcept { bass_ = std::clamp(v, 0.0f, 1.0f); recomputeEQ(); }
    void setMid(float v) noexcept { mid_ = std::clamp(v, 0.0f, 1.0f); recomputeEQ(); }
    void setTreble(float v) noexcept { treble_ = std::clamp(v, 0.0f, 1.0f); recomputeEQ(); }
    void setComp(float v) noexcept { comp_ = std::clamp(v, 0.0f, 1.0f); }
    void setChorus(float v) noexcept { chorus_ = std::clamp(v, 0.0f, 1.0f); }
    void setDelay(float v) noexcept { delayWet_ = std::clamp(v, 0.0f, 1.0f); }
    void setDelayTime(float v) noexcept { delayTime_ = std::clamp(v, 0.0f, 1.0f); }
    void setDelayFeedback(float v) noexcept { delayFb_ = std::clamp(v, 0.0f, 1.0f); }
    void setDelayMode(const std::string& m) noexcept {
        if (m == "mono") delayMode_ = DelayMode::Mono;
        else if (m == "tape") delayMode_ = DelayMode::Tape;
        else delayMode_ = DelayMode::PingPong;
    }
    void setReverb(float v) noexcept { reverbWet_ = std::clamp(v, 0.0f, 1.0f); }
    void setReverbSize(float v) noexcept { reverbSize_ = std::clamp(v, 0.0f, 1.0f); }
    void setReverbTone(float v) noexcept { reverbTone_ = std::clamp(v, 0.0f, 1.0f); }
    void setReverbType(const std::string& t) noexcept {
        if (t == "room") reverbType_ = ReverbType::Room;
        else if (t == "hall") reverbType_ = ReverbType::Hall;
        else if (t == "plate") reverbType_ = ReverbType::Plate;
        else if (t == "spring") reverbType_ = ReverbType::Spring;
        else reverbType_ = ReverbType::Stage;
    }
    void setMod1Type(const std::string& t) noexcept {
        if (t == "tremolo") modType_ = ModType::Tremolo;
        else if (t == "pan") modType_ = ModType::Pan;
        else if (t == "flanger") modType_ = ModType::Flanger;
        else if (t == "phaser") modType_ = ModType::Phaser;
        else modType_ = ModType::Chorus;
    }
    void setMod1Rate(float v) noexcept { modRate_ = std::clamp(v, 0.0f, 1.0f); }
    void setMod1Amount(float v) noexcept { modAmount_ = std::clamp(v, 0.0f, 1.0f); }
    void setModSend(size_t sec, float v) noexcept {
        if (sec < kNumFxSections) modSend_[sec] = std::clamp(v, 0.0f, 1.0f);
    }
    void setAmpType(size_t sec, const std::string& t) noexcept {
        if (sec >= kNumFxSections) return;
        if (t == "clean") ampType_[sec] = AmpType::Clean;
        else if (t == "crunch") ampType_[sec] = AmpType::Crunch;
        else if (t == "tube") ampType_[sec] = AmpType::Tube;
        else ampType_[sec] = AmpType::Off;
    }
    void setAmpDrive(size_t sec, float v) noexcept {
        if (sec < kNumFxSections) ampDrive_[sec] = std::clamp(v, 0.0f, 1.0f);
    }
    void setStringsCutoff(int layerIdx, float v) noexcept {
        const int i = (layerIdx != 0) ? 1 : 0;
        stringsCutoff_[i] = std::clamp(v, 0.0f, 1.0f);
        recomputeStringsFilters();
    }
    void setPianoTimbre(int mode) noexcept {
        timbreMode_ = std::clamp(mode, 0, 3);
        recomputeTimbreEQ();
    }

    static size_t sectionFromName(const std::string& sec) noexcept {
        if (sec == "organ" || sec == "organ:A" || sec == "organ:B") return SecOrgan;
        if (sec == "piano" || sec == "piano:A" || sec == "piano:B") return SecPiano;
        if (sec == "synth:B") return SecSynthB;
        if (sec == "synth" || sec == "synth:A") return SecSynthA;
        if (sec == "strings:B") return SecStringsB;
        if (sec == "strings" || sec == "strings:A") return SecStringsA;
        return SecPiano;
    }

    // ---- Per-section inline processors ----
    void processStringsFilter(int layerIdx, float* L, float* R, int n) noexcept {
        const int i = (layerIdx != 0) ? 1 : 0;
        if (stringsCutoff_[i] >= 0.995f || n <= 0) return;
        const float a = strAlpha_[i];
        float z1L = strLp1L_[i], z2L = strLp2L_[i];
        float z1R = strLp1R_[i], z2R = strLp2R_[i];
        for (int s = 0; s < n; ++s) {
            z1L += a * (L[s] - z1L);
            z2L += a * (z1L - z2L);
            L[s] = z2L;
            z1R += a * (R[s] - z1R);
            z2R += a * (z1R - z2R);
            R[s] = z2R;
        }
        strLp1L_[i] = flushDenormal(z1L);
        strLp2L_[i] = flushDenormal(z2L);
        strLp1R_[i] = flushDenormal(z1R);
        strLp2R_[i] = flushDenormal(z2R);
    }

    void processPianoTimbre(float* L, float* R, int n) noexcept {
        if (timbreMode_ == 0 || n <= 0) return;
        for (int s = 0; s < n; ++s) {
            L[s] = timbreEqL_.process(L[s]);
            R[s] = timbreEqR_.process(R[s]);
        }
    }

    void processSectionAmp(size_t sec, float* L, float* R, int n) noexcept {
        if (sec >= kNumFxSections || n <= 0) return;
        const AmpType t = ampType_[sec];
        if (t == AmpType::Off) return;
        const float drv = ampDrive_[sec];
        float g = 1.0f;
        float outTrim = 1.0f;
        switch (t) {
            case AmpType::Clean:  g = 1.0f + drv * 1.4f; outTrim = 0.95f / std::sqrt(g); break;
            case AmpType::Crunch: g = 1.8f + drv * 4.5f; outTrim = 0.85f / std::sqrt(g); break;
            case AmpType::Tube:   g = 1.5f + drv * 3.8f; outTrim = 0.90f / std::sqrt(g); break;
            default: return;
        }
        for (int s = 0; s < n; ++s) {
            if (t == AmpType::Tube) {
                const float xL = L[s] * g;
                const float xR = R[s] * g;
                L[s] = softSat(xL + 0.12f * xL * xL) * outTrim;
                R[s] = softSat(xR + 0.12f * xR * xR) * outTrim;
            } else {
                L[s] = softSat(L[s] * g) * outTrim;
                R[s] = softSat(R[s] * g) * outTrim;
            }
        }
    }

    // Mix section into mod send bus (in-place attenuates dry slightly when full wet tremolo/pan)
    void accumulateModSend(size_t sec, const float* L, const float* R, float* sendL, float* sendR, int n) noexcept {
        if (sec >= kNumFxSections || n <= 0 || !sendL || !sendR) return;
        const float w = modSend_[sec];
        if (w <= 0.001f || modAmount_ <= 0.001f) return;
        for (int s = 0; s < n; ++s) {
            sendL[s] += L[s] * w;
            sendR[s] += R[s] * w;
        }
    }

    // ---- Master FX Chain (Mod1 -> Chorus -> Compressor -> 3-Band EQ -> Delay -> Reverb) ----
    // modInL/modInR may be nullptr if no per-section mod send bus is provided.
    void processMaster(float* L, float* R, const float* modInL, const float* modInR, int n, bool applyLimiter = true) noexcept {
        if (n <= 0 || !L || !R) return;
        constexpr double kTwoPi = 6.28318530717958647692;
        const double invSr = 1.0 / sr_;

        // 1. Mod1 FX (applied from mod send bus or directly if strong wet)
        const bool doMod = (modAmount_ > 0.001f) && (modInL != nullptr && modInR != nullptr);
        const double modFreq = 0.25 + static_cast<double>(modRate_) * 7.5;
        const double modInc = modFreq * invSr;
        const float mAmt = modAmount_;
        const size_t modLen = modBufL_.size();

        if (doMod && modLen > 8) {
            for (int s = 0; s < n; ++s) {
                modPhase_ += modInc;
                if (modPhase_ >= 1.0) modPhase_ -= 1.0;
                const float lfo = std::sin(static_cast<float>(kTwoPi * modPhase_));
                const float lfoR = std::sin(static_cast<float>(kTwoPi * (modPhase_ + 0.25)));
                const float inL = modInL[s];
                const float inR = modInR[s];
                modBufL_[modWrite_] = inL;
                modBufR_[modWrite_] = inR;

                float wetL = 0.0f, wetR = 0.0f;
                switch (modType_) {
                    case ModType::Tremolo: {
                        const float g = 1.0f - (0.5f + 0.5f * lfo) * mAmt * 0.85f;
                        wetL = inL * (g - 1.0f);
                        wetR = inR * (g - 1.0f);
                        break;
                    }
                    case ModType::Pan: {
                        const float p = lfo * mAmt;
                        wetL = inL * (std::max(0.0f, -p) * 0.45f - std::max(0.0f, p) * 0.85f);
                        wetR = inR * (std::max(0.0f, p) * 0.45f - std::max(0.0f, -p) * 0.85f);
                        break;
                    }
                    case ModType::Chorus: {
                        const float dL = static_cast<float>((0.012 + 0.006 * lfo * mAmt) * sr_);
                        const float dR = static_cast<float>((0.014 + 0.006 * lfoR * mAmt) * sr_);
                        wetL = readDelayInterp(modBufL_, modWrite_, dL) * (0.65f * mAmt);
                        wetR = readDelayInterp(modBufR_, modWrite_, dR) * (0.65f * mAmt);
                        break;
                    }
                    case ModType::Flanger: {
                        const float dL = static_cast<float>((0.002 + 0.0025 * (0.5f + 0.5f * lfo) * mAmt) * sr_);
                        const float dR = static_cast<float>((0.002 + 0.0025 * (0.5f + 0.5f * lfoR) * mAmt) * sr_);
                        const float flL = readDelayInterp(modBufL_, modWrite_, dL);
                        const float flR = readDelayInterp(modBufR_, modWrite_, dR);
                        modBufL_[modWrite_] = inL + flL * (0.48f * mAmt);
                        modBufR_[modWrite_] = inR + flR * (0.48f * mAmt);
                        wetL = flL * (0.7f * mAmt);
                        wetR = flR * (0.7f * mAmt);
                        break;
                    }
                    case ModType::Phaser: {
                        const float a = std::clamp(0.15f + 0.55f * (0.5f + 0.5f * lfo) * mAmt, 0.05f, 0.85f);
                        float xL = inL, xR = inR;
                        for (int k = 0; k < 4; ++k) {
                            const float yL = -a * xL + phaserL_[k];
                            phaserL_[k] = flushDenormal(xL + a * yL);
                            xL = yL;
                            const float yR = -a * xR + phaserR_[k];
                            phaserR_[k] = flushDenormal(xR + a * yR);
                            xR = yR;
                        }
                        wetL = xL * (0.65f * mAmt);
                        wetR = xR * (0.65f * mAmt);
                        break;
                    }
                }
                L[s] += wetL;
                R[s] += wetR;
                if (++modWrite_ >= modLen) modWrite_ = 0;
            }
        }

        // 2. Global Stereo Chorus knob
        const bool doChorus = (chorus_ > 0.005f) && (chorusBufL_.size() > 8);
        if (doChorus) {
            const size_t chLen = chorusBufL_.size();
            const double chInc = 0.85 * invSr;
            const float mix = chorus_ * 0.55f;
            for (int s = 0; s < n; ++s) {
                chorusPhase_ += chInc;
                if (chorusPhase_ >= 1.0) chorusPhase_ -= 1.0;
                const float lfoL = std::sin(static_cast<float>(kTwoPi * chorusPhase_));
                const float lfoR = std::cos(static_cast<float>(kTwoPi * chorusPhase_));
                chorusBufL_[chorusWrite_] = L[s];
                chorusBufR_[chorusWrite_] = R[s];
                const float dL = static_cast<float>((0.011 + 0.0045 * lfoL) * sr_);
                const float dR = static_cast<float>((0.013 + 0.0045 * lfoR) * sr_);
                L[s] += readDelayInterp(chorusBufL_, chorusWrite_, dL) * mix;
                R[s] += readDelayInterp(chorusBufR_, chorusWrite_, dR) * mix;
                if (++chorusWrite_ >= chLen) chorusWrite_ = 0;
            }
        }

        // 3. Master Compressor
        const bool doComp = (comp_ > 0.01f);
        if (doComp) {
            const float thresh = 0.58f - comp_ * 0.44f;
            const float ratio = 1.0f + comp_ * 5.0f;
            const float atk = std::exp(-1.0f / static_cast<float>(0.008 * sr_));
            const float rel = std::exp(-1.0f / static_cast<float>(0.120 * sr_));
            const float makeup = 1.0f + comp_ * 0.45f;
            for (int s = 0; s < n; ++s) {
                const float peak = std::max(std::fabs(L[s]), std::fabs(R[s]));
                const float coeff = (peak > compEnv_) ? atk : rel;
                compEnv_ = coeff * compEnv_ + (1.0f - coeff) * peak;
                float g = 1.0f;
                if (compEnv_ > thresh && compEnv_ > 1e-5f) {
                    const float target = thresh + (compEnv_ - thresh) / ratio;
                    g = target / compEnv_;
                }
                L[s] *= g * makeup;
                R[s] *= g * makeup;
            }
        }

        // 4. 3-Band Master EQ
        if (eqActive_) {
            for (int s = 0; s < n; ++s) {
                float xL = L[s], xR = R[s];
                for (int b = 0; b < 3; ++b) {
                    xL = eqL_[b].process(xL);
                    xR = eqR_[b].process(xR);
                }
                L[s] = xL;
                R[s] = xR;
            }
        }

        // 5. Stereo Delay (Mono / Ping-Pong / Tape)
        const size_t dLen = delayBufL_.size();
        const bool doDelay = (delayWet_ > 0.002f || delayEnergy_ > 1e-5f) && dLen > 16;
        if (doDelay) {
            const float sec = 0.06f + delayTime_ * 0.94f;
            const float dSamples = std::clamp(static_cast<float>(sec * sr_), 32.0f, static_cast<float>(dLen - 4));
            const float fb = std::clamp(delayFb_ * 0.86f, 0.0f, 0.92f);
            const float wet = delayWet_ * 0.68f;
            const float lpAlpha = (delayMode_ == DelayMode::Tape) ? 0.24f : 0.55f;
            float blockE = 0.0f;

            for (int s = 0; s < n; ++s) {
                const float dryL = L[s];
                const float dryR = R[s];
                const float tapL = readDelayInterp(delayBufL_, delayWrite_, dSamples);
                const float tapR = readDelayInterp(delayBufR_, delayWrite_, dSamples);

                delayLpL_ = flushDenormal(delayLpL_ + lpAlpha * (tapL - delayLpL_));
                delayLpR_ = flushDenormal(delayLpR_ + lpAlpha * (tapR - delayLpR_));
                float fbL = (delayMode_ == DelayMode::Tape) ? softSat(delayLpL_ * 1.15f) : delayLpL_;
                float fbR = (delayMode_ == DelayMode::Tape) ? softSat(delayLpR_ * 1.15f) : delayLpR_;

                if (delayMode_ == DelayMode::PingPong) {
                    const float mono = 0.5f * (dryL + dryR);
                    delayBufL_[delayWrite_] = mono + fbR * fb;
                    delayBufR_[delayWrite_] = fbL * fb;
                } else if (delayMode_ == DelayMode::Mono) {
                    const float mono = 0.5f * (dryL + dryR);
                    delayBufL_[delayWrite_] = mono + fbL * fb;
                    delayBufR_[delayWrite_] = mono + fbR * fb;
                } else {
                    delayBufL_[delayWrite_] = dryL + fbL * fb;
                    delayBufR_[delayWrite_] = dryR + fbR * fb;
                }
                if (++delayWrite_ >= dLen) delayWrite_ = 0;

                L[s] = dryL + tapL * wet;
                R[s] = dryR + tapR * wet;
                blockE = std::max(blockE, std::max(std::fabs(tapL), std::fabs(tapR)));
            }
            delayEnergy_ = blockE;
        }

        // 6. Algorithmic Stereo Reverb (Schroeder/Freeverb)
        const bool doReverb = (reverbWet_ > 0.002f || reverbEnergy_ > 1e-5f);
        if (doReverb) {
            float baseRoom = 0.72f;
            float baseDamp = 0.28f;
            switch (reverbType_) {
                case ReverbType::Room:   baseRoom = 0.58f; baseDamp = 0.40f; break;
                case ReverbType::Stage:  baseRoom = 0.72f; baseDamp = 0.28f; break;
                case ReverbType::Hall:   baseRoom = 0.85f; baseDamp = 0.20f; break;
                case ReverbType::Plate:  baseRoom = 0.80f; baseDamp = 0.12f; break;
                case ReverbType::Spring: baseRoom = 0.66f; baseDamp = 0.48f; break;
            }
            const float room = std::clamp(baseRoom * (0.65f + reverbSize_ * 0.52f), 0.35f, 0.96f);
            const float damp = std::clamp(baseDamp + (1.0f - reverbTone_) * 0.48f - reverbTone_ * 0.12f, 0.05f, 0.82f);
            const float wet = reverbWet_ * 0.62f;
            float blockE = 0.0f;

            for (int s = 0; s < n; ++s) {
                const float in = 0.5f * (L[s] + R[s]) * 0.42f;
                float outL = 0.0f, outR = 0.0f;

                for (int i = 0; i < 4; ++i) {
                    const float cL = combBufL_[i][combIdxL_[i]];
                    combLpL_[i] = flushDenormal(cL * (1.0f - damp) + combLpL_[i] * damp);
                    combBufL_[i][combIdxL_[i]] = in + combLpL_[i] * room;
                    if (++combIdxL_[i] >= combLenL_[i]) combIdxL_[i] = 0;
                    outL += cL;

                    const float cR = combBufR_[i][combIdxR_[i]];
                    combLpR_[i] = flushDenormal(cR * (1.0f - damp) + combLpR_[i] * damp);
                    combBufR_[i][combIdxR_[i]] = in + combLpR_[i] * room;
                    if (++combIdxR_[i] >= combLenR_[i]) combIdxR_[i] = 0;
                    outR += cR;
                }

                for (int i = 0; i < 2; ++i) {
                    const float bL = apBufL_[i][apIdxL_[i]];
                    const float vL = outL + bL * 0.5f;
                    apBufL_[i][apIdxL_[i]] = flushDenormal(vL);
                    outL = bL - outL;
                    if (++apIdxL_[i] >= apLenL_[i]) apIdxL_[i] = 0;

                    const float bR = apBufR_[i][apIdxR_[i]];
                    const float vR = outR + bR * 0.5f;
                    apBufR_[i][apIdxR_[i]] = flushDenormal(vR);
                    outR = bR - outR;
                    if (++apIdxR_[i] >= apLenR_[i]) apIdxR_[i] = 0;
                }

                L[s] += outL * wet;
                R[s] += outR * wet;
                blockE = std::max(blockE, std::max(std::fabs(outL), std::fabs(outR)));
            }
            reverbEnergy_ = blockE;
        }

        // 7. Transparent soft-knee master safety limiter (unity below 0.78, smooth ceiling ~0.96)
        if (applyLimiter) {
            for (int s = 0; s < n; ++s) {
                L[s] = softLimit(L[s]);
                R[s] = softLimit(R[s]);
            }
        }
    }

    static inline float softLimit(float x) noexcept {
        constexpr float kThresh = 0.78f;
        constexpr float kHead = 0.18f;
        const float ax = std::fabs(x);
        if (ax <= kThresh) return x;
        const float over = (ax - kThresh) / kHead;
        const float limited = kThresh + kHead * (over / (1.0f + over));
        return (x >= 0.0f) ? limited : -limited;
    }

private:
    struct Biquad {
        float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
        float z1 = 0.0f, z2 = 0.0f;
        void reset() noexcept { z1 = z2 = 0.0f; }
        inline float process(float x) noexcept {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = flushDenormal(b2 * x - a2 * y);
            return y;
        }
        void setLowShelf(double sr, double freq, double gainDb, double Q = 0.707) noexcept {
            const double A = std::pow(10.0, gainDb / 40.0);
            const double w0 = 6.28318530717958647692 * freq / sr;
            const double cs = std::cos(w0), sn = std::sin(w0);
            const double alpha = sn / (2.0 * Q);
            const double sq = 2.0 * std::sqrt(A) * alpha;
            const double a0 = (A + 1.0) + (A - 1.0) * cs + sq;
            b0 = static_cast<float>((A * ((A + 1.0) - (A - 1.0) * cs + sq)) / a0);
            b1 = static_cast<float>((2.0 * A * ((A - 1.0) - (A + 1.0) * cs)) / a0);
            b2 = static_cast<float>((A * ((A + 1.0) - (A - 1.0) * cs - sq)) / a0);
            a1 = static_cast<float>((-2.0 * ((A - 1.0) + (A + 1.0) * cs)) / a0);
            a2 = static_cast<float>(((A + 1.0) + (A - 1.0) * cs - sq) / a0);
        }
        void setHighShelf(double sr, double freq, double gainDb, double Q = 0.707) noexcept {
            const double A = std::pow(10.0, gainDb / 40.0);
            const double w0 = 6.28318530717958647692 * freq / sr;
            const double cs = std::cos(w0), sn = std::sin(w0);
            const double alpha = sn / (2.0 * Q);
            const double sq = 2.0 * std::sqrt(A) * alpha;
            const double a0 = (A + 1.0) - (A - 1.0) * cs + sq;
            b0 = static_cast<float>((A * ((A + 1.0) + (A - 1.0) * cs + sq)) / a0);
            b1 = static_cast<float>((-2.0 * A * ((A - 1.0) + (A + 1.0) * cs)) / a0);
            b2 = static_cast<float>((A * ((A + 1.0) + (A - 1.0) * cs - sq)) / a0);
            a1 = static_cast<float>((2.0 * ((A - 1.0) - (A + 1.0) * cs)) / a0);
            a2 = static_cast<float>(((A + 1.0) - (A - 1.0) * cs - sq) / a0);
        }
        void setPeak(double sr, double freq, double gainDb, double Q = 1.0) noexcept {
            const double A = std::pow(10.0, gainDb / 40.0);
            const double w0 = 6.28318530717958647692 * freq / sr;
            const double cs = std::cos(w0), sn = std::sin(w0);
            const double alpha = sn / (2.0 * Q);
            const double a0 = 1.0 + alpha / A;
            b0 = static_cast<float>((1.0 + alpha * A) / a0);
            b1 = static_cast<float>((-2.0 * cs) / a0);
            b2 = static_cast<float>((1.0 - alpha * A) / a0);
            a1 = static_cast<float>((-2.0 * cs) / a0);
            a2 = static_cast<float>((1.0 - alpha / A) / a0);
        }
    };

    static inline float flushDenormal(float x) noexcept {
        return (std::fabs(x) < 1e-18f) ? 0.0f : x;
    }

    static inline float softSat(float x) noexcept {
        if (x <= -3.0f) return -1.0f;
        if (x >= 3.0f) return 1.0f;
        const float x2 = x * x;
        return x * (27.0f + x2) / (27.0f + 9.0f * x2);
    }

    static inline float readDelayInterp(const std::vector<float>& buf, size_t writePos, float delaySamples) noexcept {
        const size_t len = buf.size();
        float readF = static_cast<float>(writePos) - delaySamples;
        while (readF < 0.0f) readF += static_cast<float>(len);
        const size_t i0 = static_cast<size_t>(readF) % len;
        const size_t i1 = (i0 + 1) % len;
        const float frac = readF - std::floor(readF);
        return buf[i0] * (1.0f - frac) + buf[i1] * frac;
    }

    void recomputeEQ() noexcept {
        const double gBass = (bass_ - 0.5) * 24.0;
        const double gMid = (mid_ - 0.5) * 20.0;
        const double gTreb = (treble_ - 0.5) * 24.0;
        eqActive_ = (std::fabs(gBass) > 0.05 || std::fabs(gMid) > 0.05 || std::fabs(gTreb) > 0.05);
        eqL_[0].setLowShelf(sr_, 120.0, gBass);
        eqR_[0].setLowShelf(sr_, 120.0, gBass);
        eqL_[1].setPeak(sr_, 900.0, gMid, 0.9);
        eqR_[1].setPeak(sr_, 900.0, gMid, 0.9);
        eqL_[2].setHighShelf(sr_, 4200.0, gTreb);
        eqR_[2].setHighShelf(sr_, 4200.0, gTreb);
    }

    void recomputeTimbreEQ() noexcept {
        if (timbreMode_ == 1) {
            timbreEqL_.setHighShelf(sr_, 2400.0, -9.0);
            timbreEqR_.setHighShelf(sr_, 2400.0, -9.0);
        } else if (timbreMode_ == 2) {
            timbreEqL_.setPeak(sr_, 1600.0, 5.5, 1.1);
            timbreEqR_.setPeak(sr_, 1600.0, 5.5, 1.1);
        } else if (timbreMode_ == 3) {
            timbreEqL_.setHighShelf(sr_, 3600.0, 7.0);
            timbreEqR_.setHighShelf(sr_, 3600.0, 7.0);
        }
    }

    void recomputeStringsFilters() noexcept {
        constexpr double kTwoPi = 6.28318530717958647692;
        for (int i = 0; i < 2; ++i) {
            const float fc = std::min(static_cast<float>(sr_ * 0.44), 90.0f * std::pow(2.0f, stringsCutoff_[i] * 7.8f));
            strAlpha_[i] = std::clamp(static_cast<float>(kTwoPi * fc / sr_), 0.002f, 0.98f);
        }
    }

    double sr_ = 48000.0;
    float master_ = 1.12f;
    float bass_ = 0.5f, mid_ = 0.5f, treble_ = 0.5f;
    bool eqActive_ = false;
    std::array<Biquad, 3> eqL_{}, eqR_{};
    int timbreMode_ = 0;
    Biquad timbreEqL_{}, timbreEqR_{};

    float comp_ = 0.0f;
    float compEnv_ = 0.0f;

    float chorus_ = 0.0f;
    double chorusPhase_ = 0.0;
    std::vector<float> chorusBufL_, chorusBufR_;
    size_t chorusWrite_ = 0;

    ModType modType_ = ModType::Chorus;
    float modRate_ = 0.35f;
    float modAmount_ = 0.0f;
    double modPhase_ = 0.0;
    std::vector<float> modBufL_, modBufR_;
    size_t modWrite_ = 0;
    std::array<float, 4> phaserL_{}, phaserR_{};
    std::array<float, kNumFxSections> modSend_{};
    std::array<AmpType, kNumFxSections> ampType_{AmpType::Off, AmpType::Off, AmpType::Off, AmpType::Off, AmpType::Off, AmpType::Off};
    std::array<float, kNumFxSections> ampDrive_{0.4f, 0.4f, 0.4f, 0.4f, 0.4f, 0.4f};

    std::array<float, 2> stringsCutoff_{1.0f, 1.0f};
    std::array<float, 2> strAlpha_{0.98f, 0.98f};
    std::array<float, 2> strLp1L_{}, strLp2L_{}, strLp1R_{}, strLp2R_{};

    DelayMode delayMode_ = DelayMode::PingPong;
    float delayWet_ = 0.0f;
    float delayTime_ = 0.35f;
    float delayFb_ = 0.4f;
    float delayLpL_ = 0.0f, delayLpR_ = 0.0f;
    float delayEnergy_ = 0.0f;
    std::vector<float> delayBufL_, delayBufR_;
    size_t delayWrite_ = 0;

    ReverbType reverbType_ = ReverbType::Stage;
    float reverbWet_ = 0.0f;
    float reverbSize_ = 0.5f;
    float reverbTone_ = 0.5f;
    float reverbEnergy_ = 0.0f;
    std::array<std::vector<float>, 4> combBufL_, combBufR_;
    std::array<int, 4> combLenL_{}, combLenR_{}, combIdxL_{}, combIdxR_{};
    std::array<float, 4> combLpL_{}, combLpR_{};
    std::array<std::vector<float>, 2> apBufL_, apBufR_;
    std::array<int, 2> apLenL_{}, apLenR_{}, apIdxL_{}, apIdxR_{};
};

} // namespace nord
