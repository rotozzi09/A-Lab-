#import "NativeDSP.hpp"
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#include <libproc.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <os/lock.h>
#include <vector>
#include <memory>
#include <string>

#include "../../Source/Sf2Engine.h"
#include "../../Source/SfzParser.h"
#include "../../Source/NativeBankLoader.h"
#include "../../Source/MasterFxChain.h"
#include "../../Source/EmbeddedWebUI.h"
#include "../../Source/NordBackupExtractor.h"

namespace {

static bool decodeAudioFileWithCoreAudio(const std::string& filePath,
                                         nord::DecodedAudioFile& outAudio,
                                         std::string& outError) {
    NSString *nsPath = [NSString stringWithUTF8String:filePath.c_str()];
    if (!nsPath) {
        outError = "Caminho de arquivo invalido.";
        return false;
    }
    NSURL *url = [NSURL fileURLWithPath:nsPath];
    ExtAudioFileRef extFile = nullptr;
    OSStatus err = ExtAudioFileOpenURL((__bridge CFURLRef)url, &extFile);
    if (err != noErr || !extFile) {
        outError = "CoreAudio ExtAudioFile nao conseguiu abrir: " + filePath +
                   " (OSStatus " + std::to_string(static_cast<int>(err)) + ")";
        return false;
    }

    AudioStreamBasicDescription fileFmt{};
    UInt32 propSize = sizeof(fileFmt);
    err = ExtAudioFileGetProperty(extFile, kExtAudioFileProperty_FileDataFormat, &propSize, &fileFmt);
    if (err != noErr || fileFmt.mChannelsPerFrame == 0) {
        ExtAudioFileDispose(extFile);
        outError = "Formato de audio invalido em: " + filePath;
        return false;
    }

    SInt64 totalFrames = 0;
    propSize = sizeof(totalFrames);
    ExtAudioFileGetProperty(extFile, kExtAudioFileProperty_FileLengthFrames, &propSize, &totalFrames);
    if (totalFrames <= 0) {
        ExtAudioFileDispose(extFile);
        outError = "Arquivo de audio vazio: " + filePath;
        return false;
    }
    if (totalFrames > 120000000LL) {
        ExtAudioFileDispose(extFile);
        outError = "Arquivo de audio excede o limite de memoria: " + filePath;
        return false;
    }

    const UInt32 outCh = std::min<UInt32>(2u, std::max<UInt32>(1u, fileFmt.mChannelsPerFrame));
    const double sr = fileFmt.mSampleRate > 0.0 ? fileFmt.mSampleRate : 44100.0;

    AudioStreamBasicDescription clientFmt{};
    clientFmt.mSampleRate = sr;
    clientFmt.mFormatID = kAudioFormatLinearPCM;
    clientFmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    clientFmt.mBitsPerChannel = 32;
    clientFmt.mChannelsPerFrame = outCh;
    clientFmt.mFramesPerPacket = 1;
    clientFmt.mBytesPerFrame = sizeof(float);
    clientFmt.mBytesPerPacket = sizeof(float);

    err = ExtAudioFileSetProperty(extFile, kExtAudioFileProperty_ClientDataFormat, sizeof(clientFmt), &clientFmt);
    if (err != noErr) {
        ExtAudioFileDispose(extFile);
        outError = "Falha ao configurar decodificador PCM para: " + filePath;
        return false;
    }

    outAudio.sampleRate = static_cast<uint32_t>(std::llround(sr));
    outAudio.numChannels = outCh;
    outAudio.left.resize(static_cast<size_t>(totalFrames), 0.0f);
    if (outCh > 1) {
        outAudio.right.resize(static_cast<size_t>(totalFrames), 0.0f);
    } else {
        outAudio.right.clear();
    }

    constexpr UInt32 kChunk = 16384;
    SInt64 offset = 0;
    while (offset < totalFrames) {
        UInt32 toRead = static_cast<UInt32>(std::min<SInt64>(kChunk, totalFrames - offset));
        struct {
            UInt32 mNumberBuffers;
            AudioBuffer mBuffers[2];
        } abl;
        abl.mNumberBuffers = outCh;
        abl.mBuffers[0].mNumberChannels = 1;
        abl.mBuffers[0].mDataByteSize = toRead * sizeof(float);
        abl.mBuffers[0].mData = outAudio.left.data() + offset;
        if (outCh > 1) {
            abl.mBuffers[1].mNumberChannels = 1;
            abl.mBuffers[1].mDataByteSize = toRead * sizeof(float);
            abl.mBuffers[1].mData = outAudio.right.data() + offset;
        }
        UInt32 framesRead = toRead;
        err = ExtAudioFileRead(extFile, &framesRead, reinterpret_cast<AudioBufferList *>(&abl));
        if (err != noErr) {
            ExtAudioFileDispose(extFile);
            outAudio.left.clear();
            outAudio.right.clear();
            outError = "Erro ao ler amostras PCM de: " + filePath;
            return false;
        }
        if (framesRead == 0) break;
        offset += framesRead;
    }

    ExtAudioFileDispose(extFile);
    if (offset == 0) {
        outError = "Nenhuma amostra lida de: " + filePath;
        return false;
    }
    if (offset < totalFrames) {
        outAudio.left.resize(static_cast<size_t>(offset));
        if (outCh > 1) outAudio.right.resize(static_cast<size_t>(offset));
    }
    return true;
}

static int sectionIndexFromSlot(NSString *slot) {
    if ([slot isEqualToString:@"organ:A"] || [slot isEqualToString:@"organ"] || [slot isEqualToString:@"organ:B"]) return static_cast<int>(nord::Sf2SectionKind::Organ);
    if ([slot isEqualToString:@"piano:A"]) return static_cast<int>(nord::Sf2SectionKind::PianoA);
    if ([slot isEqualToString:@"piano:B"]) return static_cast<int>(nord::Sf2SectionKind::PianoB);
    if ([slot isEqualToString:@"synth:A"]) return static_cast<int>(nord::Sf2SectionKind::SynthA);
    if ([slot isEqualToString:@"synth:B"]) return static_cast<int>(nord::Sf2SectionKind::SynthB);
    if ([slot isEqualToString:@"strings:A"] || [slot isEqualToString:@"synth:C"]) {
        return static_cast<int>(nord::Sf2SectionKind::SynthC);
    }
    if ([slot isEqualToString:@"strings:B"]) {
        return static_cast<int>(nord::Sf2SectionKind::StringsB);
    }
    return static_cast<int>(nord::Sf2SectionKind::PianoA);
}

struct NativeBankSlot {
    std::shared_ptr<const nord::Sf2Bank> bank;
    int bankNum = 0;
    int presetNum = 0;
    bool sustainDown = false;
    float bendSemis = 0.0f;
    float modWheel = 0.0f;
};

static NSDictionary<NSString *, id> *loadResultToDict(const nord::NativeLoadResult& res, int bankNum, int presetNum) {
    if (res.status != nord::NativeLoadStatus::Loaded || !res.bank) {
        return @{
            @"status": @"failed",
            @"path": [NSString stringWithUTF8String:res.path.c_str()] ?: @"",
            @"format": [NSString stringWithUTF8String:res.format.c_str()] ?: @"",
            @"error": [NSString stringWithUTF8String:res.error.c_str()] ?: @"Falha ao carregar timbre nativo."
        };
    }
    NSMutableArray<NSDictionary<NSString *, id> *> *presetsArr = [NSMutableArray arrayWithCapacity:res.presets.size()];
    for (const auto& p : res.presets) {
        [presetsArr addObject:@{
            @"bank": @(p.bank),
            @"preset": @(p.preset),
            @"name": [NSString stringWithUTF8String:p.name.c_str()] ?: @"Preset"
        }];
    }
    return @{
        @"status": @"loaded",
        @"path": [NSString stringWithUTF8String:res.path.c_str()] ?: @"",
        @"format": [NSString stringWithUTF8String:res.format.c_str()] ?: @"",
        @"bankName": [NSString stringWithUTF8String:res.bankName.c_str()] ?: @"",
        @"bank": @(bankNum),
        @"preset": @(presetNum),
        @"presets": presetsArr
    };
}

} // namespace

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

inline float clampf(float v, float lo, float hi) {
    return std::max(lo, std::min(hi, v));
}

inline double midiToHz(int note, double centsOffset = 0.0) {
    return 440.0 * std::pow(2.0, ((note - 69) + centsOffset / 100.0) / 12.0);
}

inline float paramTimeSec(double v) {
    return static_cast<float>(0.002 + v * v * 4.0);
}

inline float fastTanh(float x) {
    if (x < -3.0f) return -1.0f;
    if (x > 3.0f) return 1.0f;
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

constexpr int kSineTableSize = 2048;
constexpr int kSineTableMask = kSineTableSize - 1;

struct SineTable {
    float data[kSineTableSize + 1];
    SineTable() {
        for (int i = 0; i <= kSineTableSize; ++i) {
            data[i] = static_cast<float>(std::sin(kTwoPi * static_cast<double>(i) / static_cast<double>(kSineTableSize)));
        }
    }
    inline float lookup(double phase01) const {
        const double pos = phase01 * static_cast<double>(kSineTableSize);
        const int ipos = static_cast<int>(pos);
        const int idx = ipos & kSineTableMask;
        const float frac = static_cast<float>(pos - static_cast<double>(ipos));
        const float a = data[idx];
        return a + (data[idx + 1] - a) * frac;
    }
};

static const SineTable kSineTable;

// PolyBLEP anti-aliasing residual
inline float polyBlep(double t, double dt) {
    if (t < dt) {
        t /= dt;
        return static_cast<float>(t + t - t * t - 1.0);
    }
    if (t > 1.0 - dt) {
        t = (t - 1.0) / dt;
        return static_cast<float>(t * t + t + t + 1.0);
    }
    return 0.0f;
}

// Two-pole state-variable filter (Zavalishin TPT SVF) with cached coefficients
struct SVFStage {
    float ic1eq = 0.0f;
    float ic2eq = 0.0f;
    float lastCutoff = -1.0f;
    float lastQ = -1.0f;
    double lastSR = 0.0;
    float a1 = 0.0f;
    float a2 = 0.0f;
    float a3 = 0.0f;

    void reset() {
        ic1eq = 0.0f;
        ic2eq = 0.0f;
        lastCutoff = -1.0f;
    }

    inline float processLowpass(float x, float cutoffHz, float q, double sampleRate) {
        const float fc = clampf(cutoffHz, 20.0f, static_cast<float>(sampleRate * 0.45));
        if (std::fabs(fc - lastCutoff) > 0.5f || std::fabs(q - lastQ) > 0.01f || sampleRate != lastSR) {
            lastCutoff = fc;
            lastQ = q;
            lastSR = sampleRate;
            const float g = std::tan(static_cast<float>(kPi) * fc / static_cast<float>(sampleRate));
            const float k = 1.0f / std::max(0.5f, q);
            a1 = 1.0f / (1.0f + g * (g + k));
            a2 = g * a1;
            a3 = g * a2;
        }
        const float v3 = x - ic2eq;
        const float v1 = a1 * ic1eq + a2 * v3;
        const float v2 = ic2eq + a2 * ic1eq + a3 * v3;
        ic1eq = 2.0f * v1 - ic1eq;
        ic2eq = 2.0f * v2 - ic2eq;
        return v2;
    }
};

enum class SynthOscType {
    Sawtooth = 0,
    Square = 1,
    Triangle = 2,
    Supersaw = 3,
    Sample = 4
};

struct SynthParams {
    SynthOscType osc = SynthOscType::Sawtooth;
    float detune = 0.3f;
    float cutoff = 0.55f;
    float reso = 0.2f;
    float fenv = 0.4f;
    float attack = 0.05f;
    float decay = 0.4f;
    float sustain = 0.7f;
    float release = 0.3f;
    float bendSemis = 0.0f;
    float modWheel = 0.0f;
    float layerGain = 1.0f;
};

struct SynthVoice {
    bool active = false;
    bool held = false;
    bool sustained = false;
    int note = 60;
    double baseHz = 261.625565;
    float keytrack = 1.0f;
    float velocity = 1.0f;
    uint64_t age = 0;

    enum class EnvStage { Idle, Attack, Decay, Sustain, Release };
    EnvStage stage = EnvStage::Idle;
    float envVal = 0.0f;
    float releaseStart = 0.0f;
    float releasePos = 0.0f;

    std::array<double, 5> phases{};
    std::array<double, 5> triStates{};
    SVFStage f1;
    SVFStage f2;

    void reset(int n, int vel, uint64_t voiceAge) {
        active = true;
        held = true;
        sustained = false;
        note = n;
        baseHz = midiToHz(n);
        keytrack = std::pow(2.0f, ((n - 60) / 12.0f) * 0.5f);
        velocity = clampf(static_cast<float>(vel) / 127.0f, 0.01f, 1.0f);
        age = voiceAge;
        stage = EnvStage::Attack;
        envVal = 0.0f;
        releasePos = 0.0f;
        f1.reset();
        f2.reset();
        for (size_t i = 0; i < phases.size(); ++i) {
            phases[i] = std::fmod(static_cast<double>(i) * 0.2173 + static_cast<double>(n) * 0.071, 1.0);
            triStates[i] = 0.0;
        }
    }
};

constexpr int kMaxSynthVoices = 24;

struct SynthLayerEngine {
    SynthParams params;
    std::array<SynthVoice, kMaxSynthVoices> voices{};
    uint64_t nextAge = 1;
    bool pedalDown = false;
    double vibPhase = 0.0;
    double pwmPhase = 0.0;

    int voiceLimit(bool studioMode) const {
        return studioMode ? 20 : 12;
    }

    void noteOn(int note, int vel, bool studioMode) {
        if (params.osc == SynthOscType::Sample) return;

        SynthVoice *slot = nullptr;
        for (auto &v : voices) {
            if (v.active && v.note == note) {
                slot = &v;
                break;
            }
        }
        const int limit = voiceLimit(studioMode);
        if (!slot) {
            int activeCount = 0;
            SynthVoice *oldestRel = nullptr;
            SynthVoice *oldestAny = nullptr;
            for (auto &v : voices) {
                if (!v.active) {
                    if (!slot) slot = &v;
                } else {
                    activeCount++;
                    if (v.stage == SynthVoice::EnvStage::Release) {
                        if (!oldestRel || v.age < oldestRel->age) oldestRel = &v;
                    }
                    if (!oldestAny || v.age < oldestAny->age) oldestAny = &v;
                }
            }
            if (!slot || activeCount >= limit) {
                slot = oldestRel ? oldestRel : oldestAny;
            }
        }
        if (slot) slot->reset(note, vel, nextAge++);
    }

    void noteOff(int note) {
        for (auto &v : voices) {
            if (v.active && v.note == note && v.held) {
                v.held = false;
                if (pedalDown) {
                    v.sustained = true;
                } else {
                    v.stage = SynthVoice::EnvStage::Release;
                    v.releaseStart = v.envVal;
                    v.releasePos = 0.0f;
                }
            }
        }
    }

    void setSustain(bool down) {
        pedalDown = down;
        if (!down) {
            for (auto &v : voices) {
                if (v.active && !v.held && v.sustained) {
                    v.sustained = false;
                    v.stage = SynthVoice::EnvStage::Release;
                    v.releaseStart = v.envVal;
                    v.releasePos = 0.0f;
                }
            }
        }
    }

    void allOff() {
        pedalDown = false;
        for (auto &v : voices) {
            if (v.active) {
                v.held = false;
                v.sustained = false;
                v.stage = SynthVoice::EnvStage::Release;
                v.releaseStart = v.envVal;
                v.releasePos = 0.0f;
            }
        }
    }

    void render(float *outL, float *outR, int frames, double sampleRate, float sectionGain, bool studioMode) {
        if (params.osc == SynthOscType::Sample || sectionGain <= 0.0001f || params.layerGain <= 0.0001f) {
            return;
        }
        bool anyVoice = false;
        for (const auto &v : voices) {
            if (v.active) { anyVoice = true; break; }
        }
        if (!anyVoice) return;

        const float masterScale = sectionGain * params.layerGain * 0.36f;
        const float atkRate = 1.0f / std::max(1.0f, paramTimeSec(params.attack) * static_cast<float>(sampleRate));
        const float decCoeff = std::exp(-3.0f / std::max(1.0f, paramTimeSec(params.decay) * static_cast<float>(sampleRate)));
        const float relSamples = std::max(4.0f, paramTimeSec(params.release) * static_cast<float>(sampleRate));

        const double vibInc = 5.5 / sampleRate;
        const double pwmInc = 0.45 / sampleRate;

        const SynthOscType oscType = params.osc;
        const bool isSuper = (oscType == SynthOscType::Supersaw);
        const bool isSquare = (oscType == SynthOscType::Square);
        const bool isSaw = (oscType == SynthOscType::Sawtooth || isSuper);
        const int oscCount = isSuper ? (studioMode ? 5 : 3) : 2;
        static constexpr float kSuper5[5] = {-1.0f, -0.48f, 0.0f, 0.48f, 1.0f};
        static constexpr float kSuper3[3] = {-1.0f, 0.0f, 1.0f};
        static constexpr float kDual[2] = {-0.5f, 0.5f};

        const float normOsc = 1.0f / std::sqrt(static_cast<float>(oscCount));
        const float width = isSuper ? 0.85f : 0.35f;
        const float spreadCents = params.detune * 40.0f;
        const float q = 0.7f + params.reso * 15.0f;
        const float vibDepthCents = params.modWheel * params.modWheel * 40.0f;
        const float bendCents = params.bendSemis * 100.0f;
        const bool hasPitchMod = (vibDepthCents > 0.001f || std::fabs(bendCents) > 0.001f);
        const float baseCutFactor = 40.0f * std::pow(2.0f, params.cutoff * 9.0f);
        const float fenvScale = params.fenv * 6.0f;

        double oscDetuneRatio[5];
        float panL[5];
        float panR[5];
        for (int i = 0; i < oscCount; ++i) {
            const float off = isSuper ? (studioMode ? kSuper5[i] : kSuper3[i]) : kDual[i];
            const float pan = oscCount > 1
                ? (static_cast<float>(i) / static_cast<float>(oscCount - 1)) * 2.0f * width - width
                : 0.0f;
            oscDetuneRatio[i] = std::pow(2.0, static_cast<double>(off * spreadCents) / 1200.0);
            panL[i] = std::sqrt(0.5f * (1.0f - pan));
            panR[i] = std::sqrt(0.5f * (1.0f + pan));
        }

        constexpr int kChunk = 256;
        double pitchMultBuf[kChunk];
        float pulseWidthBuf[kChunk];

        int offset = 0;
        while (offset < frames) {
            const int nFrames = std::min(kChunk, frames - offset);
            float *dstL = outL + offset;
            float *dstR = outR + offset;

            if (hasPitchMod) {
                for (int s = 0; s < nFrames; ++s) {
                    vibPhase += vibInc;
                    if (vibPhase >= 1.0) vibPhase -= 1.0;
                    const float vibCents = vibDepthCents * kSineTable.lookup(vibPhase);
                    pitchMultBuf[s] = std::pow(2.0, static_cast<double>(bendCents + vibCents) / 1200.0);
                }
            } else {
                vibPhase += vibInc * static_cast<double>(nFrames);
                if (vibPhase >= 1.0) vibPhase -= std::floor(vibPhase);
            }

            if (isSquare) {
                for (int s = 0; s < nFrames; ++s) {
                    pwmPhase += pwmInc;
                    if (pwmPhase >= 1.0) pwmPhase -= 1.0;
                    pulseWidthBuf[s] = 0.5f + 0.15f * kSineTable.lookup(pwmPhase);
                }
            } else {
                pwmPhase += pwmInc * static_cast<double>(nFrames);
                if (pwmPhase >= 1.0) pwmPhase -= std::floor(pwmPhase);
            }

            for (auto &v : voices) {
                if (!v.active) continue;

                const float vBaseCut = std::min(18000.0f, baseCutFactor * v.keytrack);
                const float vPeakCut = std::min(19500.0f, vBaseCut * std::pow(2.0f, fenvScale * (0.4f + v.velocity * 0.6f)));
                const float cutSpan = vPeakCut - vBaseCut;
                const float invCutDenom = 0.35f / std::max(100.0f, vBaseCut + vPeakCut);
                const float velGain = (0.3f + v.velocity * 0.7f) * masterScale;

                double baseDt[5];
                for (int i = 0; i < oscCount; ++i) {
                    baseDt[i] = (v.baseHz * oscDetuneRatio[i]) / sampleRate;
                }

                for (int s = 0; s < nFrames; ++s) {
                    switch (v.stage) {
                        case SynthVoice::EnvStage::Attack:
                            v.envVal += atkRate;
                            if (v.envVal >= 1.0f) {
                                v.envVal = 1.0f;
                                v.stage = SynthVoice::EnvStage::Decay;
                            }
                            break;
                        case SynthVoice::EnvStage::Decay:
                            v.envVal = params.sustain + (v.envVal - params.sustain) * decCoeff;
                            if (std::fabs(v.envVal - params.sustain) < 1e-4f) {
                                v.envVal = params.sustain;
                                v.stage = SynthVoice::EnvStage::Sustain;
                            }
                            break;
                        case SynthVoice::EnvStage::Sustain:
                            v.envVal = params.sustain;
                            break;
                        case SynthVoice::EnvStage::Release:
                            v.releasePos += 1.0f;
                            v.envVal = v.releaseStart * std::exp(-4.0f * (v.releasePos / relSamples));
                            if (v.releasePos >= relSamples * 1.35f || v.envVal < 1e-4f) {
                                v.active = false;
                                v.stage = SynthVoice::EnvStage::Idle;
                                break;
                            }
                            break;
                        case SynthVoice::EnvStage::Idle:
                            v.active = false;
                            break;
                    }
                    if (!v.active) break;

                    const double pMult = hasPitchMod ? pitchMultBuf[s] : 1.0;
                    const float pulseWidth = isSquare ? pulseWidthBuf[s] : 0.5f;

                    float mixL = 0.0f;
                    float mixR = 0.0f;

                    for (int i = 0; i < oscCount; ++i) {
                        const double dt = std::min(0.45, baseDt[i] * pMult);
                        double ph = v.phases[i] + dt;
                        if (ph >= 1.0) ph -= 1.0;
                        v.phases[i] = ph;

                        float sample = 0.0f;
                        if (isSaw) {
                            sample = static_cast<float>(2.0 * ph - 1.0) - polyBlep(ph, dt);
                        } else if (isSquare) {
                            sample = (ph < pulseWidth) ? 1.0f : -1.0f;
                            sample += polyBlep(ph, dt);
                            double shifted = ph - pulseWidth;
                            if (shifted < 0.0) shifted += 1.0;
                            sample -= polyBlep(shifted, dt);
                        } else {
                            float sq = (ph < 0.5) ? 1.0f : -1.0f;
                            sq += polyBlep(ph, dt);
                            double halfPh = ph + 0.5;
                            if (halfPh >= 1.0) halfPh -= 1.0;
                            sq -= polyBlep(halfPh, dt);
                            v.triStates[i] = dt * sq + (1.0 - dt) * v.triStates[i];
                            sample = static_cast<float>(v.triStates[i]) * 4.0f;
                        }

                        mixL += sample * panL[i];
                        mixR += sample * panR[i];
                    }

                    mixL *= normOsc;
                    mixR *= normOsc;
                    const float mono = 0.5f * (mixL + mixR);
                    const float driven = fastTanh(mono * 1.5f);

                    const float cut = vBaseCut + cutSpan * v.envVal;
                    const float flt1 = v.f1.processLowpass(driven, cut, 0.54f, sampleRate);
                    const float flt2 = v.f2.processLowpass(flt1, cut, q, sampleRate);

                    const float side = (mixL - mixR) * cut * invCutDenom;
                    const float amp = v.envVal * velGain;
                    dstL[s] += (flt2 + side) * amp;
                    dstR[s] += (flt2 - side) * amp;
                }
            }

            offset += nFrames;
        }
    }
};

// ---------------- Organ Tonewheel Engine (B3 / Vox / Farf / Pipe 1 / Pipe 2 / Bass) ----------------

enum class OrganModel { B3 = 0, Vox = 1, Farf = 2, Pipe1 = 3, Pipe2 = 4, Bass = 5 };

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

struct OrganEngine {
    std::array<std::array<int, 9>, 2> bars = {{
        {{8, 8, 8, 0, 0, 0, 0, 0, 0}},
        {{8, 3, 8, 0, 0, 0, 0, 0, 0}}
    }};
    std::array<OrganModel, 2> models = {OrganModel::B3, OrganModel::B3};
    std::array<float, 2> manualGains = {1.0f, 1.0f};

    bool percOn = false;
    bool percThird = false;
    bool percFast = false;
    int vibMode = 0;
    float drive = 0.3f;
    int rotaryMode = 0;

    std::array<OrganVoice, 32> voices{};
    uint32_t rng = 0x12345678u;

    double vibLfoPhase = 0.0;
    std::array<float, 1024> vibBuf{};
    int vibWrite = 0;

    double hornPhase = 0.0;
    double drumPhase = 0.0;
    float hornFreq = 0.83f;
    float drumFreq = 0.67f;

    float lpState1 = 0.0f;
    float lpState2 = 0.0f;

    static constexpr int kWheelOffset[9] = {-12, 7, 0, 12, 19, 24, 28, 31, 36};
    static constexpr double kHarmRatio[9] = {0.5, 1.5, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 8.0};

    inline float nextNoise() {
        rng = rng * 1664525u + 1013904223u;
        return (static_cast<int32_t>(rng) / 2147483648.0f);
    }

    void recomputeGainsForVoice(OrganVoice &v, bool studioMode) {
        const auto &b = bars[v.manual];
        const OrganModel m = models[v.manual];
        const float leak = (studioMode && m == OrganModel::B3) ? std::pow(10.0f, -50.0f / 20.0f) : 0.0f;
        for (int i = 0; i < 9; ++i) {
            int lvl = b[i];
            if (m == OrganModel::Bass) {
                // Bass model emphasizes 16' (sub) and 8' fundamentals
                if (i == 0 && lvl == 0) lvl = 8;
                if (i == 2 && lvl == 0) lvl = 6;
            }
            if (percOn && m == OrganModel::B3 && i == 8) lvl = 0;
            const float amp = lvl > 0 ? std::pow(10.0f, ((lvl - 8) * 3.0f) / 20.0f) : 0.0f;
            v.gains[i] = amp + leak;
        }
    }

    void recomputeAllGains(bool studioMode) {
        for (auto &v : voices) {
            if (v.active) recomputeGainsForVoice(v, studioMode);
        }
    }

    void noteOn(int manual, int note, bool studioMode) {
        manual = (manual != 0) ? 1 : 0;
        bool anyHeld = false;
        const int maxVoices = studioMode ? 32 : 24;
        int activeCount = 0;
        OrganVoice *freeSlot = nullptr;
        OrganVoice *releasingSlot = nullptr;

        for (int idx = 0; idx < maxVoices; ++idx) {
            auto &v = voices[idx];
            if (v.active) {
                activeCount++;
                if (!v.releasing) {
                    anyHeld = true;
                    if (v.manual == manual && v.note == note) return;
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
        OrganVoice *slot = freeSlot ? freeSlot : (releasingSlot ? releasingSlot : &voices[0]);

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
        recomputeGainsForVoice(*slot, studioMode);

        if (percOn && !anyHeld) {
            slot->percActive = true;
            slot->percFreq = baseHz * (percThird ? 3.0 : 2.0);
            slot->percPhase = 0.0;
            slot->percEnv = 0.85f;
        } else {
            slot->percActive = false;
        }
    }

    void noteOff(int manual, int note) {
        manual = (manual != 0) ? 1 : 0;
        for (auto &v : voices) {
            if (v.active && v.manual == manual && v.note == note) {
                v.releasing = true;
            }
        }
    }

    void allOff() {
        for (auto &v : voices) {
            if (v.active) v.releasing = true;
        }
    }

    void renderSplit(float *organOutL, float *organOutR, float *rotaryOutL, float *rotaryOutR, int frames, double sampleRate, float sectionGain, bool splitRotary) {
        if (sectionGain <= 0.0001f) return;
        bool anyVoice = false;
        for (const auto &v : voices) {
            if (v.active) { anyVoice = true; break; }
        }
        if (!anyVoice) return;

        const float atkStep = 1.0f / std::max(1.0f, 0.004f * static_cast<float>(sampleRate));
        const float relCoeff = std::exp(-1.0f / std::max(1.0f, 0.006f * static_cast<float>(sampleRate)));
        const float clickDecay = std::exp(-1.0f / std::max(1.0f, 0.002f * static_cast<float>(sampleRate)));
        const float percDecay = std::exp(-1.0f / std::max(1.0f, (percFast ? 0.08f : 0.28f) * static_cast<float>(sampleRate)));
        const float percDropGain = (percOn && models[0] == OrganModel::B3) ? 0.707f : 1.0f;
        const float driveGain = 1.25f + drive * 6.5f;
        const float driveNorm = 1.0f / std::max(0.5f, fastTanh(driveGain));

        const float targetHorn = rotaryMode == 2 ? 6.75f : 0.83f;
        const float targetDrum = rotaryMode == 2 ? 5.90f : 0.67f;
        const float hornRamp = 1.0f / std::max(1.0f, (rotaryMode == 2 ? 0.45f : 0.75f) * static_cast<float>(sampleRate));
        const float drumRamp = 1.0f / std::max(1.0f, (rotaryMode == 2 ? 1.50f : 1.80f) * static_cast<float>(sampleRate));
        const float xoAlpha = 1.0f - std::exp(-kTwoPi * 800.0f / static_cast<float>(sampleRate));

        constexpr int kChunk = 256;
        float dryBuf[kChunk];
        const double invSR = 1.0 / sampleRate;

        int offset = 0;
        while (offset < frames) {
            const int nFrames = std::min(kChunk, frames - offset);
            std::memset(dryBuf, 0, sizeof(float) * static_cast<size_t>(nFrames));

            for (auto &v : voices) {
                if (!v.active) continue;

                const OrganModel m = models[v.manual];
                const float mGain = manualGains[v.manual] * 0.22f;
                const double percInc = v.percFreq * invSR;
                double barIncs[9];
                for (int i = 0; i < 9; ++i) {
                    barIncs[i] = v.freqs[i] * invSR;
                }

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

                        float oscOut = kSineTable.lookup(ph);
                        if (m == OrganModel::Vox) {
                            oscOut = fastTanh(oscOut * 2.4f) * 0.75f;
                        } else if (m == OrganModel::Farf) {
                            double ph2 = ph * 2.0;
                            ph2 -= std::floor(ph2);
                            double ph3 = ph * 3.0;
                            ph3 -= std::floor(ph3);
                            oscOut = (oscOut + 0.45f * kSineTable.lookup(ph2) + 0.25f * kSineTable.lookup(ph3)) * 0.65f;
                        } else if (m == OrganModel::Pipe1) {
                            // Pipe 1: Church Pipe Flute/Principal with sweet octave overtone
                            double ph2 = ph * 2.0;
                            ph2 -= std::floor(ph2);
                            oscOut = (oscOut * 0.82f + 0.18f * kSineTable.lookup(ph2));
                        } else if (m == OrganModel::Pipe2) {
                            // Pipe 2: Rich Reed / Tutti cathedral organ with bright upper odd harmonics
                            double ph3 = ph * 3.0;
                            ph3 -= std::floor(ph3);
                            double ph5 = ph * 5.0;
                            ph5 -= std::floor(ph5);
                            oscOut = (oscOut * 0.68f + 0.22f * kSineTable.lookup(ph3) + 0.10f * kSineTable.lookup(ph5));
                        } else if (m == OrganModel::Bass) {
                            // B3 Bass: Warm fundamental saturation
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
                        voiceOut += kSineTable.lookup(v.percPhase) * v.percEnv * 0.22f;
                        v.percEnv *= percDecay;
                        if (v.percEnv < 1e-4f) v.percActive = false;
                    }

                    dryBuf[s] += voiceOut;
                }
            }

            float *orgL = organOutL ? (organOutL + offset) : nullptr;
            float *orgR = organOutR ? (organOutR + offset) : nullptr;
            float *rotL = rotaryOutL ? (rotaryOutL + offset) : nullptr;
            float *rotR = rotaryOutR ? (rotaryOutR + offset) : nullptr;

            for (int s = 0; s < nFrames; ++s) {
                float drySample = dryBuf[s] * percDropGain;

                vibBuf[vibWrite] = drySample;
                if (vibMode > 0) {
                    vibLfoPhase += 6.9 * invSR;
                    if (vibLfoPhase >= 1.0) vibLfoPhase -= 1.0;
                    const double modSamples = (0.0012 + 0.00042 * kSineTable.lookup(vibLfoPhase)) * sampleRate;
                    const int dInt = static_cast<int>(modSamples);
                    const float frac = static_cast<float>(modSamples - dInt);
                    const int idx0 = (vibWrite - dInt + 1024) & 1023;
                    const int idx1 = (idx0 - 1 + 1024) & 1023;
                    const float delayed = vibBuf[idx0] * (1.0f - frac) + vibBuf[idx1] * frac;
                    drySample = (vibMode == 1) ? delayed : (0.65f * drySample + 0.65f * delayed);
                }
                vibWrite = (vibWrite + 1) & 1023;

                const float preamped = fastTanh((drySample - 0.025f * drySample * drySample) * driveGain) * driveNorm;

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

                    const float hSin = kSineTable.lookup(hornPhase);
                    const float dSin = kSineTable.lookup(drumPhase);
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
};

// ---------------- Test Chime Synthesizer ----------------

struct TestChime {
    bool active = false;
    int pos = 0;

    void trigger() {
        pos = 0;
        active = true;
    }

    void render(float *outL, float *outR, int frames, double sampleRate) {
        if (!active) return;
        static constexpr double kNotesHz[3] = {523.25, 659.25, 783.99};
        const int sr = static_cast<int>(sampleRate);
        const int totalSamples = static_cast<int>(1.1 * sampleRate);

        for (int s = 0; s < frames; ++s) {
            if (pos >= totalSamples) {
                active = false;
                break;
            }
            float mix = 0.0f;
            for (int n = 0; n < 3; ++n) {
                const int start = static_cast<int>(n * 0.08 * sr);
                if (pos >= start) {
                    const double t = static_cast<double>(pos - start) / sampleRate;
                    if (t < 0.9) {
                        const double env = (t < 0.02 ? (t / 0.02) : std::exp(-(t - 0.02) / 0.22));
                        const double p = std::fmod(t * kNotesHz[n], 1.0);
                        const double tri = 1.0 - 4.0 * std::fabs(std::round(p - 0.25) - (p - 0.25));
                        mix += static_cast<float>(tri * env * 0.18);
                    }
                }
            }
            outL[s] += mix;
            outR[s] += mix;
            pos++;
        }
    }
};

// ---------------- Continuous Ambient Drone Pad ----------------

struct ContinuousPadEngine {
    struct Slot {
        bool active = false;
        bool releasing = false;
        int key = 0;
        int octave = 0;
        float env = 0.0f;
        double phases[6] = {};
        double lfoPhase = 0.0;
        double audioPos = 0.0;
        SVFStage fL;
        SVFStage fR;

        void start(int k, int oct) {
            active = true;
            releasing = false;
            key = std::max(0, std::min(11, k));
            octave = (oct != 0) ? 1 : 0;
            env = 0.0f;
            audioPos = 0.0;
            lfoPhase = 0.12 * static_cast<double>(key);
            fL.reset();
            fR.reset();
            for (int i = 0; i < 6; ++i) {
                phases[i] = std::fmod(0.173 * static_cast<double>(i) + 0.061 * static_cast<double>(key), 1.0);
            }
        }
    };

    bool playing = false;
    int currentKey = 0;
    int currentOctave = 0;
    int activeSlot = 0;
    std::array<Slot, 2> slots{};

    bool useCustomAudio = false;
    double customAudioSR = 44100.0;
    std::vector<float> customL;
    std::vector<float> customR;

    void swapCustomAudio(std::vector<float> &nextL, std::vector<float> &nextR, double sr) {
        customL.swap(nextL);
        customR.swap(nextR);
        customAudioSR = sr > 0.0 ? sr : 44100.0;
        useCustomAudio = !customL.empty() && customL.size() == customR.size();
        for (auto &s : slots) {
            s.audioPos = 0.0;
        }
    }

    void clearCustomAudio(std::vector<float> &oldL, std::vector<float> &oldR) {
        useCustomAudio = false;
        oldL.swap(customL);
        oldR.swap(customR);
        customL.clear();
        customR.clear();
    }

    void setState(bool shouldPlay, int key, int octave) {
        const int k = std::max(0, std::min(11, key));
        const int oct = (octave != 0) ? 1 : 0;
        if (!shouldPlay) {
            playing = false;
            for (auto &s : slots) {
                if (s.active) s.releasing = true;
            }
            return;
        }
        if (playing && slots[activeSlot].active && !slots[activeSlot].releasing && currentKey == k && currentOctave == oct) {
            return;
        }
        if (slots[activeSlot].active) {
            slots[activeSlot].releasing = true;
        }
        activeSlot = 1 - activeSlot;
        playing = true;
        currentKey = k;
        currentOctave = oct;
        slots[activeSlot].start(k, oct);
    }

    static inline float warmWave(double ph) {
        // Blended fundamental + soft even/odd warmth without harsh buzz
        const float s1 = kSineTable.lookup(ph);
        double ph2 = ph * 2.0;
        if (ph2 >= 1.0) ph2 -= std::floor(ph2);
        const float s2 = kSineTable.lookup(ph2);
        const float tri = 1.0f - 4.0f * static_cast<float>(std::fabs(std::round(ph - 0.25) - (ph - 0.25)));
        return 0.55f * s1 + 0.25f * tri + 0.14f * s2;
    }

    void render(float *outL, float *outR, int frames, double sampleRate) {
        if (!slots[0].active && !slots[1].active) return;

        const double invSR = 1.0 / sampleRate;
        const float atkStep = 1.0f / std::max(1.0f, (useCustomAudio ? 0.25f : 0.75f) * static_cast<float>(sampleRate));
        const float relCoeff = std::exp(-1.0f / std::max(1.0f, (useCustomAudio ? 0.25f : 0.48f) * static_cast<float>(sampleRate)));

        if (useCustomAudio && !customL.empty()) {
            const size_t total = customL.size();
            const double lenD = static_cast<double>(total);
            const size_t xfade = (total > 8192) ? std::min<size_t>(2048, total / 8) : 0;
            const double xfadeStart = static_cast<double>(total - xfade);

            for (auto &sl : slots) {
                if (!sl.active) continue;
                const double semis = static_cast<double>(sl.key + sl.octave * 12);
                const double step = std::pow(2.0, semis / 12.0) * (customAudioSR / sampleRate);

                for (int s = 0; s < frames; ++s) {
                    if (!sl.releasing) {
                        sl.env = std::min(1.0f, sl.env + atkStep);
                    } else {
                        sl.env *= relCoeff;
                        if (sl.env < 1e-4f) {
                            sl.active = false;
                            break;
                        }
                    }

                    double pos = sl.audioPos;
                    while (pos >= lenD) pos -= lenD;
                    if (pos < 0.0) pos = 0.0;
                    size_t i0 = static_cast<size_t>(pos);
                    if (i0 >= total) i0 = 0;
                    size_t i1 = i0 + 1;
                    if (i1 >= total) i1 = 0;
                    const float frac = static_cast<float>(pos - static_cast<double>(i0));
                    float smpL = customL[i0] + (customL[i1] - customL[i0]) * frac;
                    float smpR = customR[i0] + (customR[i1] - customR[i0]) * frac;

                    if (xfade > 0 && pos >= xfadeStart) {
                        const float t = clampf(static_cast<float>((pos - xfadeStart) / static_cast<double>(xfade)), 0.0f, 1.0f);
                        const double headPos = pos - xfadeStart;
                        size_t h0 = static_cast<size_t>(headPos);
                        if (h0 >= total) h0 = 0;
                        size_t h1 = h0 + 1;
                        if (h1 >= total) h1 = 0;
                        const float hFrac = static_cast<float>(headPos - static_cast<double>(h0));
                        const float headL = customL[h0] + (customL[h1] - customL[h0]) * hFrac;
                        const float headR = customR[h0] + (customR[h1] - customR[h0]) * hFrac;
                        smpL = smpL * (1.0f - t) + headL * t;
                        smpR = smpR * (1.0f - t) + headR * t;
                    }

                    sl.audioPos = pos + step;
                    while (sl.audioPos >= lenD) sl.audioPos -= lenD;

                    const float e = sl.env * sl.env * (3.0f - 2.0f * sl.env);
                    const float gain = e * 0.85f;
                    outL[s] += smpL * gain;
                    outR[s] += smpR * gain;
                }
            }
            return;
        }

        const double lfoInc = 0.085 * invSR;
        static constexpr double kDetuneMinus8 = 0.9953898; // 2^(-8/1200)
        static constexpr double kDetunePlus8 = 1.0046315;  // 2^(+8/1200)
        static constexpr double kDetuneMinus5 = 0.9971160; // 2^(-5/1200)
        static constexpr double kDetunePlus5 = 1.0028924;  // 2^(+5/1200)

        for (auto &sl : slots) {
            if (!sl.active) continue;

            const double rootHz = midiToHz(36 + sl.key + (sl.octave * 12)); // C2..B2 (ou C3..B3 com +1)
            const double incs[6] = {
                rootHz * invSR,
                (rootHz * 2.0 * kDetuneMinus8) * invSR,
                (rootHz * 2.0 * kDetunePlus8) * invSR,
                (rootHz * 3.0 * kDetuneMinus5) * invSR,
                (rootHz * 3.0 * kDetunePlus5) * invSR,
                (rootHz * 4.0) * invSR
            };

            for (int s = 0; s < frames; ++s) {
                if (!sl.releasing) {
                    sl.env = std::min(1.0f, sl.env + atkStep);
                } else {
                    sl.env *= relCoeff;
                    if (sl.env < 1e-4f) {
                        sl.active = false;
                        break;
                    }
                }

                for (int i = 0; i < 6; ++i) {
                    double ph = sl.phases[i] + incs[i];
                    if (ph >= 1.0) ph -= std::floor(ph);
                    sl.phases[i] = ph;
                }

                sl.lfoPhase += lfoInc;
                if (sl.lfoPhase >= 1.0) sl.lfoPhase -= 1.0;
                const float lfo = kSineTable.lookup(sl.lfoPhase);

                const float sub = kSineTable.lookup(sl.phases[0]) * 0.42f;
                const float octL = warmWave(sl.phases[1]);
                const float octR = warmWave(sl.phases[2]);
                const float fifthL = warmWave(sl.phases[3]);
                const float fifthR = warmWave(sl.phases[4]);
                const float air = kSineTable.lookup(sl.phases[5]) * 0.14f;

                const float rawL = sub + 0.34f * octL + 0.12f * octR + 0.22f * fifthL + 0.08f * fifthR + air;
                const float rawR = sub + 0.34f * octR + 0.12f * octL + 0.22f * fifthR + 0.08f * fifthL + air;

                const float cutoff = 820.0f + 260.0f * lfo;
                const float fltL = sl.fL.processLowpass(rawL, cutoff, 0.72f, sampleRate);
                const float fltR = sl.fR.processLowpass(rawR, cutoff, 0.72f, sampleRate);

                // Smooth S-curve envelope
                const float e = sl.env * sl.env * (3.0f - 2.0f * sl.env);
                const float gain = e * 0.28f;
                outL[s] += fltL * gain;
                outR[s] += fltR * gain;
            }
        }
    }
};

} // namespace

// ---------------- WorkestraChannelRouterAU (2-in -> N-out Multi-Channel Router) ----------------

@implementation WorkestraChannelRouterAU {
    AUAudioUnitBus *_inputBus;
    AUAudioUnitBus *_outputBus;
    AUAudioUnitBusArray *_inputBusArray;
    AUAudioUnitBusArray *_outputBusArray;
    std::vector<float> _scratchL;
    std::vector<float> _scratchR;
}

+ (AudioComponentDescription)componentDescription {
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Effect;
    desc.componentSubType = 'WChR';
    desc.componentManufacturer = 'Amos';
    desc.componentFlags = 0;
    desc.componentFlagsMask = 0;
    return desc;
}

+ (void)registerIfNeeded {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        AudioComponentDescription desc = [self componentDescription];
        [AUAudioUnit registerSubclass:WorkestraChannelRouterAU.class
               asComponentDescription:desc
                                 name:@"WorkestraChannelRouter"
                              version:1];
    });
}

- (instancetype)initWithComponentDescription:(AudioComponentDescription)componentDescription
                                     options:(AudioComponentInstantiationOptions)options
                                       error:(NSError * _Nullable * _Nullable)outError {
    self = [super initWithComponentDescription:componentDescription options:options error:outError];
    if (self) {
        _targetLeftChannel = 0;
        _targetRightChannel = 1;
        _monoSum = NO;
        _muted = NO;
        _outputChannelMask = 0xFFFFFFFFu;
        self.maximumFramesToRender = 4096;

        AVAudioFormat *inFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:44100.0 channels:2];
        AVAudioFormat *outFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:44100.0 channels:2];
        _inputBus = [[AUAudioUnitBus alloc] initWithFormat:inFmt error:outError];
        _outputBus = [[AUAudioUnitBus alloc] initWithFormat:outFmt error:outError];
        _outputBus.maximumChannelCount = 32;
        _inputBus.maximumChannelCount = 2;

        _inputBusArray = [[AUAudioUnitBusArray alloc] initWithAudioUnit:self busType:AUAudioUnitBusTypeInput busses:@[_inputBus]];
        _outputBusArray = [[AUAudioUnitBusArray alloc] initWithAudioUnit:self busType:AUAudioUnitBusTypeOutput busses:@[_outputBus]];
    }
    return self;
}

- (AUAudioUnitBusArray *)inputBusses {
    return _inputBusArray;
}

- (AUAudioUnitBusArray *)outputBusses {
    return _outputBusArray;
}

- (BOOL)allocateRenderResourcesAndReturnError:(NSError **)outError {
    if (![super allocateRenderResourcesAndReturnError:outError]) {
        return NO;
    }
    size_t maxF = static_cast<size_t>(std::max<AUAudioFrameCount>(4096, self.maximumFramesToRender));
    _scratchL.assign(maxF, 0.0f);
    _scratchR.assign(maxF, 0.0f);
    return YES;
}

- (void)deallocateRenderResources {
    [super deallocateRenderResources];
}

- (AUInternalRenderBlock)internalRenderBlock {
    __weak WorkestraChannelRouterAU *weakSelf = self;
    return ^AUAudioUnitStatus(AudioUnitRenderActionFlags *actionFlags,
                              const AudioTimeStamp *timestamp,
                              AVAudioFrameCount frameCount,
                              NSInteger outputBusNumber,
                              AudioBufferList *outputData,
                              const AURenderEvent *realtimeEventListHead,
                              AURenderPullInputBlock pullInputBlock) {
        WorkestraChannelRouterAU *strongSelf = weakSelf;
        const int outBufs = static_cast<int>(outputData->mNumberBuffers);
        for (int b = 0; b < outBufs; ++b) {
            if (outputData->mBuffers[b].mData) {
                std::memset(outputData->mBuffers[b].mData, 0, sizeof(float) * frameCount);
            }
        }
        if (!strongSelf || !pullInputBlock || frameCount == 0) {
            return noErr;
        }

        const size_t nFrames = static_cast<size_t>(frameCount);
        if (nFrames > strongSelf->_scratchL.size()) {
            return noErr;
        }

        struct {
            UInt32 mNumberBuffers;
            AudioBuffer mBuffers[2];
        } inABL;
        inABL.mNumberBuffers = 2;
        inABL.mBuffers[0].mNumberChannels = 1;
        inABL.mBuffers[0].mDataByteSize = frameCount * sizeof(float);
        inABL.mBuffers[0].mData = strongSelf->_scratchL.data();
        inABL.mBuffers[1].mNumberChannels = 1;
        inABL.mBuffers[1].mDataByteSize = frameCount * sizeof(float);
        inABL.mBuffers[1].mData = strongSelf->_scratchR.data();

        AudioUnitRenderActionFlags pullFlags = 0;
        AUAudioUnitStatus st = pullInputBlock(&pullFlags, timestamp, frameCount, 0, reinterpret_cast<AudioBufferList *>(&inABL));
        if (st != noErr) {
            return st;
        }

        if (strongSelf->_muted) {
            return noErr;
        }

        const float *inL = strongSelf->_scratchL.data();
        const float *inR = strongSelf->_scratchR.data();
        const int chL = strongSelf->_targetLeftChannel;
        const int chR = strongSelf->_targetRightChannel;
        const BOOL mono = strongSelf->_monoSum;
        const uint32_t mask = strongSelf->_outputChannelMask;

        if (mono) {
            if (chL >= 0 && chL < outBufs && (mask & (1u << std::min(31, chL)))) {
                float *dst = static_cast<float *>(outputData->mBuffers[chL].mData);
                if (dst) {
                    for (size_t i = 0; i < nFrames; ++i) {
                        dst[i] = 0.5f * (inL[i] + inR[i]);
                    }
                }
            }
        } else {
            if (chL >= 0 && chL < outBufs && (mask & (1u << std::min(31, chL)))) {
                float *dstL = static_cast<float *>(outputData->mBuffers[chL].mData);
                if (dstL) std::memcpy(dstL, inL, sizeof(float) * nFrames);
            }
            if (chR >= 0 && chR < outBufs && chR != chL && (mask & (1u << std::min(31, chR)))) {
                float *dstR = static_cast<float *>(outputData->mBuffers[chR].mData);
                if (dstR) std::memcpy(dstR, inR, sizeof(float) * nFrames);
            } else if (chR >= 0 && chR < outBufs && chR == chL && (mask & (1u << std::min(31, chR)))) {
                float *dstSame = static_cast<float *>(outputData->mBuffers[chL].mData);
                if (dstSame) {
                    for (size_t i = 0; i < nFrames; ++i) {
                        dstSame[i] = 0.5f * (inL[i] + inR[i]);
                    }
                }
            }
        }
        return noErr;
    };
}

@end

// ---------------- WorkestraNativeDSP Implementation ----------------

struct DspBusRoute {
    int leftCh = 0;
    int rightCh = 1;
    bool mono = false;
    bool muted = false;
};

enum class DspCmdType : uint8_t {
    SectionLevel = 0,
    LayerLevel,
    PerfModeStudio,
    SynthParam,
    SynthNoteOn,
    SynthNoteOff,
    SynthSustain,
    SynthBend,
    SynthMod,
    SynthAllOff,
    OrganBar,
    OrganModel,
    OrganPerc,
    OrganVib,
    OrganDrive,
    OrganRotary,
    OrganNoteOn,
    OrganNoteOff,
    OrganAllOff,
    TriggerChime,
    ContPadState,
    Sf2SelectPreset,
    Sf2NoteOn,
    Sf2NoteOff,
    Sf2Sustain,
    Sf2Bend,
    Sf2Mod,
    Sf2AllOff,
    FxParam
};

struct DspCmd {
    DspCmdType type = DspCmdType::TriggerChime;
    int i0 = 0;
    int i1 = 0;
    int i2 = 0;
    float f0 = 0.0f;
    bool b0 = false;
    bool b1 = false;
    bool b2 = false;
    char s0[24]{};
    char s1[16]{};
    char s2[16]{};
};

static inline void copyFixedStr(char *dst, size_t dstCap, NSString * _Nullable src) {
    if (!dst || dstCap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    const char *utf8 = [src UTF8String];
    if (!utf8) return;
    std::strncpy(dst, utf8, dstCap - 1);
    dst[dstCap - 1] = '\0';
}

@implementation WorkestraNativeDSP {
    os_unfair_lock _lock;
    os_unfair_lock _cmdProducerLock;
    static constexpr uint32_t kCmdCapacity = 2048u;
    std::array<DspCmd, kCmdCapacity> _cmdRing;
    std::atomic<uint32_t> _cmdWrite;
    std::atomic<uint32_t> _cmdRead;
    std::array<std::atomic<bool>, nord::kNumSf2Sections> _slotLoadedFlags;
    double _sampleRate;
    bool _studioMode;
    float _synthSectionLevel;
    float _organSectionLevel;
    float _targetSynthSectionLevel;
    float _targetOrganSectionLevel;
    SynthLayerEngine _synthA;
    SynthLayerEngine _synthB;
    OrganEngine _organ;
    TestChime _chime;
    ContinuousPadEngine _contPad;
    DspBusRoute _routeOrgan;
    DspBusRoute _routeRotary;
    DspBusRoute _routeSynthA;
    DspBusRoute _routeSynthB;
    uint32_t _outputChannelMask;
    std::vector<float> _bufSynthAL;
    std::vector<float> _bufSynthAR;
    std::vector<float> _bufSynthBL;
    std::vector<float> _bufSynthBR;
    std::vector<float> _bufOrganL;
    std::vector<float> _bufOrganR;
    std::vector<float> _bufRotaryL;
    std::vector<float> _bufRotaryR;
    std::vector<float> _bufPadL;
    std::vector<float> _bufPadR;
    std::vector<float> _bufChimeL;
    std::vector<float> _bufChimeR;
    std::atomic<float> _meterPeak;
    std::atomic<float> _dspCpuLoad;
    mach_timebase_info_data_t _timebaseInfo;
    os_unfair_lock _cpuStatLock;
    uint64_t _lastWallTicks;
    uint64_t _lastCpuUs;
    nord::NativeBankLoader _bankLoader;
    nord::Sf2VoicePool _sf2Pool;
    std::array<NativeBankSlot, nord::kNumSf2Sections> _bankSlots;
    float _pianoSectionLevel;
    float _stringsSectionLevel;
    float _targetPianoSectionLevel;
    float _targetStringsSectionLevel;
    float _pianoLayerLevelA;
    float _pianoLayerLevelB;
    float _synthLayerLevelA;
    float _synthLayerLevelB;
    float _stringsLayerLevelA;
    float _stringsLayerLevelB;
    float _targetPianoLayerLevelA;
    float _targetPianoLayerLevelB;
    float _targetSynthLayerLevelA;
    float _targetSynthLayerLevelB;
    float _targetStringsLayerLevelA;
    float _targetStringsLayerLevelB;
    DspBusRoute _routePianoA;
    DspBusRoute _routePianoB;
    DspBusRoute _routeStrings;
    std::vector<float> _bufSf2OrganL;
    std::vector<float> _bufSf2OrganR;
    std::vector<float> _bufSf2PianoAL;
    std::vector<float> _bufSf2PianoAR;
    std::vector<float> _bufSf2PianoBL;
    std::vector<float> _bufSf2PianoBR;
    std::vector<float> _bufSf2SynthAL;
    std::vector<float> _bufSf2SynthAR;
    std::vector<float> _bufSf2SynthBL;
    std::vector<float> _bufSf2SynthBR;
    std::vector<float> _bufSf2StringsL;
    std::vector<float> _bufSf2StringsR;
    std::vector<float> _bufSf2StringsBL;
    std::vector<float> _bufSf2StringsBR;
    nord::MasterFxChain _fx;
    std::vector<float> _bufModSendL;
    std::vector<float> _bufModSendR;
    std::vector<float> _bufFxMixL;
    std::vector<float> _bufFxMixR;
    std::vector<float> _bufFxDryL;
    std::vector<float> _bufFxDryR;
}

- (instancetype)initWithSampleRate:(double)sampleRate {
    self = [super init];
    if (self) {
        _lock = OS_UNFAIR_LOCK_INIT;
        _cmdProducerLock = OS_UNFAIR_LOCK_INIT;
        _cmdWrite.store(0u, std::memory_order_relaxed);
        _cmdRead.store(0u, std::memory_order_relaxed);
        for (auto &f : _slotLoadedFlags) f.store(false, std::memory_order_relaxed);
        _sampleRate = sampleRate > 0 ? sampleRate : 44100.0;
        _studioMode = false;
        _synthSectionLevel = 1.056f;
        _organSectionLevel = 1.056f;
        _targetSynthSectionLevel = 1.056f;
        _targetOrganSectionLevel = 1.056f;
        _outputChannelMask = 0xFFFFFFFFu;
        constexpr size_t kMaxScratch = 4096;
        _bufSynthAL.assign(kMaxScratch, 0.0f);
        _bufSynthAR.assign(kMaxScratch, 0.0f);
        _bufSynthBL.assign(kMaxScratch, 0.0f);
        _bufSynthBR.assign(kMaxScratch, 0.0f);
        _bufOrganL.assign(kMaxScratch, 0.0f);
        _bufOrganR.assign(kMaxScratch, 0.0f);
        _bufRotaryL.assign(kMaxScratch, 0.0f);
        _bufRotaryR.assign(kMaxScratch, 0.0f);
        _bufPadL.assign(kMaxScratch, 0.0f);
        _bufPadR.assign(kMaxScratch, 0.0f);
        _bufChimeL.assign(kMaxScratch, 0.0f);
        _bufChimeR.assign(kMaxScratch, 0.0f);
        _meterPeak.store(0.0f, std::memory_order_relaxed);
        _dspCpuLoad.store(0.0f, std::memory_order_relaxed);
        mach_timebase_info(&_timebaseInfo);
        if (_timebaseInfo.denom == 0) {
            _timebaseInfo.numer = 1;
            _timebaseInfo.denom = 1;
        }
        _cpuStatLock = OS_UNFAIR_LOCK_INIT;
        _lastWallTicks = mach_absolute_time();
        struct rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            _lastCpuUs = static_cast<uint64_t>(ru.ru_utime.tv_sec) * 1000000ULL + static_cast<uint64_t>(ru.ru_utime.tv_usec)
                       + static_cast<uint64_t>(ru.ru_stime.tv_sec) * 1000000ULL + static_cast<uint64_t>(ru.ru_stime.tv_usec);
        } else {
            _lastCpuUs = 0;
        }

        // Match defaults in js/audio.js
        _synthA.params = {SynthOscType::Sawtooth, 0.3f, 0.55f, 0.2f, 0.4f, 0.05f, 0.4f, 0.7f, 0.3f, 0.0f, 0.0f, 1.0f};
        _synthB.params = {SynthOscType::Supersaw, 0.4f, 0.45f, 0.1f, 0.2f, 0.3f, 0.5f, 0.8f, 0.5f, 0.0f, 0.0f, 1.0f};

        _pianoSectionLevel = 1.056f;
        _stringsSectionLevel = 1.056f;
        _targetPianoSectionLevel = 1.056f;
        _targetStringsSectionLevel = 1.056f;
        _pianoLayerLevelA = 1.0f;
        _pianoLayerLevelB = 1.0f;
        _synthLayerLevelA = 1.0f;
        _synthLayerLevelB = 1.0f;
        _stringsLayerLevelA = 1.0f;
        _stringsLayerLevelB = 1.0f;
        _targetPianoLayerLevelA = 1.0f;
        _targetPianoLayerLevelB = 1.0f;
        _targetSynthLayerLevelA = 1.0f;
        _targetSynthLayerLevelB = 1.0f;
        _targetStringsLayerLevelA = 1.0f;
        _targetStringsLayerLevelB = 1.0f;
        _bufSf2OrganL.assign(kMaxScratch, 0.0f);
        _bufSf2OrganR.assign(kMaxScratch, 0.0f);
        _bufSf2PianoAL.assign(kMaxScratch, 0.0f);
        _bufSf2PianoAR.assign(kMaxScratch, 0.0f);
        _bufSf2PianoBL.assign(kMaxScratch, 0.0f);
        _bufSf2PianoBR.assign(kMaxScratch, 0.0f);
        _bufSf2SynthAL.assign(kMaxScratch, 0.0f);
        _bufSf2SynthAR.assign(kMaxScratch, 0.0f);
        _bufSf2SynthBL.assign(kMaxScratch, 0.0f);
        _bufSf2SynthBR.assign(kMaxScratch, 0.0f);
        _bufSf2StringsL.assign(kMaxScratch, 0.0f);
        _bufSf2StringsR.assign(kMaxScratch, 0.0f);
        _bufSf2StringsBL.assign(kMaxScratch, 0.0f);
        _bufSf2StringsBR.assign(kMaxScratch, 0.0f);
        _bufModSendL.assign(kMaxScratch, 0.0f);
        _bufModSendR.assign(kMaxScratch, 0.0f);
        _bufFxMixL.assign(kMaxScratch, 0.0f);
        _bufFxMixR.assign(kMaxScratch, 0.0f);
        _bufFxDryL.assign(kMaxScratch, 0.0f);
        _bufFxDryR.assign(kMaxScratch, 0.0f);
        _fx.prepare(_sampleRate);
        _sf2Pool.reset();
        _sf2Pool.setMaxActiveVoices(80);
        _bankLoader.setAudioFileDecoder(decodeAudioFileWithCoreAudio);
    }
    return self;
}

- (void)pushCmd:(const DspCmd&)cmd {
    os_unfair_lock_lock(&_cmdProducerLock);
    const uint32_t w = _cmdWrite.load(std::memory_order_relaxed);
    const uint32_t r = _cmdRead.load(std::memory_order_acquire);
    if (static_cast<uint32_t>(w - r) < kCmdCapacity) {
        _cmdRing[w & (kCmdCapacity - 1u)] = cmd;
        _cmdWrite.store(w + 1u, std::memory_order_release);
    }
    os_unfair_lock_unlock(&_cmdProducerLock);
}

- (void)drainCmdQueueLocked {
    uint32_t r = _cmdRead.load(std::memory_order_relaxed);
    const uint32_t w = _cmdWrite.load(std::memory_order_acquire);
    while (r != w) {
        const DspCmd &cmd = _cmdRing[r & (kCmdCapacity - 1u)];
        switch (cmd.type) {
            case DspCmdType::SectionLevel:
                if (cmd.i0 == 0) _targetSynthSectionLevel = cmd.f0;
                else if (cmd.i0 == 1) _targetOrganSectionLevel = cmd.f0;
                else if (cmd.i0 == 2) _targetPianoSectionLevel = cmd.f0;
                else if (cmd.i0 == 3) _targetStringsSectionLevel = cmd.f0;
                break;

            case DspCmdType::LayerLevel:
                if (cmd.i0 == 0) {
                    if (cmd.i1 == 0) { _synthA.params.layerGain = cmd.f0; _targetSynthLayerLevelA = cmd.f0; }
                    else { _synthB.params.layerGain = cmd.f0; _targetSynthLayerLevelB = cmd.f0; }
                } else if (cmd.i0 == 1) {
                    _organ.manualGains[cmd.i1 != 0 ? 1 : 0] = cmd.f0;
                } else if (cmd.i0 == 2) {
                    if (cmd.i1 == 0) _targetPianoLayerLevelA = cmd.f0;
                    else _targetPianoLayerLevelB = cmd.f0;
                } else if (cmd.i0 == 3) {
                    if (cmd.i1 == 0) _targetStringsLayerLevelA = cmd.f0;
                    else _targetStringsLayerLevelB = cmd.f0;
                }
                break;

            case DspCmdType::PerfModeStudio:
                _studioMode = cmd.b0;
                _organ.recomputeAllGains(_studioMode);
                _sf2Pool.setMaxActiveVoices(_studioMode ? 128 : 80);
                break;

            case DspCmdType::SynthParam: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                if (std::strcmp(cmd.s0, "osc") == 0 && cmd.s1[0] != '\0') {
                    if (std::strcmp(cmd.s1, "square") == 0) eng.params.osc = SynthOscType::Square;
                    else if (std::strcmp(cmd.s1, "triangle") == 0) eng.params.osc = SynthOscType::Triangle;
                    else if (std::strcmp(cmd.s1, "super") == 0) eng.params.osc = SynthOscType::Supersaw;
                    else if (std::strcmp(cmd.s1, "sample") == 0) eng.params.osc = SynthOscType::Sample;
                    else eng.params.osc = SynthOscType::Sawtooth;
                } else if (std::strcmp(cmd.s0, "detune") == 0) eng.params.detune = cmd.f0;
                else if (std::strcmp(cmd.s0, "cutoff") == 0) eng.params.cutoff = cmd.f0;
                else if (std::strcmp(cmd.s0, "reso") == 0) eng.params.reso = cmd.f0;
                else if (std::strcmp(cmd.s0, "fenv") == 0) eng.params.fenv = cmd.f0;
                else if (std::strcmp(cmd.s0, "attack") == 0) eng.params.attack = cmd.f0;
                else if (std::strcmp(cmd.s0, "decay") == 0) eng.params.decay = cmd.f0;
                else if (std::strcmp(cmd.s0, "sustain") == 0) eng.params.sustain = cmd.f0;
                else if (std::strcmp(cmd.s0, "release") == 0) eng.params.release = cmd.f0;
                break;
            }

            case DspCmdType::SynthNoteOn: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                eng.noteOn(cmd.i1, cmd.i2, _studioMode);
                break;
            }

            case DspCmdType::SynthNoteOff: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                eng.noteOff(cmd.i1);
                break;
            }

            case DspCmdType::SynthSustain: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                eng.setSustain(cmd.b0);
                break;
            }

            case DspCmdType::SynthBend: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                eng.params.bendSemis = cmd.f0;
                break;
            }

            case DspCmdType::SynthMod: {
                SynthLayerEngine &eng = (cmd.i0 == 1) ? _synthB : _synthA;
                eng.params.modWheel = cmd.f0;
                break;
            }

            case DspCmdType::SynthAllOff:
                if (cmd.i0 < 0) {
                    _synthA.allOff();
                    _synthB.allOff();
                } else if (cmd.i0 == 1) {
                    _synthB.allOff();
                } else {
                    _synthA.allOff();
                }
                break;

            case DspCmdType::OrganBar:
                if (cmd.i1 >= 0 && cmd.i1 < 9) {
                    const int m = (cmd.i0 != 0) ? 1 : 0;
                    _organ.bars[m][cmd.i1] = std::max(0, std::min(8, cmd.i2));
                    _organ.recomputeAllGains(_studioMode);
                }
                break;

            case DspCmdType::OrganModel: {
                const int m = (cmd.i0 != 0) ? 1 : 0;
                OrganModel next = OrganModel::B3;
                if (std::strcmp(cmd.s0, "vox") == 0) next = OrganModel::Vox;
                else if (std::strcmp(cmd.s0, "farf") == 0) next = OrganModel::Farf;
                else if (std::strcmp(cmd.s0, "pipe1") == 0) next = OrganModel::Pipe1;
                else if (std::strcmp(cmd.s0, "pipe2") == 0) next = OrganModel::Pipe2;
                else if (std::strcmp(cmd.s0, "bass") == 0) next = OrganModel::Bass;
                _organ.models[m] = next;
                _organ.recomputeAllGains(_studioMode);
                break;
            }

            case DspCmdType::OrganPerc:
                _organ.percOn = cmd.b0;
                _organ.percThird = cmd.b1;
                _organ.percFast = cmd.b2;
                _organ.recomputeAllGains(_studioMode);
                break;

            case DspCmdType::OrganVib:
                _organ.vibMode = cmd.i0;
                break;

            case DspCmdType::OrganDrive:
                _organ.drive = cmd.f0;
                break;

            case DspCmdType::OrganRotary:
                _organ.rotaryMode = cmd.i0;
                break;

            case DspCmdType::OrganNoteOn:
                _organ.noteOn(cmd.i0, cmd.i1, _studioMode);
                break;

            case DspCmdType::OrganNoteOff:
                _organ.noteOff(cmd.i0, cmd.i1);
                break;

            case DspCmdType::OrganAllOff:
                _organ.allOff();
                break;

            case DspCmdType::TriggerChime:
                _chime.trigger();
                break;

            case DspCmdType::ContPadState:
                _contPad.setState(cmd.b0, cmd.i0, cmd.i1);
                break;

            case DspCmdType::Sf2SelectPreset:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _bankSlots[cmd.i0].bankNum = cmd.i1;
                    _bankSlots[cmd.i0].presetNum = cmd.i2;
                }
                break;

            case DspCmdType::Sf2NoteOn:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    const auto &st = _bankSlots[cmd.i0];
                    if (st.bank && !st.bank->empty()) {
                        _sf2Pool.triggerNote(static_cast<nord::Sf2SectionKind>(cmd.i0),
                                             st.bank, st.bankNum, st.presetNum, cmd.i1, cmd.f0);
                    }
                }
                break;

            case DspCmdType::Sf2NoteOff:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _sf2Pool.releaseNote(static_cast<nord::Sf2SectionKind>(cmd.i0), cmd.i1, _bankSlots[cmd.i0].sustainDown);
                }
                break;

            case DspCmdType::Sf2Sustain:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _bankSlots[cmd.i0].sustainDown = cmd.b0;
                    if (!cmd.b0) {
                        _sf2Pool.releaseSustained(static_cast<nord::Sf2SectionKind>(cmd.i0));
                    }
                }
                break;

            case DspCmdType::Sf2Bend:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _bankSlots[cmd.i0].bendSemis = cmd.f0;
                }
                break;

            case DspCmdType::Sf2Mod:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _bankSlots[cmd.i0].modWheel = cmd.f0;
                }
                break;

            case DspCmdType::Sf2AllOff:
                if (cmd.i0 >= 0 && cmd.i0 < static_cast<int>(nord::kNumSf2Sections)) {
                    _bankSlots[cmd.i0].sustainDown = false;
                    _sf2Pool.releaseSection(static_cast<nord::Sf2SectionKind>(cmd.i0));
                }
                break;

            case DspCmdType::FxParam: {
                const std::string p(cmd.s0);
                const std::string s(cmd.s1);
                const std::string sec(cmd.s2);
                const float v = cmd.f0;
                if (p == "bass") _fx.setBass(v);
                else if (p == "mid") _fx.setMid(v);
                else if (p == "treble") _fx.setTreble(v);
                else if (p == "comp") _fx.setComp(v);
                else if (p == "chorus") _fx.setChorus(v);
                else if (p == "delay") _fx.setDelay(v);
                else if (p == "delayTime") _fx.setDelayTime(v);
                else if (p == "delayFeedback") _fx.setDelayFeedback(v);
                else if (p == "delayMode") _fx.setDelayMode(s);
                else if (p == "reverb") _fx.setReverb(v);
                else if (p == "reverbSize") _fx.setReverbSize(v);
                else if (p == "reverbTone") _fx.setReverbTone(v);
                else if (p == "reverbType") _fx.setReverbType(s);
                else if (p == "mod1Type") _fx.setMod1Type(s);
                else if (p == "mod1Rate") _fx.setMod1Rate(v);
                else if (p == "mod1Amount") _fx.setMod1Amount(v);
                else if (p == "modSend") _fx.setModSend(nord::MasterFxChain::sectionFromName(sec), v);
                else if (p == "ampType") _fx.setAmpType(nord::MasterFxChain::sectionFromName(sec), s);
                else if (p == "ampDrive") _fx.setAmpDrive(nord::MasterFxChain::sectionFromName(sec), v);
                else if (p == "stringsCutoff") _fx.setStringsCutoff(cmd.i0, v);
                else if (p == "timbre") _fx.setPianoTimbre(cmd.i1);
                break;
            }
        }
        ++r;
    }
    _cmdRead.store(r, std::memory_order_release);
}

- (void)setSampleRate:(double)sampleRate {
    os_unfair_lock_lock(&_lock);
    _sampleRate = sampleRate > 0.0 ? sampleRate : 44100.0;
    _organ.recomputeAllGains(_studioMode);
    _fx.prepare(_sampleRate);
    os_unfair_lock_unlock(&_lock);
}

- (void)setPerfModeStudio:(BOOL)studio {
    DspCmd cmd;
    cmd.type = DspCmdType::PerfModeStudio;
    cmd.b0 = (studio == YES);
    [self pushCmd:cmd];
}

- (void)setSectionLevel:(NSString *)section value:(float)value {
    DspCmd cmd;
    cmd.type = DspCmdType::SectionLevel;
    cmd.f0 = value * value * 1.65f;
    if ([section isEqualToString:@"synth"]) cmd.i0 = 0;
    else if ([section isEqualToString:@"organ"]) cmd.i0 = 1;
    else if ([section isEqualToString:@"piano"]) cmd.i0 = 2;
    else if ([section isEqualToString:@"strings"]) cmd.i0 = 3;
    else return;
    [self pushCmd:cmd];
}

- (void)setLayerLevel:(NSString *)section layer:(NSString *)layer value:(float)value {
    const float clamped = clampf(value, 0.0f, 1.0f);
    DspCmd cmd;
    cmd.type = DspCmdType::LayerLevel;
    cmd.f0 = (clamped / 0.8f) * (clamped / 0.8f);
    cmd.i1 = [layer isEqualToString:@"B"] ? 1 : 0;
    if ([section isEqualToString:@"synth"]) cmd.i0 = 0;
    else if ([section isEqualToString:@"organ"]) cmd.i0 = 1;
    else if ([section isEqualToString:@"piano"]) cmd.i0 = 2;
    else if ([section isEqualToString:@"strings"]) cmd.i0 = 3;
    else return;
    [self pushCmd:cmd];
}

- (void)setSynthLayer:(int)layer param:(NSString *)param numberValue:(double)value stringValue:(nullable NSString *)strValue {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthParam;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.f0 = static_cast<float>(value);
    copyFixedStr(cmd.s0, sizeof(cmd.s0), param);
    copyFixedStr(cmd.s1, sizeof(cmd.s1), strValue);
    [self pushCmd:cmd];
}

- (void)synthNoteOn:(int)layer note:(int)note velocity:(int)vel {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthNoteOn;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.i1 = note;
    cmd.i2 = vel;
    [self pushCmd:cmd];
}

- (void)synthNoteOff:(int)layer note:(int)note {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthNoteOff;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.i1 = note;
    [self pushCmd:cmd];
}

- (void)synthSustain:(int)layer down:(BOOL)down {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthSustain;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.b0 = (down == YES);
    [self pushCmd:cmd];
}

- (void)synthBend:(int)layer semitones:(double)semis {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthBend;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.f0 = static_cast<float>(semis);
    [self pushCmd:cmd];
}

- (void)synthMod:(int)layer value:(double)value {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthMod;
    cmd.i0 = (layer == 1) ? 1 : 0;
    cmd.f0 = static_cast<float>(value);
    [self pushCmd:cmd];
}

- (void)synthAllOff:(int)layer {
    DspCmd cmd;
    cmd.type = DspCmdType::SynthAllOff;
    cmd.i0 = layer;
    [self pushCmd:cmd];
}

- (void)setOrganBar:(int)manual index:(int)index level:(int)level {
    if (index < 0 || index >= 9) return;
    DspCmd cmd;
    cmd.type = DspCmdType::OrganBar;
    cmd.i0 = (manual != 0) ? 1 : 0;
    cmd.i1 = index;
    cmd.i2 = level;
    [self pushCmd:cmd];
}

- (void)setOrganModel:(int)manual model:(NSString *)model {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganModel;
    cmd.i0 = (manual != 0) ? 1 : 0;
    copyFixedStr(cmd.s0, sizeof(cmd.s0), model);
    [self pushCmd:cmd];
}

- (void)setOrganPercOn:(BOOL)on third:(BOOL)third fast:(BOOL)fast {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganPerc;
    cmd.b0 = (on == YES);
    cmd.b1 = (third == YES);
    cmd.b2 = (fast == YES);
    [self pushCmd:cmd];
}

- (void)setOrganVibMode:(int)mode {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganVib;
    cmd.i0 = mode;
    [self pushCmd:cmd];
}

- (void)setOrganDrive:(double)value {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganDrive;
    cmd.f0 = static_cast<float>(value);
    [self pushCmd:cmd];
}

- (void)setOrganRotaryMode:(int)mode {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganRotary;
    cmd.i0 = mode;
    [self pushCmd:cmd];
}

- (void)organNoteOn:(int)manual note:(int)note {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganNoteOn;
    cmd.i0 = manual;
    cmd.i1 = note;
    [self pushCmd:cmd];
}

- (void)organNoteOff:(int)manual note:(int)note {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganNoteOff;
    cmd.i0 = manual;
    cmd.i1 = note;
    [self pushCmd:cmd];
}

- (void)organAllOff {
    DspCmd cmd;
    cmd.type = DspCmdType::OrganAllOff;
    [self pushCmd:cmd];
}

- (void)triggerTestChime {
    DspCmd cmd;
    cmd.type = DspCmdType::TriggerChime;
    [self pushCmd:cmd];
}

- (void)setContinuousPadPlaying:(BOOL)playing key:(int)key octave:(int)octave {
    DspCmd cmd;
    cmd.type = DspCmdType::ContPadState;
    cmd.b0 = (playing == YES);
    cmd.i0 = key;
    cmd.i1 = octave;
    [self pushCmd:cmd];
}

- (void)setContinuousPadAudioSamplesLeft:(const float *)left right:(const float *)right frameCount:(int)frames sampleRate:(double)sampleRate {
    if (left == nullptr || right == nullptr || frames <= 0) {
        [self clearContinuousPadAudioSamples];
        return;
    }
    const size_t count = static_cast<size_t>(frames);
    std::vector<float> nextL(left, left + count);
    std::vector<float> nextR(right, right + count);
    os_unfair_lock_lock(&_lock);
    _contPad.swapCustomAudio(nextL, nextR, sampleRate);
    os_unfair_lock_unlock(&_lock);
    // nextL / nextR now hold old buffers and are freed outside _lock
}

- (void)clearContinuousPadAudioSamples {
    std::vector<float> oldL;
    std::vector<float> oldR;
    os_unfair_lock_lock(&_lock);
    _contPad.clearCustomAudio(oldL, oldR);
    os_unfair_lock_unlock(&_lock);
    // oldL / oldR freed outside _lock
}

- (void)applyLoadedBank:(const nord::NativeLoadResult&)res slotIndex:(int)idx bank:(int)bankNum preset:(int)presetNum outBank:(int *)outBank outPreset:(int *)outPreset {
    if (res.status != nord::NativeLoadStatus::Loaded || !res.bank || idx < 0 || idx >= static_cast<int>(nord::kNumSf2Sections)) return;
    int chosenBank = bankNum;
    int chosenPreset = presetNum;
    if (!res.bank->findPreset(chosenBank, chosenPreset) && !res.presets.empty()) {
        chosenBank = res.presets.front().bank;
        chosenPreset = res.presets.front().preset;
    }
    std::shared_ptr<const nord::Sf2Bank> oldBank;
    std::array<std::shared_ptr<const nord::Sf2Bank>, nord::Sf2VoicePool::kRetiredCapacity> freed{};
    os_unfair_lock_lock(&_lock);
    [self drainCmdQueueLocked];
    oldBank = std::move(_bankSlots[idx].bank);
    _bankSlots[idx].bank = res.bank;
    _bankSlots[idx].bankNum = chosenBank;
    _bankSlots[idx].presetNum = chosenPreset;
    _slotLoadedFlags[idx].store(res.bank != nullptr && !res.bank->empty(), std::memory_order_release);
    _sf2Pool.releaseSection(static_cast<nord::Sf2SectionKind>(idx));
    _sf2Pool.reclaimRetiredBanks(freed);
    if (outBank) *outBank = _bankSlots[idx].bankNum;
    if (outPreset) *outPreset = _bankSlots[idx].presetNum;
    os_unfair_lock_unlock(&_lock);
    // oldBank & freed released outside real-time lock
}

- (NSDictionary<NSString *, id> *)loadNativeBankSyncFromPath:(NSString *)path slot:(NSString *)slot bank:(int)bank preset:(int)preset {
    const std::string stdPath = path ? std::string([path UTF8String]) : std::string();
    const nord::NativeLoadResult res = _bankLoader.loadFromPath(stdPath);
    const int idx = sectionIndexFromSlot(slot);
    if (res.status == nord::NativeLoadStatus::Loaded && res.bank) {
        int chosenB = bank;
        int chosenP = preset;
        [self applyLoadedBank:res slotIndex:idx bank:bank preset:preset outBank:&chosenB outPreset:&chosenP];
        return loadResultToDict(res, chosenB, chosenP);
    }
    return loadResultToDict(res, bank, preset);
}

- (void)loadNativeBankAsyncFromPath:(NSString *)path slot:(NSString *)slot bank:(int)bank preset:(int)preset completion:(void (^)(NSDictionary<NSString *, id> *result))completion {
    const std::string stdPath = path ? std::string([path UTF8String]) : std::string();
    const int idx = sectionIndexFromSlot(slot);
    __weak WorkestraNativeDSP *weakSelf = self;
    _bankLoader.loadAsync(stdPath, [weakSelf, idx, bank, preset, completion](const nord::NativeLoadResult& res) {
        WorkestraNativeDSP *strongSelf = weakSelf;
        if (!strongSelf) return;
        int chosenB = bank;
        int chosenP = preset;
        if (res.status == nord::NativeLoadStatus::Loaded && res.bank) {
            [strongSelf applyLoadedBank:res slotIndex:idx bank:bank preset:preset outBank:&chosenB outPreset:&chosenP];
        }
        NSDictionary<NSString *, id> *dict = loadResultToDict(res, chosenB, chosenP);
        if (completion) {
            completion(dict);
        }
    });
}

- (void)unloadNativeBankSlot:(NSString *)slot {
    const int idx = sectionIndexFromSlot(slot);
    std::shared_ptr<const nord::Sf2Bank> oldBank;
    std::array<std::shared_ptr<const nord::Sf2Bank>, nord::Sf2VoicePool::kRetiredCapacity> freed{};
    os_unfair_lock_lock(&_lock);
    [self drainCmdQueueLocked];
    _sf2Pool.releaseSection(static_cast<nord::Sf2SectionKind>(idx));
    oldBank = std::move(_bankSlots[idx].bank);
    _bankSlots[idx].bankNum = 0;
    _bankSlots[idx].presetNum = 0;
    _bankSlots[idx].sustainDown = false;
    _slotLoadedFlags[idx].store(false, std::memory_order_release);
    _sf2Pool.reclaimRetiredBanks(freed);
    os_unfair_lock_unlock(&_lock);
    // oldBank & freed destroyed outside _lock
}

- (BOOL)hasNativeBankSlot:(NSString *)slot {
    const int idx = sectionIndexFromSlot(slot);
    if (idx < 0 || idx >= static_cast<int>(nord::kNumSf2Sections)) return NO;
    return _slotLoadedFlags[idx].load(std::memory_order_acquire) ? YES : NO;
}

- (void)selectNativeBankPresetForSlot:(NSString *)slot bank:(int)bank preset:(int)preset {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2SelectPreset;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.i1 = bank;
    cmd.i2 = preset;
    [self pushCmd:cmd];
}

- (NSArray<NSDictionary<NSString *, id> *> *)nativeBankPresetsForSlot:(NSString *)slot {
    const int idx = sectionIndexFromSlot(slot);
    std::shared_ptr<const nord::Sf2Bank> bank;
    os_unfair_lock_lock(&_lock);
    bank = _bankSlots[idx].bank;
    os_unfair_lock_unlock(&_lock);
    if (!bank) return @[];
    const auto& presets = bank->getPresets();
    NSMutableArray<NSDictionary<NSString *, id> *> *out = [NSMutableArray arrayWithCapacity:presets.size()];
    for (const auto& p : presets) {
        [out addObject:@{
            @"bank": @(p.bank),
            @"preset": @(p.preset),
            @"name": [NSString stringWithUTF8String:p.name.c_str()] ?: @"Preset"
        }];
    }
    return out;
}

- (void)nativeBankNoteOnSlot:(NSString *)slot note:(int)note velocity:(int)vel {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2NoteOn;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.i1 = note;
    cmd.f0 = clampf(static_cast<float>(vel) / 127.0f, 0.01f, 1.0f);
    [self pushCmd:cmd];
}

- (void)nativeBankNoteOffSlot:(NSString *)slot note:(int)note {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2NoteOff;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.i1 = note;
    [self pushCmd:cmd];
}

- (void)nativeBankSustainSlot:(NSString *)slot down:(BOOL)down {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2Sustain;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.b0 = (down == YES);
    [self pushCmd:cmd];
}

- (void)nativeBankBendSlot:(NSString *)slot semitones:(double)semis {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2Bend;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.f0 = static_cast<float>(semis);
    [self pushCmd:cmd];
}

- (void)nativeBankModSlot:(NSString *)slot value:(double)value {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2Mod;
    cmd.i0 = sectionIndexFromSlot(slot);
    cmd.f0 = clampf(static_cast<float>(value), 0.0f, 1.0f);
    [self pushCmd:cmd];
}

- (void)nativeBankAllOffSlot:(NSString *)slot {
    DspCmd cmd;
    cmd.type = DspCmdType::Sf2AllOff;
    cmd.i0 = sectionIndexFromSlot(slot);
    [self pushCmd:cmd];
}

- (void)reclaimRetiredNativeBanks {
    if (!_sf2Pool.hasRetiredBanks()) return;
    std::array<std::shared_ptr<const nord::Sf2Bank>, nord::Sf2VoicePool::kRetiredCapacity> freed{};
    os_unfair_lock_lock(&_lock);
    _sf2Pool.reclaimRetiredBanks(freed);
    os_unfair_lock_unlock(&_lock);
}

- (void)setDspRoute:(NSString *)instrument leftChannel:(int)chL rightChannel:(int)chR mono:(BOOL)mono muted:(BOOL)muted {
    DspBusRoute r;
    r.leftCh = std::max(-1, std::min(31, chL));
    r.rightCh = std::max(-1, std::min(31, chR));
    r.mono = (mono == YES);
    r.muted = (muted == YES);
    os_unfair_lock_lock(&_lock);
    if ([instrument isEqualToString:@"organ"]) _routeOrgan = r;
    else if ([instrument isEqualToString:@"rotary"]) _routeRotary = r;
    else if ([instrument isEqualToString:@"synthA"]) _routeSynthA = r;
    else if ([instrument isEqualToString:@"synthB"]) _routeSynthB = r;
    else if ([instrument isEqualToString:@"pianoA"]) _routePianoA = r;
    else if ([instrument isEqualToString:@"pianoB"]) _routePianoB = r;
    else if ([instrument isEqualToString:@"synthC"]) _routeStrings = r;
    os_unfair_lock_unlock(&_lock);
}

- (void)setOutputChannelMask:(uint32_t)mask {
    os_unfair_lock_lock(&_lock);
    _outputChannelMask = mask;
    os_unfair_lock_unlock(&_lock);
}

- (void)setFxParam:(NSString *)param numberValue:(double)value stringValue:(nullable NSString *)strValue section:(nullable NSString *)section layer:(nullable NSString *)layer {
    if (!param) return;
    DspCmd cmd;
    cmd.type = DspCmdType::FxParam;
    copyFixedStr(cmd.s0, sizeof(cmd.s0), param);
    copyFixedStr(cmd.s1, sizeof(cmd.s1), strValue);
    copyFixedStr(cmd.s2, sizeof(cmd.s2), section);
    cmd.i0 = (layer && [layer isEqualToString:@"B"]) ? 1 : 0;
    cmd.i1 = static_cast<int>(std::llround(value));
    cmd.f0 = static_cast<float>(value);
    [self pushCmd:cmd];
}

static inline void mixBusToABL(AudioBufferList *abl,
                               int bufCount,
                               int frames,
                               const float *busL,
                               const float *busR,
                               const DspBusRoute &r,
                               uint32_t mask) {
    if (r.muted || bufCount <= 0) return;
    if (r.mono) {
        const int ch = r.leftCh;
        if (ch >= 0 && ch < bufCount && (mask & (1u << std::min(31, ch)))) {
            float *dst = static_cast<float *>(abl->mBuffers[ch].mData);
            if (dst) {
                for (int i = 0; i < frames; ++i) {
                    dst[i] += 0.5f * (busL[i] + busR[i]);
                }
            }
        }
        return;
    }

    if (r.leftCh == r.rightCh) {
        const int ch = r.leftCh;
        if (ch >= 0 && ch < bufCount && (mask & (1u << std::min(31, ch)))) {
            float *dst = static_cast<float *>(abl->mBuffers[ch].mData);
            if (dst) {
                for (int i = 0; i < frames; ++i) {
                    dst[i] += 0.5f * (busL[i] + busR[i]);
                }
            }
        }
        return;
    }

    if (r.leftCh >= 0 && r.leftCh < bufCount && (mask & (1u << std::min(31, r.leftCh)))) {
        float *dstL = static_cast<float *>(abl->mBuffers[r.leftCh].mData);
        if (dstL) {
            for (int i = 0; i < frames; ++i) dstL[i] += busL[i];
        }
    }
    if (r.rightCh >= 0 && r.rightCh < bufCount && (mask & (1u << std::min(31, r.rightCh)))) {
        float *dstR = static_cast<float *>(abl->mBuffers[r.rightCh].mData);
        if (dstR) {
            for (int i = 0; i < frames; ++i) dstR[i] += busR[i];
        }
    }
}

- (void)renderAudioBufferList:(AudioBufferList *)abl frameCount:(int)frames sampleRate:(double)sampleRate {
    nord::ScopedFlushDenormals ftzGuard;
    const uint64_t tStart = mach_absolute_time();
    const int bufCount = static_cast<int>(abl->mNumberBuffers);
    const int nFrames = std::max(0, std::min(frames, static_cast<int>(_bufSynthAL.size())));
    for (int b = 0; b < bufCount; ++b) {
        if (abl->mBuffers[b].mData && frames > 0) {
            std::memset(abl->mBuffers[b].mData, 0, sizeof(float) * static_cast<size_t>(frames));
        }
    }
    if (nFrames <= 0 || bufCount <= 0) return;

    if (!os_unfair_lock_trylock(&_lock)) {
        return;
    }

    [self drainCmdQueueLocked];

    // Smooth per-block parameter updates to eliminate zipper noise during fast fader moves
    constexpr float kSmooth = 0.45f;
    _synthSectionLevel += (_targetSynthSectionLevel - _synthSectionLevel) * kSmooth;
    _organSectionLevel += (_targetOrganSectionLevel - _organSectionLevel) * kSmooth;
    _pianoSectionLevel += (_targetPianoSectionLevel - _pianoSectionLevel) * kSmooth;
    _stringsSectionLevel += (_targetStringsSectionLevel - _stringsSectionLevel) * kSmooth;
    _pianoLayerLevelA += (_targetPianoLayerLevelA - _pianoLayerLevelA) * kSmooth;
    _pianoLayerLevelB += (_targetPianoLayerLevelB - _pianoLayerLevelB) * kSmooth;
    _synthLayerLevelA += (_targetSynthLayerLevelA - _synthLayerLevelA) * kSmooth;
    _synthLayerLevelB += (_targetSynthLayerLevelB - _synthLayerLevelB) * kSmooth;
    _stringsLayerLevelA += (_targetStringsLayerLevelA - _stringsLayerLevelA) * kSmooth;
    _stringsLayerLevelB += (_targetStringsLayerLevelB - _stringsLayerLevelB) * kSmooth;

    const size_t bytes = sizeof(float) * static_cast<size_t>(nFrames);
    std::memset(_bufSynthAL.data(), 0, bytes);
    std::memset(_bufSynthAR.data(), 0, bytes);
    std::memset(_bufSynthBL.data(), 0, bytes);
    std::memset(_bufSynthBR.data(), 0, bytes);
    std::memset(_bufOrganL.data(), 0, bytes);
    std::memset(_bufOrganR.data(), 0, bytes);
    std::memset(_bufRotaryL.data(), 0, bytes);
    std::memset(_bufRotaryR.data(), 0, bytes);
    std::memset(_bufPadL.data(), 0, bytes);
    std::memset(_bufPadR.data(), 0, bytes);
    std::memset(_bufChimeL.data(), 0, bytes);
    std::memset(_bufChimeR.data(), 0, bytes);
    std::memset(_bufSf2OrganL.data(), 0, bytes);
    std::memset(_bufSf2OrganR.data(), 0, bytes);
    std::memset(_bufSf2PianoAL.data(), 0, bytes);
    std::memset(_bufSf2PianoAR.data(), 0, bytes);
    std::memset(_bufSf2PianoBL.data(), 0, bytes);
    std::memset(_bufSf2PianoBR.data(), 0, bytes);
    std::memset(_bufSf2SynthAL.data(), 0, bytes);
    std::memset(_bufSf2SynthAR.data(), 0, bytes);
    std::memset(_bufSf2SynthBL.data(), 0, bytes);
    std::memset(_bufSf2SynthBR.data(), 0, bytes);
    std::memset(_bufSf2StringsL.data(), 0, bytes);
    std::memset(_bufSf2StringsR.data(), 0, bytes);
    std::memset(_bufSf2StringsBL.data(), 0, bytes);
    std::memset(_bufSf2StringsBR.data(), 0, bytes);
    std::memset(_bufModSendL.data(), 0, bytes);
    std::memset(_bufModSendR.data(), 0, bytes);
    std::memset(_bufFxMixL.data(), 0, bytes);
    std::memset(_bufFxMixR.data(), 0, bytes);

    const double sr = sampleRate > 0 ? sampleRate : _sampleRate;
    const DspBusRoute rOrg = _routeOrgan;
    const DspBusRoute rRot = _routeRotary;
    const DspBusRoute rSynA = _routeSynthA;
    const DspBusRoute rSynB = _routeSynthB;
    const DspBusRoute rPnoA = _routePianoA;
    const DspBusRoute rPnoB = _routePianoB;
    const DspBusRoute rStr = _routeStrings;
    const uint32_t mask = _outputChannelMask;

    const bool splitRotary = (rOrg.leftCh != rRot.leftCh || rOrg.rightCh != rRot.rightCh || rOrg.mono != rRot.mono || rOrg.muted != rRot.muted);

    _synthA.render(_bufSynthAL.data(), _bufSynthAR.data(), nFrames, sr, _synthSectionLevel, _studioMode);
    _synthB.render(_bufSynthBL.data(), _bufSynthBR.data(), nFrames, sr, _synthSectionLevel, _studioMode);
    _organ.renderSplit(_bufOrganL.data(), _bufOrganR.data(), _bufRotaryL.data(), _bufRotaryR.data(), nFrames, sr, _organSectionLevel, splitRotary);

    nord::Sf2RenderBuses sf2Buses;
    sf2Buses.organL = _bufSf2OrganL.data();
    sf2Buses.organR = _bufSf2OrganR.data();
    sf2Buses.pianoAL = _bufSf2PianoAL.data();
    sf2Buses.pianoAR = _bufSf2PianoAR.data();
    sf2Buses.pianoBL = _bufSf2PianoBL.data();
    sf2Buses.pianoBR = _bufSf2PianoBR.data();
    sf2Buses.synthAL = _bufSf2SynthAL.data();
    sf2Buses.synthAR = _bufSf2SynthAR.data();
    sf2Buses.synthBL = _bufSf2SynthBL.data();
    sf2Buses.synthBR = _bufSf2SynthBR.data();
    sf2Buses.synthCL = _bufSf2StringsL.data();
    sf2Buses.synthCR = _bufSf2StringsR.data();
    sf2Buses.stringsBL = _bufSf2StringsBL.data();
    sf2Buses.stringsBR = _bufSf2StringsBR.data();

    nord::Sf2RenderParams sf2Params;
    sf2Params.hostSampleRate = sr;
    sf2Params.sectionGains = {
        _organSectionLevel,
        _pianoSectionLevel * _pianoLayerLevelA,
        _pianoSectionLevel * _pianoLayerLevelB,
        _synthSectionLevel * _synthLayerLevelA,
        _synthSectionLevel * _synthLayerLevelB,
        _stringsSectionLevel * _stringsLayerLevelA,
        _stringsSectionLevel * _stringsLayerLevelB
    };
    for (size_t i = 0; i < nord::kNumSf2Sections; ++i) {
        const float semis = _bankSlots[i].bendSemis;
        sf2Params.pitchBendRatios[i] = (semis == 0.0f) ? 1.0f : std::pow(2.0f, semis / 12.0f);
        sf2Params.modWheels[i] = _bankSlots[i].modWheel;
    }
    sf2Params.pianoBright = 0.5f;
    sf2Params.pianoSoftRelease = false;
    sf2Params.synthCutoff = _synthA.params.cutoff;
    sf2Params.synthAttack = _synthA.params.attack;
    sf2Params.synthRelease = _synthA.params.release;
    sf2Params.maxActiveVoices = _studioMode ? 128 : 80;
    sf2Params.useHermiteInterpolation = _studioMode;

    _sf2Pool.renderSplit(sf2Buses, sf2Params, nFrames);
    _contPad.render(_bufPadL.data(), _bufPadR.data(), nFrames, sr);
    _chime.render(_bufChimeL.data(), _bufChimeR.data(), nFrames, sr);

    // Inline per-section FX (Piano Timbre EQ, Strings Cutoff A/B, Amp/Drive, Mod1 sends)
    _fx.processPianoTimbre(_bufSf2PianoAL.data(), _bufSf2PianoAR.data(), nFrames);
    _fx.processPianoTimbre(_bufSf2PianoBL.data(), _bufSf2PianoBR.data(), nFrames);
    _fx.processStringsFilter(0, _bufSf2StringsL.data(), _bufSf2StringsR.data(), nFrames);
    _fx.processStringsFilter(1, _bufSf2StringsBL.data(), _bufSf2StringsBR.data(), nFrames);

    _fx.processSectionAmp(nord::MasterFxChain::SecOrgan, _bufOrganL.data(), _bufOrganR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecOrgan, _bufSf2OrganL.data(), _bufSf2OrganR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecPiano, _bufSf2PianoAL.data(), _bufSf2PianoAR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecPiano, _bufSf2PianoBL.data(), _bufSf2PianoBR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecSynthA, _bufSynthAL.data(), _bufSynthAR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecSynthA, _bufSf2SynthAL.data(), _bufSf2SynthAR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecSynthB, _bufSynthBL.data(), _bufSynthBR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecSynthB, _bufSf2SynthBL.data(), _bufSf2SynthBR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecStringsA, _bufSf2StringsL.data(), _bufSf2StringsR.data(), nFrames);
    _fx.processSectionAmp(nord::MasterFxChain::SecStringsB, _bufSf2StringsBL.data(), _bufSf2StringsBR.data(), nFrames);

    _fx.accumulateModSend(nord::MasterFxChain::SecOrgan, _bufOrganL.data(), _bufOrganR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecOrgan, _bufSf2OrganL.data(), _bufSf2OrganR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecPiano, _bufSf2PianoAL.data(), _bufSf2PianoAR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecPiano, _bufSf2PianoBL.data(), _bufSf2PianoBR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecSynthA, _bufSynthAL.data(), _bufSynthAR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecSynthA, _bufSf2SynthAL.data(), _bufSf2SynthAR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecSynthB, _bufSynthBL.data(), _bufSynthBR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecSynthB, _bufSf2SynthBL.data(), _bufSf2SynthBR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecStringsA, _bufSf2StringsL.data(), _bufSf2StringsR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);
    _fx.accumulateModSend(nord::MasterFxChain::SecStringsB, _bufSf2StringsBL.data(), _bufSf2StringsBR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames);

    // Master FX sum & process (Mod1 -> Chorus -> Compressor -> 3-Band EQ -> Delay -> Reverb)
    const bool allMainStereo =
        (rOrg.leftCh == 0 && rOrg.rightCh == 1 && !rOrg.mono && !rOrg.muted) &&
        (rRot.leftCh == 0 && rRot.rightCh == 1 && !rRot.mono && !rRot.muted) &&
        (rSynA.leftCh == 0 && rSynA.rightCh == 1 && !rSynA.mono && !rSynA.muted) &&
        (rSynB.leftCh == 0 && rSynB.rightCh == 1 && !rSynB.mono && !rSynB.muted) &&
        (rPnoA.leftCh == 0 && rPnoA.rightCh == 1 && !rPnoA.mono && !rPnoA.muted) &&
        (rPnoB.leftCh == 0 && rPnoB.rightCh == 1 && !rPnoB.mono && !rPnoB.muted) &&
        (rStr.leftCh == 0 && rStr.rightCh == 1 && !rStr.mono && !rStr.muted);

    if (allMainStereo) {
        for (int i = 0; i < nFrames; ++i) {
            _bufFxMixL[i] = _bufSynthAL[i] + _bufSynthBL[i] + _bufSf2OrganL[i] +
                            _bufSf2PianoAL[i] + _bufSf2PianoBL[i] + _bufSf2SynthAL[i] +
                            _bufSf2SynthBL[i] + _bufSf2StringsL[i] + _bufSf2StringsBL[i] +
                            _bufOrganL[i] + _bufPadL[i] + _bufChimeL[i];
            _bufFxMixR[i] = _bufSynthAR[i] + _bufSynthBR[i] + _bufSf2OrganR[i] +
                            _bufSf2PianoAR[i] + _bufSf2PianoBR[i] + _bufSf2SynthAR[i] +
                            _bufSf2SynthBR[i] + _bufSf2StringsR[i] + _bufSf2StringsBR[i] +
                            _bufOrganR[i] + _bufPadR[i] + _bufChimeR[i];
        }
        _fx.processMaster(_bufFxMixL.data(), _bufFxMixR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames, true);
        os_unfair_lock_unlock(&_lock);
        DspBusRoute mainRoute{0, 1, false, false};
        mixBusToABL(abl, bufCount, nFrames, _bufFxMixL.data(), _bufFxMixR.data(), mainRoute, mask);
    } else {
        // Discrete multi-channel routing: route dry stems to their assigned channels and wet-only FX return to main 1/2
        for (int i = 0; i < nFrames; ++i) {
            const float sumL = _bufSynthAL[i] + _bufSynthBL[i] + _bufSf2OrganL[i] +
                               _bufSf2PianoAL[i] + _bufSf2PianoBL[i] + _bufSf2SynthAL[i] +
                               _bufSf2SynthBL[i] + _bufSf2StringsL[i] + _bufSf2StringsBL[i] +
                               _bufOrganL[i] + (splitRotary ? _bufRotaryL[i] : 0.0f) + _bufPadL[i];
            const float sumR = _bufSynthAR[i] + _bufSynthBR[i] + _bufSf2OrganR[i] +
                               _bufSf2PianoAR[i] + _bufSf2PianoBR[i] + _bufSf2SynthAR[i] +
                               _bufSf2SynthBR[i] + _bufSf2StringsR[i] + _bufSf2StringsBR[i] +
                               _bufOrganR[i] + (splitRotary ? _bufRotaryR[i] : 0.0f) + _bufPadR[i];
            _bufFxDryL[i] = sumL;
            _bufFxDryR[i] = sumR;
            _bufFxMixL[i] = sumL;
            _bufFxMixR[i] = sumR;
        }
        _fx.processMaster(_bufFxMixL.data(), _bufFxMixR.data(), _bufModSendL.data(), _bufModSendR.data(), nFrames, false);
        for (int i = 0; i < nFrames; ++i) {
            _bufFxMixL[i] -= _bufFxDryL[i];
            _bufFxMixR[i] -= _bufFxDryR[i];
        }
        os_unfair_lock_unlock(&_lock);
        mixBusToABL(abl, bufCount, nFrames, _bufSynthAL.data(), _bufSynthAR.data(), rSynA, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSynthBL.data(), _bufSynthBR.data(), rSynB, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2OrganL.data(), _bufSf2OrganR.data(), rOrg, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2PianoAL.data(), _bufSf2PianoAR.data(), rPnoA, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2PianoBL.data(), _bufSf2PianoBR.data(), rPnoB, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2SynthAL.data(), _bufSf2SynthAR.data(), rSynA, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2SynthBL.data(), _bufSf2SynthBR.data(), rSynB, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2StringsL.data(), _bufSf2StringsR.data(), rStr, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufSf2StringsBL.data(), _bufSf2StringsBR.data(), rStr, mask);
        if (splitRotary) {
            mixBusToABL(abl, bufCount, nFrames, _bufOrganL.data(), _bufOrganR.data(), rOrg, mask);
            mixBusToABL(abl, bufCount, nFrames, _bufRotaryL.data(), _bufRotaryR.data(), rRot, mask);
        } else {
            mixBusToABL(abl, bufCount, nFrames, _bufOrganL.data(), _bufOrganR.data(), rOrg, mask);
        }
        DspBusRoute mainRoute{0, 1, false, false};
        mixBusToABL(abl, bufCount, nFrames, _bufPadL.data(), _bufPadR.data(), mainRoute, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufChimeL.data(), _bufChimeR.data(), mainRoute, mask);
        mixBusToABL(abl, bufCount, nFrames, _bufFxMixL.data(), _bufFxMixR.data(), mainRoute, mask);
        for (int b = 0; b < bufCount; ++b) {
            float *ch = static_cast<float *>(abl->mBuffers[b].mData);
            if (!ch) continue;
            for (int i = 0; i < nFrames; ++i) {
                ch[i] = nord::MasterFxChain::softLimit(ch[i]);
            }
        }
    }

    float peak = 0.0f;
    for (int b = 0; b < std::min(2, bufCount); ++b) {
        const float *ch = static_cast<const float *>(abl->mBuffers[b].mData);
        if (!ch) continue;
        for (int i = 0; i < nFrames; ++i) {
            peak = std::max(peak, std::fabs(ch[i]));
        }
    }
    float cur = _meterPeak.load(std::memory_order_relaxed);
    if (peak > cur) {
        _meterPeak.store(peak, std::memory_order_relaxed);
    }

    const uint64_t tEnd = mach_absolute_time();
    if (tEnd > tStart && nFrames > 0) {
        const double renderNs = static_cast<double>(tEnd - tStart) * static_cast<double>(_timebaseInfo.numer) / static_cast<double>(_timebaseInfo.denom);
        const double budgetNs = (static_cast<double>(nFrames) / std::max(8000.0, sr)) * 1e9;
        const float loadPct = clampf(static_cast<float>((renderNs / budgetNs) * 100.0), 0.0f, 100.0f);
        float prev = _dspCpuLoad.load(std::memory_order_relaxed);
        while (loadPct > prev && !_dspCpuLoad.compare_exchange_weak(prev, loadPct, std::memory_order_relaxed)) {}
    }
}

- (void)renderLeft:(float *)left right:(float *)right frameCount:(int)frames sampleRate:(double)sampleRate {
    struct {
        UInt32 mNumberBuffers;
        AudioBuffer mBuffers[2];
    } abl;
    abl.mNumberBuffers = 2;
    abl.mBuffers[0].mNumberChannels = 1;
    abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(std::max(0, frames)) * sizeof(float);
    abl.mBuffers[0].mData = left;
    abl.mBuffers[1].mNumberChannels = 1;
    abl.mBuffers[1].mDataByteSize = static_cast<UInt32>(std::max(0, frames)) * sizeof(float);
    abl.mBuffers[1].mData = right;
    [self renderAudioBufferList:reinterpret_cast<AudioBufferList *>(&abl) frameCount:frames sampleRate:sampleRate];
}

- (float)consumeMeterPeak {
    return _meterPeak.exchange(0.0f, std::memory_order_relaxed);
}

- (float)consumeCpuLoad {
    const float dspPct = _dspCpuLoad.exchange(0.0f, std::memory_order_relaxed);
    float procPct = 0.0f;
    os_unfair_lock_lock(&_cpuStatLock);
    const uint64_t nowTicks = mach_absolute_time();
    const double elapsedNs = (nowTicks > _lastWallTicks)
        ? (static_cast<double>(nowTicks - _lastWallTicks) * static_cast<double>(_timebaseInfo.numer) / static_cast<double>(_timebaseInfo.denom))
        : 0.0;
    if (elapsedNs >= 50000000.0) {
        struct rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            const uint64_t nowCpuUs = static_cast<uint64_t>(ru.ru_utime.tv_sec) * 1000000ULL + static_cast<uint64_t>(ru.ru_utime.tv_usec)
                                    + static_cast<uint64_t>(ru.ru_stime.tv_sec) * 1000000ULL + static_cast<uint64_t>(ru.ru_stime.tv_usec);
            const double elapsedWallUs = elapsedNs / 1000.0;
            const double elapsedCpuUs = (nowCpuUs >= _lastCpuUs) ? static_cast<double>(nowCpuUs - _lastCpuUs) : 0.0;
            procPct = clampf(static_cast<float>((elapsedCpuUs / elapsedWallUs) * 100.0), 0.0f, 100.0f);
            _lastCpuUs = nowCpuUs;
        }
        _lastWallTicks = nowTicks;
    }
    os_unfair_lock_unlock(&_cpuStatLock);
    return std::max(dspPct, procPct);
}

+ (nullable NSData *)embeddedWebUIDataForPath:(NSString *)path mimeType:(NSString * _Nullable * _Nullable)mimeOut {
    if (!path) return nil;
    const char *utf8 = [path UTF8String];
    if (!utf8) return nil;
    nord::EmbeddedWebUIAsset asset;
    if (!nord::lookupEmbeddedWebUI(std::string(utf8), asset)) {
        return nil;
    }
    if (mimeOut) {
        *mimeOut = [NSString stringWithUTF8String:asset.mimeType.c_str()] ?: @"application/octet-stream";
    }
    return [NSData dataWithBytes:asset.bytes.data() length:asset.bytes.size()];
}

+ (NSDictionary<NSString *, id> *)extractNordBackupFromPath:(NSString *)backupPath outputDirectory:(NSString *)outputDir {
    const char *srcUtf8 = [backupPath UTF8String];
    const char *dstUtf8 = [outputDir UTF8String];
    if (!srcUtf8 || !dstUtf8) {
        return @{ @"ok": @NO, @"error": @"Caminho inválido para backup Nord." };
    }
    nord::NordBackupExtractResult res = nord::extractNordBackup(std::string(srcUtf8), std::string(dstUtf8));
    NSMutableArray<NSDictionary<NSString *, id> *> *entries = [NSMutableArray arrayWithCapacity:res.entries.size()];
    for (const auto &e : res.entries) {
        NSString *nameStr = [NSString stringWithUTF8String:e.name.c_str()] ?: @"sound.bin";
        NSString *pathStr = [NSString stringWithUTF8String:e.path.c_str()] ?: @"";
        NSString *kindStr = [NSString stringWithUTF8String:e.kind.c_str()] ?: @"sample";
        NSString *archStr = [NSString stringWithUTF8String:e.archivePath.c_str()] ?: nameStr;
        [entries addObject:@{
            @"name": nameStr,
            @"path": pathStr,
            @"size": @(static_cast<unsigned long long>(e.size)),
            @"kind": kindStr,
            @"archivePath": archStr
        }];
    }
    return @{
        @"ok": @(res.ok),
        @"error": [NSString stringWithUTF8String:res.error.c_str()] ?: @"",
        @"backupName": [NSString stringWithUTF8String:res.backupName.c_str()] ?: @"NordBackup",
        @"entries": entries,
        @"programCount": @(res.programCount),
        @"skippedCount": @(res.skippedCount)
    };
}

// ---------------- CoreAudio HAL Device Helpers ----------------

static NSString *halTransportName(AudioDeviceID dev) {
    UInt32 transport = 0;
    UInt32 size = sizeof(UInt32);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyTransportType,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(dev, &prop, 0, nullptr, &size, &transport) != noErr) {
        return @"CoreAudio";
    }
    switch (transport) {
        case kAudioDeviceTransportTypeBuiltIn: return @"Built-in";
        case kAudioDeviceTransportTypeUSB: return @"USB";
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE: return @"Bluetooth";
        case kAudioDeviceTransportTypeHDMI: return @"HDMI";
        case kAudioDeviceTransportTypeDisplayPort: return @"DisplayPort";
        case kAudioDeviceTransportTypeThunderbolt: return @"Thunderbolt";
        case kAudioDeviceTransportTypeAggregate: return @"Aggregate";
        case kAudioDeviceTransportTypeVirtual: return @"Virtual";
        case kAudioDeviceTransportTypePCI: return @"PCI";
        case kAudioDeviceTransportTypeFireWire: return @"FireWire";
        case kAudioDeviceTransportTypeAirPlay: return @"AirPlay";
        default: return @"CoreAudio";
    }
}

static int halChannelCount(AudioDeviceID dev, bool isInput) {
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyStreamConfiguration,
        isInput ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput,
        static_cast<AudioObjectPropertyElement>(0)
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &prop, 0, nullptr, &size) != noErr || size < sizeof(AudioBufferList)) {
        return 0;
    }
    std::vector<uint8_t> raw(size, 0);
    auto *abl = reinterpret_cast<AudioBufferList *>(raw.data());
    if (AudioObjectGetPropertyData(dev, &prop, 0, nullptr, &size, abl) != noErr) {
        return 0;
    }
    int total = 0;
    for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
        total += static_cast<int>(abl->mBuffers[i].mNumberChannels);
    }
    return total;
}

static NSString *halConfigApp(AudioDeviceID dev) {
    CFStringRef appRef = nullptr;
    UInt32 size = sizeof(CFStringRef);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyConfigurationApplication,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(dev, &prop, 0, nullptr, &size, &appRef) == noErr && appRef != nullptr) {
        NSString *s = CFBridgingRelease(appRef);
        return s ?: @"";
    }
    return @"";
}

static int halHogPid(AudioDeviceID dev) {
    pid_t pid = -1;
    UInt32 size = sizeof(pid_t);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyHogMode,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(dev, &prop, 0, nullptr, &size, &pid) == noErr) {
        return static_cast<int>(pid);
    }
    return -1;
}

static NSString *processNameForPid(int pid) {
    if (pid <= 0 || pid == static_cast<int>(getpid())) return @"";
    char nameBuf[PROC_PIDPATHINFO_MAXSIZE];
    std::memset(nameBuf, 0, sizeof(nameBuf));
    int len = proc_name(pid, nameBuf, sizeof(nameBuf));
    if (len > 0) {
        return [NSString stringWithUTF8String:nameBuf] ?: [NSString stringWithFormat:@"PID %d", pid];
    }
    return [NSString stringWithFormat:@"PID %d", pid];
}

static bool halIsAlive(AudioDeviceID dev) {
    UInt32 alive = 1;
    UInt32 size = sizeof(UInt32);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyDeviceIsAlive,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(dev, &prop, 0, nullptr, &size, &alive) != noErr) {
        return true;
    }
    return alive != 0;
}

+ (NSArray<NSDictionary<NSString *, id> *> *)listDevicesForInput:(BOOL)isInput {
    NSMutableArray *result = [NSMutableArray array];
    AudioObjectPropertyAddress prop = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    UInt32 dataSize = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &prop, 0, nullptr, &dataSize) != noErr || dataSize == 0) {
        return result;
    }
    UInt32 count = dataSize / sizeof(AudioDeviceID);
    std::vector<AudioDeviceID> devices(count);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &prop, 0, nullptr, &dataSize, devices.data()) != noErr) {
        return result;
    }

    const unsigned int defID = isInput ? [self defaultInputDeviceID] : [self defaultOutputDeviceID];
    const AudioObjectPropertyScope scope = isInput ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput;

    for (AudioDeviceID dev : devices) {
        AudioObjectPropertyAddress streamProp = {
            kAudioDevicePropertyStreams,
            scope,
            static_cast<AudioObjectPropertyElement>(0)
        };
        UInt32 streamSize = 0;
        if (AudioObjectGetPropertyDataSize(dev, &streamProp, 0, nullptr, &streamSize) != noErr || streamSize == 0) {
            continue;
        }
        const int chCount = halChannelCount(dev, isInput == YES);
        if (chCount <= 0) continue;

        CFStringRef nameRef = nullptr;
        UInt32 nameSize = sizeof(CFStringRef);
        AudioObjectPropertyAddress nameProp = {
            kAudioObjectPropertyName,
            kAudioObjectPropertyScopeGlobal,
            static_cast<AudioObjectPropertyElement>(0)
        };
        AudioObjectGetPropertyData(dev, &nameProp, 0, nullptr, &nameSize, &nameRef);
        NSString *name = nameRef ? CFBridgingRelease(nameRef) : (isInput ? @"CoreAudio Input" : @"CoreAudio Output");

        CFStringRef uidRef = nullptr;
        UInt32 uidSize = sizeof(CFStringRef);
        AudioObjectPropertyAddress uidProp = {
            kAudioDevicePropertyDeviceUID,
            kAudioObjectPropertyScopeGlobal,
            static_cast<AudioObjectPropertyElement>(0)
        };
        AudioObjectGetPropertyData(dev, &uidProp, 0, nullptr, &uidSize, &uidRef);
        NSString *uid = uidRef ? CFBridgingRelease(uidRef) : [NSString stringWithFormat:@"%u", (unsigned int)dev];

        const int hog = halHogPid(dev);
        NSString *hogApp = processNameForPid(hog);

        [result addObject:@{
            @"id": uid,
            @"name": name,
            @"deviceId": @(static_cast<unsigned int>(dev)),
            @"channels": @(chCount),
            @"transport": halTransportName(dev),
            @"sampleRate": @([self sampleRateForDevice:dev]),
            @"bufferSize": @([self bufferFrameSizeForDevice:dev]),
            @"configApp": halConfigApp(dev),
            @"isDefault": @(static_cast<unsigned int>(dev) == defID),
            @"isAlive": @(halIsAlive(dev)),
            @"hogPid": @(hog),
            @"hogApp": hogApp
        }];
    }
    return result;
}

+ (NSArray<NSDictionary<NSString *, id> *> *)listOutputDevices {
    return [self listDevicesForInput:NO];
}

+ (NSArray<NSDictionary<NSString *, id> *> *)listInputDevices {
    return [self listDevicesForInput:YES];
}

+ (unsigned int)defaultOutputDeviceID {
    AudioDeviceID devID = kAudioObjectUnknown;
    UInt32 size = sizeof(AudioDeviceID);
    AudioObjectPropertyAddress prop = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &prop, 0, nullptr, &size, &devID);
    return static_cast<unsigned int>(devID);
}

+ (unsigned int)defaultInputDeviceID {
    AudioDeviceID devID = kAudioObjectUnknown;
    UInt32 size = sizeof(AudioDeviceID);
    AudioObjectPropertyAddress prop = {
        kAudioHardwarePropertyDefaultInputDevice,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &prop, 0, nullptr, &size, &devID);
    return static_cast<unsigned int>(devID);
}

+ (NSString *)deviceNameForDevice:(unsigned int)deviceID {
    if (deviceID == kAudioObjectUnknown) return @"Nenhum";
    CFStringRef nameRef = nullptr;
    UInt32 nameSize = sizeof(CFStringRef);
    AudioObjectPropertyAddress nameProp = {
        kAudioObjectPropertyName,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(static_cast<AudioDeviceID>(deviceID), &nameProp, 0, nullptr, &nameSize, &nameRef) == noErr && nameRef != nullptr) {
        return CFBridgingRelease(nameRef);
    }
    return [NSString stringWithFormat:@"Device #%u", deviceID];
}

+ (unsigned int)translateUIDToDevice:(nullable NSString *)uid {
    if (uid == nil || uid.length == 0 || [uid isEqualToString:@"default"]) {
        return kAudioObjectUnknown;
    }
    AudioDeviceID devID = kAudioObjectUnknown;
    CFStringRef cfUID = (__bridge CFStringRef)uid;
    AudioValueTranslation translation;
    translation.mInputData = &cfUID;
    translation.mInputDataSize = sizeof(CFStringRef);
    translation.mOutputData = &devID;
    translation.mOutputDataSize = sizeof(AudioDeviceID);
    UInt32 size = sizeof(AudioValueTranslation);
    AudioObjectPropertyAddress prop = {
        kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &prop, 0, nullptr, &size, &translation) != noErr) {
        return kAudioObjectUnknown;
    }
    return static_cast<unsigned int>(devID);
}

+ (unsigned int)deviceIDForUID:(nullable NSString *)uid {
    if (uid == nil || [uid isEqualToString:@"default"] || uid.length == 0) {
        return [self defaultOutputDeviceID];
    }
    unsigned int devID = [self translateUIDToDevice:uid];
    if (devID == kAudioObjectUnknown || halChannelCount(static_cast<AudioDeviceID>(devID), false) <= 0) {
        return [self defaultOutputDeviceID];
    }
    return devID;
}

+ (unsigned int)inputDeviceIDForUID:(nullable NSString *)uid {
    if (uid == nil || [uid isEqualToString:@"default"] || uid.length == 0) {
        return [self defaultInputDeviceID];
    }
    if ([uid isEqualToString:@"none"]) {
        return kAudioObjectUnknown;
    }
    unsigned int devID = [self translateUIDToDevice:uid];
    if (devID == kAudioObjectUnknown || halChannelCount(static_cast<AudioDeviceID>(devID), true) <= 0) {
        return [self defaultInputDeviceID];
    }
    return devID;
}

+ (BOOL)deviceExistsForUID:(nullable NSString *)uid isInput:(BOOL)isInput {
    if (uid == nil || uid.length == 0 || [uid isEqualToString:@"default"]) {
        unsigned int defID = isInput ? [self defaultInputDeviceID] : [self defaultOutputDeviceID];
        return defID != kAudioObjectUnknown && halChannelCount(static_cast<AudioDeviceID>(defID), isInput == YES) > 0;
    }
    if (isInput && [uid isEqualToString:@"none"]) {
        return YES;
    }
    unsigned int devID = [self translateUIDToDevice:uid];
    if (devID == kAudioObjectUnknown) return NO;
    AudioDeviceID dev = static_cast<AudioDeviceID>(devID);
    return halIsAlive(dev) && halChannelCount(dev, isInput == YES) > 0;
}

+ (NSArray<NSDictionary<NSString *, id> *> *)channelsForDevice:(unsigned int)deviceID isInput:(BOOL)isInput {
    NSMutableArray *list = [NSMutableArray array];
    if (deviceID == kAudioObjectUnknown) return list;
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    const int count = halChannelCount(dev, isInput == YES);
    const AudioObjectPropertyScope scope = isInput ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput;
    NSString *fallbackPrefix = isInput ? @"Input" : @"Output";

    for (int ch = 0; ch < count; ++ch) {
        NSString *label = nil;
        CFStringRef chName = nullptr;
        UInt32 size = sizeof(CFStringRef);
        AudioObjectPropertyAddress nameProp = {
            kAudioObjectPropertyElementName,
            scope,
            static_cast<AudioObjectPropertyElement>(ch + 1)
        };
        if (AudioObjectGetPropertyData(dev, &nameProp, 0, nullptr, &size, &chName) == noErr && chName != nullptr) {
            NSString *raw = CFBridgingRelease(chName);
            NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (trimmed.length > 0) label = trimmed;
        }
        if (!label) {
            label = [NSString stringWithFormat:@"%@ %d", fallbackPrefix, ch + 1];
        }
        [list addObject:@{ @"index": @(ch), @"name": label }];
    }
    return list;
}

+ (NSArray<NSNumber *> *)supportedSampleRatesForDevice:(unsigned int)deviceID {
    NSMutableArray<NSNumber *> *rates = [NSMutableArray array];
    if (deviceID == kAudioObjectUnknown) {
        return @[ @44100, @48000 ];
    }
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    const double curSR = [self sampleRateForDevice:deviceID];
    static constexpr double kStandardRates[] = { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };

    AudioObjectPropertyAddress availProp = {
        kAudioDevicePropertyAvailableNominalSampleRates,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    UInt32 availSize = 0;
    if (AudioObjectGetPropertyDataSize(dev, &availProp, 0, nullptr, &availSize) == noErr && availSize >= sizeof(AudioValueRange)) {
        std::vector<AudioValueRange> ranges(availSize / sizeof(AudioValueRange));
        if (AudioObjectGetPropertyData(dev, &availProp, 0, nullptr, &availSize, ranges.data()) == noErr) {
            std::vector<double> matched;
            for (const auto &r : ranges) {
                if (std::fabs(r.mMaximum - r.mMinimum) < 1.0 && r.mMinimum >= 22050.0 && r.mMinimum <= 384000.0) {
                    matched.push_back(std::round(r.mMinimum));
                } else {
                    for (double stdSR : kStandardRates) {
                        if (stdSR >= r.mMinimum - 1.0 && stdSR <= r.mMaximum + 1.0) {
                            matched.push_back(stdSR);
                        }
                    }
                }
            }
            if (curSR >= 22050.0 && curSR <= 384000.0) {
                matched.push_back(std::round(curSR));
            }
            std::sort(matched.begin(), matched.end());
            matched.erase(std::unique(matched.begin(), matched.end(), [](double a, double b) { return std::fabs(a - b) < 1.0; }), matched.end());
            for (double v : matched) {
                [rates addObject:@(static_cast<int>(std::llround(v)))];
            }
        }
    }
    if (rates.count == 0) {
        [rates addObject:@(static_cast<int>(std::llround(curSR > 0 ? curSR : 44100.0)))];
    }
    return rates;
}

+ (NSArray<NSNumber *> *)supportedBufferSizesForDevice:(unsigned int)deviceID {
    NSMutableArray<NSNumber *> *sizes = [NSMutableArray array];
    static constexpr int kCandidates[] = { 32, 64, 128, 256, 512, 1024, 2048 };
    if (deviceID == kAudioObjectUnknown) {
        return @[ @64, @128, @256, @512, @1024 ];
    }
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    const int cur = [self bufferFrameSizeForDevice:deviceID];
    int minF = 32;
    int maxF = 2048;

    AudioObjectPropertyAddress rangeProp = {
        kAudioDevicePropertyBufferFrameSizeRange,
        kAudioDevicePropertyScopeOutput,
        static_cast<AudioObjectPropertyElement>(0)
    };
    AudioValueRange range = { 32.0, 2048.0 };
    UInt32 rangeSize = sizeof(AudioValueRange);
    OSStatus err = AudioObjectGetPropertyData(dev, &rangeProp, 0, nullptr, &rangeSize, &range);
    if (err != noErr) {
        rangeProp.mScope = kAudioObjectPropertyScopeGlobal;
        rangeSize = sizeof(AudioValueRange);
        err = AudioObjectGetPropertyData(dev, &rangeProp, 0, nullptr, &rangeSize, &range);
    }
    if (err == noErr && range.mMaximum >= range.mMinimum) {
        minF = std::max(16, static_cast<int>(std::ceil(range.mMinimum)));
        maxF = std::min(4096, static_cast<int>(std::floor(range.mMaximum)));
    }

    std::vector<int> matched;
    for (int c : kCandidates) {
        if (c >= minF && c <= maxF) matched.push_back(c);
    }
    if (cur >= 16 && cur <= 4096) matched.push_back(cur);
    std::sort(matched.begin(), matched.end());
    matched.erase(std::unique(matched.begin(), matched.end()), matched.end());
    for (int v : matched) {
        [sizes addObject:@(v)];
    }
    if (sizes.count == 0) {
        [sizes addObject:@(cur > 0 ? cur : 256)];
    }
    return sizes;
}

+ (NSDictionary<NSString *, id> *)deviceStatusForDevice:(unsigned int)deviceID isInput:(BOOL)isInput {
    if (deviceID == kAudioObjectUnknown) {
        return @{
            @"alive": @NO,
            @"sampleRate": @44100.0,
            @"sampleRateSettable": @NO,
            @"bufferSize": @256,
            @"bufferSettable": @NO,
            @"hogPid": @(-1),
            @"hogApp": @"",
            @"configApp": @"",
            @"channels": @0,
            @"transport": @"None"
        };
    }
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    const AudioObjectPropertyScope scope = isInput ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput;

    Boolean srSettable = false;
    AudioObjectPropertyAddress srProp = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, static_cast<AudioObjectPropertyElement>(0) };
    if (AudioObjectIsPropertySettable(dev, &srProp, &srSettable) != noErr || !srSettable) {
        srProp.mScope = scope;
        AudioObjectIsPropertySettable(dev, &srProp, &srSettable);
    }

    Boolean bufSettable = false;
    AudioObjectPropertyAddress bufProp = { kAudioDevicePropertyBufferFrameSize, scope, static_cast<AudioObjectPropertyElement>(0) };
    if (AudioObjectIsPropertySettable(dev, &bufProp, &bufSettable) != noErr || !bufSettable) {
        bufProp.mScope = kAudioObjectPropertyScopeGlobal;
        AudioObjectIsPropertySettable(dev, &bufProp, &bufSettable);
    }

    const int hog = halHogPid(dev);
    NSString *hogApp = processNameForPid(hog);
    return @{
        @"alive": @(halIsAlive(dev)),
        @"sampleRate": @([self sampleRateForDevice:deviceID]),
        @"sampleRateSettable": @(srSettable ? YES : NO),
        @"bufferSize": @([self bufferFrameSizeForDevice:deviceID]),
        @"bufferSettable": @(bufSettable ? YES : NO),
        @"hogPid": @(hog),
        @"hogApp": hogApp,
        @"configApp": halConfigApp(dev),
        @"channels": @(halChannelCount(dev, isInput == YES)),
        @"transport": halTransportName(dev)
    };
}

+ (int)bufferFrameSizeForDevice:(unsigned int)deviceID {
    if (deviceID == kAudioObjectUnknown) return 256;
    UInt32 frames = 256;
    UInt32 size = sizeof(UInt32);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(static_cast<AudioDeviceID>(deviceID), &prop, 0, nullptr, &size, &frames) != noErr) {
        prop.mScope = kAudioObjectPropertyScopeGlobal;
        AudioObjectGetPropertyData(static_cast<AudioDeviceID>(deviceID), &prop, 0, nullptr, &size, &frames);
    }
    return frames > 0 ? static_cast<int>(frames) : 256;
}

+ (int)setBufferFrameSize:(int)frames forDevice:(unsigned int)deviceID {
    if (deviceID == kAudioObjectUnknown) return frames;
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    int current = [self bufferFrameSizeForDevice:deviceID];
    int desired = std::max(32, std::min(4096, frames));

    AudioObjectPropertyAddress rangeProp = {
        kAudioDevicePropertyBufferFrameSizeRange,
        kAudioDevicePropertyScopeOutput,
        static_cast<AudioObjectPropertyElement>(0)
    };
    AudioValueRange range = { 32.0, 4096.0 };
    UInt32 rangeSize = sizeof(AudioValueRange);
    OSStatus rangeErr = AudioObjectGetPropertyData(dev, &rangeProp, 0, nullptr, &rangeSize, &range);
    if (rangeErr != noErr) {
        rangeProp.mScope = kAudioObjectPropertyScopeGlobal;
        rangeSize = sizeof(AudioValueRange);
        rangeErr = AudioObjectGetPropertyData(dev, &rangeProp, 0, nullptr, &rangeSize, &range);
    }
    if (rangeErr == noErr && range.mMaximum >= range.mMinimum) {
        int minF = std::max(32, static_cast<int>(std::ceil(range.mMinimum)));
        int maxF = std::min(4096, static_cast<int>(std::floor(range.mMaximum)));
        if (minF <= maxF) {
            desired = std::max(minF, std::min(maxF, desired));
        }
    }

    if (current == desired) {
        return current;
    }

    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        static_cast<AudioObjectPropertyElement>(0)
    };
    Boolean settable = false;
    if (AudioObjectIsPropertySettable(dev, &prop, &settable) != noErr || !settable) {
        prop.mScope = kAudioObjectPropertyScopeGlobal;
        settable = false;
        if (AudioObjectIsPropertySettable(dev, &prop, &settable) != noErr || !settable) {
            return current;
        }
    }

    UInt32 target = static_cast<UInt32>(desired);
    AudioObjectSetPropertyData(dev, &prop, 0, nullptr, sizeof(UInt32), &target);
    return [self bufferFrameSizeForDevice:deviceID];
}

+ (double)sampleRateForDevice:(unsigned int)deviceID {
    if (deviceID == kAudioObjectUnknown) return 44100.0;
    Float64 sr = 0.0;
    UInt32 size = sizeof(Float64);
    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    if (AudioObjectGetPropertyData(static_cast<AudioDeviceID>(deviceID), &prop, 0, nullptr, &size, &sr) != noErr || sr <= 0.0) {
        prop.mScope = kAudioDevicePropertyScopeOutput;
        AudioObjectGetPropertyData(static_cast<AudioDeviceID>(deviceID), &prop, 0, nullptr, &size, &sr);
    }
    return sr > 0.0 ? sr : 44100.0;
}

+ (double)setSampleRate:(double)sampleRate forDevice:(unsigned int)deviceID {
    if (deviceID == kAudioObjectUnknown || sampleRate <= 0.0) {
        return [self sampleRateForDevice:deviceID];
    }
    AudioDeviceID dev = static_cast<AudioDeviceID>(deviceID);
    double current = [self sampleRateForDevice:deviceID];
    if (std::fabs(current - sampleRate) < 1.0) {
        return current;
    }

    double desired = sampleRate;
    AudioObjectPropertyAddress availProp = {
        kAudioDevicePropertyAvailableNominalSampleRates,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    UInt32 availSize = 0;
    if (AudioObjectGetPropertyDataSize(dev, &availProp, 0, nullptr, &availSize) == noErr && availSize >= sizeof(AudioValueRange)) {
        std::vector<AudioValueRange> ranges(availSize / sizeof(AudioValueRange));
        if (AudioObjectGetPropertyData(dev, &availProp, 0, nullptr, &availSize, ranges.data()) == noErr) {
            double best = desired;
            double bestDist = 1e12;
            bool exact = false;
            for (const auto &r : ranges) {
                if (desired >= r.mMinimum - 1.0 && desired <= r.mMaximum + 1.0) {
                    best = desired;
                    exact = true;
                    break;
                }
                double cand = (desired < r.mMinimum) ? r.mMinimum : r.mMaximum;
                double d = std::fabs(cand - desired);
                if (d < bestDist) {
                    bestDist = d;
                    best = cand;
                }
            }
            if (!exact) desired = best;
        }
    }

    AudioObjectPropertyAddress prop = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        static_cast<AudioObjectPropertyElement>(0)
    };
    Boolean settable = false;
    if (AudioObjectIsPropertySettable(dev, &prop, &settable) != noErr || !settable) {
        prop.mScope = kAudioObjectPropertyScopeOutput;
        if (AudioObjectIsPropertySettable(dev, &prop, &settable) != noErr || !settable) {
            return current;
        }
    }

    Float64 target = static_cast<Float64>(desired);
    AudioObjectSetPropertyData(dev, &prop, 0, nullptr, sizeof(Float64), &target);
    return [self sampleRateForDevice:deviceID];
}

@end
