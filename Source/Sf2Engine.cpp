#include "Sf2Engine.h"
#include "NordBankDecoder.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <cstdlib>

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define NORD_HAVE_X86_SSE 1
#endif

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <pmmintrin.h>
#define NORD_HAVE_X86_SSE2_DAZ 1
#endif

#if defined(NORD_HAS_STB_VORBIS) && NORD_HAS_STB_VORBIS
extern "C" int stb_vorbis_decode_memory(const unsigned char* mem,
                                        int len,
                                        int* channels,
                                        int* sample_rate,
                                        short** output);
#endif

namespace nord {

ScopedFlushDenormals::ScopedFlushDenormals() noexcept {
#if defined(NORD_HAVE_X86_SSE)
    const unsigned int orig = _mm_getcsr();
    savedState_ = static_cast<uint64_t>(orig);
    unsigned int next = orig | 0x8000u; // FTZ (Flush To Zero)
#if defined(NORD_HAVE_X86_SSE2_DAZ)
    next |= 0x0040u; // DAZ (Denormals Are Zero)
#endif
    _mm_setcsr(next);
    active_ = true;
#elif defined(__aarch64__) && !defined(_MSC_VER)
    uint64_t orig = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(orig));
    savedState_ = orig;
    const uint64_t next = orig | (1ULL << 24); // FPCR.FZ
    __asm__ __volatile__("msr fpcr, %0" : : "r"(next));
    active_ = true;
#endif
}

ScopedFlushDenormals::~ScopedFlushDenormals() noexcept {
    if (!active_) return;
#if defined(NORD_HAVE_X86_SSE)
    _mm_setcsr(static_cast<unsigned int>(savedState_));
#elif defined(__aarch64__) && !defined(_MSC_VER)
    __asm__ __volatile__("msr fpcr, %0" : : "r"(savedState_));
#endif
}

namespace {
constexpr uint16_t kGenStartAddrsOffset = 0;
constexpr uint16_t kGenEndAddrsOffset = 1;
constexpr uint16_t kGenStartloopAddrsOffset = 2;
constexpr uint16_t kGenEndloopAddrsOffset = 3;
constexpr uint16_t kGenStartAddrsCoarseOffset = 4;
constexpr uint16_t kGenInitialFilterFc = 8;
constexpr uint16_t kGenEndAddrsCoarseOffset = 12;
constexpr uint16_t kGenPan = 17;
constexpr uint16_t kGenAttackVolEnv = 34;
constexpr uint16_t kGenHoldVolEnv = 35;
constexpr uint16_t kGenDecayVolEnv = 36;
constexpr uint16_t kGenSustainVolEnv = 37;
constexpr uint16_t kGenReleaseVolEnv = 38;
constexpr uint16_t kGenInstrument = 41;
constexpr uint16_t kGenKeyRange = 43;
constexpr uint16_t kGenVelRange = 44;
constexpr uint16_t kGenStartloopAddrsCoarseOffset = 45;
constexpr uint16_t kGenInitialAttenuation = 48;
constexpr uint16_t kGenEndloopAddrsCoarseOffset = 50;
constexpr uint16_t kGenCoarseTune = 51;
constexpr uint16_t kGenFineTune = 52;
constexpr uint16_t kGenSampleId = 53;
constexpr uint16_t kGenSampleModes = 54;
constexpr uint16_t kGenScaleTuning = 56;
constexpr uint16_t kGenOverridingRootKey = 58;

inline uint16_t readU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t readU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline bool matchFourCC(const uint8_t* p, const char* tag) noexcept {
    return p[0] == static_cast<uint8_t>(tag[0]) &&
           p[1] == static_cast<uint8_t>(tag[1]) &&
           p[2] == static_cast<uint8_t>(tag[2]) &&
           p[3] == static_cast<uint8_t>(tag[3]);
}

inline std::string readFixedAscii(const uint8_t* p, size_t maxLen) {
    size_t len = 0;
    while (len < maxLen && p[len] != 0)
        ++len;
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (p[i] >= 32 && p[i] <= 126)
            out.push_back(static_cast<char>(p[i]));
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

inline float timecentToSec(int tc, float minSec) noexcept {
    if (tc <= -12000)
        return minSec;
    const float clamped = static_cast<float>(std::clamp(tc, -12000, 8000));
    return std::max(minSec, std::pow(2.0f, clamped / 1200.0f));
}

inline float absCentToHz(int cents) noexcept {
    const float clamped = static_cast<float>(std::clamp(cents, 1500, 13500));
    return 8.1757989156f * std::pow(2.0f, clamped / 1200.0f);
}

inline float readPcmNormalized(const int16_t* samples,
                               const uint8_t* sm24,
                               bool hasSm24,
                               uint32_t idx) noexcept {
    constexpr float kInvI16 = 1.0f / 32768.0f;
    constexpr float kInvI24 = 1.0f / 8388608.0f;
    if (hasSm24) {
        const int32_t v = (static_cast<int32_t>(samples[idx]) << 8) |
                          static_cast<int32_t>(sm24[idx]);
        return static_cast<float>(v) * kInvI24;
    }
    return static_cast<float>(samples[idx]) * kInvI16;
}

inline float hermite4(float y0, float y1, float y2, float y3, float t) noexcept {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

struct Span {
    size_t offset = 0;
    size_t size = 0;
    bool valid() const noexcept { return size > 0; }
};
} // namespace

std::shared_ptr<const Sf2Bank> Sf2Bank::createDecodedBank(std::string sourceId,
                                                            std::string bankName,
                                                            std::vector<int16_t> samples,
                                                            std::vector<Sf2Preset> presets) {
    if (samples.empty() || presets.empty())
        return nullptr;
    auto bank = std::make_shared<Sf2Bank>();
    bank->sourceId_ = std::move(sourceId);
    bank->bankName_ = std::move(bankName);
    bank->samples_ = std::move(samples);
    bank->presets_ = std::move(presets);
    return bank;
}

std::shared_ptr<const Sf2Bank> Sf2Bank::parseFromMemory(const std::string& sourceId,
                                                        const void* rawData,
                                                        size_t sizeBytes,
                                                        std::string* outError) {
    auto setErr = [outError](const char* msg) {
        if (outError) *outError = msg;
    };

    if (!rawData || sizeBytes < 24) {
        setErr("Arquivo muito pequeno ou vazio");
        return nullptr;
    }

    if (NordBankDecoder::isCbinContainer(rawData, sizeBytes))
        return NordBankDecoder::parseFromMemory(sourceId, rawData, sizeBytes, outError);

    const auto* bytes = static_cast<const uint8_t*>(rawData);
    if (!matchFourCC(bytes, "RIFF") || !matchFourCC(bytes + 8, "sfbk")) {
        setErr("Cabecalho invalido (nao eh CBIN Nord nem RIFF/sfbk)");
        return nullptr;
    }

    Span smplSpan;
    Span sm24Span;
    std::unordered_map<std::string, Span> pdta;
    std::string bankName;
    uint16_t majorVersion = 2;

    size_t cursor = 12;
    while (cursor + 8 <= sizeBytes) {
        const uint8_t* hdr = bytes + cursor;
        const uint32_t size = readU32(hdr + 4);
        const size_t payloadStart = cursor + 8;
        const size_t payloadEnd = (static_cast<size_t>(size) > sizeBytes - payloadStart)
            ? sizeBytes
            : payloadStart + static_cast<size_t>(size);

        if (matchFourCC(hdr, "LIST") && payloadStart + 4 <= payloadEnd) {
            const uint8_t* listTag = bytes + payloadStart;
            const bool isInfo = matchFourCC(listTag, "INFO");
            const bool isSdta = matchFourCC(listTag, "sdta");
            const bool isPdta = matchFourCC(listTag, "pdta");

            size_t sub = payloadStart + 4;
            while (sub + 8 <= payloadEnd) {
                const uint8_t* sh = bytes + sub;
                const uint32_t subSize = readU32(sh + 4);
                const size_t subStart = sub + 8;
                const size_t subEnd = (static_cast<size_t>(subSize) > payloadEnd - subStart)
                    ? payloadEnd
                    : subStart + static_cast<size_t>(subSize);
                const size_t actualSize = subEnd - subStart;

                if (isInfo) {
                    if (matchFourCC(sh, "INAM")) {
                        bankName = readFixedAscii(bytes + subStart, actualSize);
                    } else if (matchFourCC(sh, "ifil") && actualSize >= 2) {
                        majorVersion = readU16(bytes + subStart);
                    }
                } else if (isSdta) {
                    if (matchFourCC(sh, "smpl")) smplSpan = { subStart, actualSize };
                    else if (matchFourCC(sh, "sm24")) sm24Span = { subStart, actualSize };
                } else if (isPdta) {
                    std::string tag(reinterpret_cast<const char*>(sh), 4);
                    pdta[tag] = { subStart, actualSize };
                }

                const size_t padded = static_cast<size_t>(subSize) + (subSize & 1u);
                if (padded > payloadEnd - subStart)
                    break;
                sub = subStart + padded;
            }
        }

        const size_t paddedSize = static_cast<size_t>(size) + (size & 1u);
        if (paddedSize > sizeBytes - payloadStart)
            break;
        cursor = payloadStart + paddedSize;
    }

    if (!smplSpan.valid()) {
        setErr("Chunk de audio smpl ausente no SoundFont");
        return nullptr;
    }

    const auto itPhdr = pdta.find("phdr");
    const auto itPbag = pdta.find("pbag");
    const auto itPgen = pdta.find("pgen");
    const auto itInst = pdta.find("inst");
    const auto itIbag = pdta.find("ibag");
    const auto itIgen = pdta.find("igen");
    const auto itShdr = pdta.find("shdr");

    if (itPhdr == pdta.end() || itPbag == pdta.end() || itPgen == pdta.end() ||
        itInst == pdta.end() || itIbag == pdta.end() || itIgen == pdta.end() ||
        itShdr == pdta.end()) {
        setErr("Tabelas pdta incompletas no SoundFont");
        return nullptr;
    }

    auto bank = std::make_shared<Sf2Bank>();
    bank->sourceId_ = sourceId;
    bank->bankName_ = bankName;

    // Parse shdr (46 bytes)
    const size_t shdrCount = itShdr->second.size / 46;
    if (shdrCount < 2) {
        setErr("Tabela shdr invalida no SoundFont");
        return nullptr;
    }
    bank->sampleHeaders_.reserve(shdrCount - 1);
    bool hasOggSample = false;
    for (size_t i = 0; i < shdrCount - 1; ++i) {
        const uint8_t* p = bytes + itShdr->second.offset + i * 46;
        Sf2SampleHeader h;
        h.name = readFixedAscii(p, 20);
        h.start = readU32(p + 20);
        h.end = readU32(p + 24);
        h.loopStart = readU32(p + 28);
        h.loopEnd = readU32(p + 32);
        h.sampleRate = readU32(p + 36);
        if (h.sampleRate == 0) h.sampleRate = 44100;
        h.originalPitch = p[40];
        h.correction = static_cast<int8_t>(p[41]);
        h.sampleLink = readU16(p + 42);
        h.sampleType = readU16(p + 44);
        if ((h.sampleType & 0x0010u) != 0)
            hasOggSample = true;
        bank->sampleHeaders_.push_back(std::move(h));
    }

    const bool isSf3 = hasOggSample || majorVersion >= 3 ||
                       (smplSpan.size >= 4 && matchFourCC(bytes + smplSpan.offset, "OggS"));

    if (!isSf3) {
        const size_t numSamples = smplSpan.size / 2;
        if (numSamples == 0) {
            setErr("Amostras PCM vazias no SoundFont");
            return nullptr;
        }
        bank->samples_.resize(numSamples);
        std::memcpy(bank->samples_.data(), bytes + smplSpan.offset, numSamples * sizeof(int16_t));
        // Optional 24-bit LSB subchunk (sm24)
        if (sm24Span.valid() && sm24Span.size >= numSamples) {
            bank->samples24Lsb_.resize(numSamples);
            std::memcpy(bank->samples24Lsb_.data(), bytes + sm24Span.offset, numSamples);
            bank->hasSm24_ = true;
        }
    } else {
       #if !defined(NORD_HAS_STB_VORBIS) || !NORD_HAS_STB_VORBIS
        setErr("SF3 Ogg Vorbis compilado sem stb_vorbis");
        return nullptr;
       #else
        size_t decodedOggCount = 0;
        for (auto& h : bank->sampleHeaders_) {
            const uint32_t newStart = static_cast<uint32_t>(bank->samples_.size());
            if ((h.sampleType & 0x0010u) != 0) {
                const size_t byteStart = std::min<size_t>(h.start, smplSpan.size);
                const size_t byteEnd = std::min<size_t>(std::max<size_t>(h.end, byteStart), smplSpan.size);
                const size_t byteLen = byteEnd - byteStart;
                int channels = 0;
                int sr = 0;
                short* pcmOut = nullptr;
                int frames = 0;
                if (byteLen >= 28 && matchFourCC(bytes + smplSpan.offset + byteStart, "OggS")) {
                    frames = stb_vorbis_decode_memory(
                        bytes + smplSpan.offset + byteStart,
                        static_cast<int>(byteLen),
                        &channels,
                        &sr,
                        &pcmOut);
                }
                if (frames > 0 && channels > 0 && pcmOut != nullptr) {
                    const size_t frameCount = static_cast<size_t>(frames);
                    const uint32_t newEnd = newStart + static_cast<uint32_t>(frameCount);
                    if (channels >= 2) {
                        // Preserve stereo Ogg stream in two contiguous slices without shifting shdr indices
                        const size_t baseSize = bank->samples_.size();
                        bank->samples_.resize(baseSize + frameCount * 2);
                        int16_t* dstL = bank->samples_.data() + baseSize;
                        int16_t* dstR = dstL + frameCount;
                        for (size_t f = 0; f < frameCount; ++f) {
                            dstL[f] = static_cast<int16_t>(pcmOut[f * static_cast<size_t>(channels)]);
                            dstR[f] = static_cast<int16_t>(pcmOut[f * static_cast<size_t>(channels) + 1]);
                        }
                        h.sf3DecodedStereo = true;
                        h.sf3RightStart = static_cast<uint32_t>(baseSize + frameCount);
                        h.sf3RightEnd = h.sf3RightStart + static_cast<uint32_t>(frameCount);
                    } else {
                        const size_t baseSize = bank->samples_.size();
                        bank->samples_.resize(baseSize + frameCount);
                        std::memcpy(bank->samples_.data() + baseSize, pcmOut, frameCount * sizeof(int16_t));
                    }
                    std::free(pcmOut);
                    const uint32_t relLs = h.loopStart;
                    const uint32_t relLe = h.loopEnd;
                    const bool validLoop = relLe > relLs && relLe <= static_cast<uint32_t>(frameCount);
                    h.start = newStart;
                    h.end = newEnd;
                    h.loopStart = validLoop ? newStart + relLs : newStart;
                    h.loopEnd = validLoop ? newStart + relLe : newEnd;
                    if (sr > 0) h.sampleRate = static_cast<uint32_t>(sr);
                    h.sampleType &= static_cast<uint16_t>(~0x0010u);
                    decodedOggCount++;
                } else {
                    if (pcmOut) std::free(pcmOut);
                    h.start = newStart;
                    h.end = newStart;
                    h.loopStart = newStart;
                    h.loopEnd = newStart;
                    h.sampleType &= static_cast<uint16_t>(~0x0010u);
                }
            } else {
                const size_t byteStart = std::min<size_t>(static_cast<size_t>(h.start) * 2, smplSpan.size);
                const size_t byteEnd = std::min<size_t>(std::max<size_t>(static_cast<size_t>(h.end) * 2, byteStart), smplSpan.size);
                const size_t count = (byteEnd - byteStart) / 2;
                const uint32_t newEnd = newStart + static_cast<uint32_t>(count);
                if (count > 0) {
                    const size_t oldSz = bank->samples_.size();
                    bank->samples_.resize(oldSz + count);
                    std::memcpy(bank->samples_.data() + oldSz, bytes + smplSpan.offset + byteStart, count * sizeof(int16_t));
                }
                const uint32_t relLs = h.loopStart >= h.start ? (h.loopStart - h.start) : 0;
                const uint32_t relLe = h.loopEnd >= h.start ? (h.loopEnd - h.start) : 0;
                const bool validLoop = relLe > relLs && relLe <= static_cast<uint32_t>(count);
                h.start = newStart;
                h.end = newEnd;
                h.loopStart = validLoop ? newStart + relLs : newStart;
                h.loopEnd = validLoop ? newStart + relLe : newEnd;
            }
        }
        if (bank->samples_.empty() || (hasOggSample && decodedOggCount == 0)) {
            setErr("Falha ao decodificar blocos Ogg Vorbis do SF3");
            return nullptr;
        }
       #endif
    }

    auto readBags = [bytes](const Span& s) {
        const size_t count = s.size / 4;
        std::vector<uint16_t> out(count);
        for (size_t i = 0; i < count; ++i)
            out[i] = readU16(bytes + s.offset + i * 4);
        return out;
    };

    struct GenEntry { uint16_t op; uint16_t val; };
    auto readGens = [bytes](const Span& s) {
        const size_t count = s.size / 4;
        std::vector<GenEntry> out(count);
        for (size_t i = 0; i < count; ++i) {
            out[i].op = readU16(bytes + s.offset + i * 4);
            out[i].val = readU16(bytes + s.offset + i * 4 + 2);
        }
        return out;
    };

    const auto pbags = readBags(itPbag->second);
    const auto pgens = readGens(itPgen->second);
    const auto ibags = readBags(itIbag->second);
    const auto igens = readGens(itIgen->second);

    const size_t instCount = itInst->second.size / 22;
    std::vector<uint16_t> instBagNdx(instCount, 0);
    for (size_t i = 0; i < instCount; ++i) {
        instBagNdx[i] = readU16(bytes + itInst->second.offset + i * 22 + 20);
    }

    struct RawInstZone {
        int keyLo = 0, keyHi = 127;
        int velLo = 0, velHi = 127;
        int sampleId = -1;
        std::unordered_map<uint16_t, uint16_t> gens;
    };

    std::vector<std::vector<RawInstZone>> instZones;
    if (instCount > 1) {
        instZones.resize(instCount - 1);
        for (size_t i = 0; i < instCount - 1; ++i) {
            const size_t bStart = instBagNdx[i];
            const size_t bEnd = std::min(static_cast<size_t>(instBagNdx[i + 1]), ibags.size());
            std::unordered_map<uint16_t, uint16_t> globalGens;
            bool hasGlobal = false;

            for (size_t b = bStart; b < bEnd && b + 1 < ibags.size(); ++b) {
                const size_t gStart = ibags[b];
                const size_t gEnd = std::min(igens.size(), static_cast<size_t>(ibags[b + 1]));
                std::unordered_map<uint16_t, uint16_t> localGens;
                int sampleId = -1;

                for (size_t g = gStart; g < gEnd; ++g) {
                    if (igens[g].op == kGenSampleId) {
                        sampleId = static_cast<int>(igens[g].val);
                    } else {
                        localGens[igens[g].op] = igens[g].val;
                    }
                }

                if (b == bStart && sampleId < 0) {
                    globalGens = std::move(localGens);
                    hasGlobal = true;
                    continue;
                }

                if (sampleId < 0 || static_cast<size_t>(sampleId) >= bank->sampleHeaders_.size())
                    continue;

                RawInstZone rz;
                if (hasGlobal) rz.gens = globalGens;
                for (const auto& kv : localGens)
                    rz.gens[kv.first] = kv.second;

                if (auto it = rz.gens.find(kGenKeyRange); it != rz.gens.end()) {
                    rz.keyLo = it->second & 0xff;
                    rz.keyHi = (it->second >> 8) & 0xff;
                }
                if (auto it = rz.gens.find(kGenVelRange); it != rz.gens.end()) {
                    rz.velLo = it->second & 0xff;
                    rz.velHi = (it->second >> 8) & 0xff;
                }
                rz.sampleId = sampleId;
                instZones[i].push_back(std::move(rz));
            }
        }
    }

    const size_t phdrCount = itPhdr->second.size / 38;
    if (phdrCount < 2) {
        setErr("SoundFont sem presets (phdr)");
        return nullptr;
    }

    for (size_t p = 0; p < phdrCount - 1; ++p) {
        const uint8_t* ptr = bytes + itPhdr->second.offset + p * 38;
        const std::string name = readFixedAscii(ptr, 20);
        if (name.empty() || name == "EOP")
            continue;

        Sf2Preset preset;
        preset.name = name;
        preset.preset = static_cast<int>(readU16(ptr + 20));
        preset.bank = static_cast<int>(readU16(ptr + 22));
        if (p + 1 >= phdrCount)
            break;
        const size_t pBagStart = readU16(ptr + 24);
        const size_t pBagEnd = std::min(static_cast<size_t>(readU16(ptr + 38 + 24)), pbags.size());

        std::unordered_map<uint16_t, uint16_t> pGlobalGens;
        bool hasPGlobal = false;

        for (size_t b = pBagStart; b < pBagEnd && b + 1 < pbags.size(); ++b) {
            const size_t gStart = pbags[b];
            const size_t gEnd = std::min(pgens.size(), static_cast<size_t>(pbags[b + 1]));
            std::unordered_map<uint16_t, uint16_t> localPGens;
            int instIdx = -1;

            for (size_t g = gStart; g < gEnd; ++g) {
                if (pgens[g].op == kGenInstrument) {
                    instIdx = static_cast<int>(pgens[g].val);
                } else {
                    localPGens[pgens[g].op] = pgens[g].val;
                }
            }

            if (b == pBagStart && instIdx < 0) {
                pGlobalGens = std::move(localPGens);
                hasPGlobal = true;
                continue;
            }

            if (instIdx < 0 || static_cast<size_t>(instIdx) >= instZones.size())
                continue;

            std::unordered_map<uint16_t, uint16_t> mergedPGens;
            if (hasPGlobal) mergedPGens = pGlobalGens;
            for (const auto& kv : localPGens)
                mergedPGens[kv.first] = kv.second;

            int pKeyLo = 0, pKeyHi = 127;
            int pVelLo = 0, pVelHi = 127;
            if (auto it = mergedPGens.find(kGenKeyRange); it != mergedPGens.end()) {
                pKeyLo = it->second & 0xff;
                pKeyHi = (it->second >> 8) & 0xff;
            }
            if (auto it = mergedPGens.find(kGenVelRange); it != mergedPGens.end()) {
                pVelLo = it->second & 0xff;
                pVelHi = (it->second >> 8) & 0xff;
            }

            auto getPAdd = [&mergedPGens](uint16_t op) -> int {
                auto it = mergedPGens.find(op);
                return it != mergedPGens.end() ? static_cast<int>(static_cast<int16_t>(it->second)) : 0;
            };

            for (const auto& iz : instZones[static_cast<size_t>(instIdx)]) {
                const int keyLo = std::max(pKeyLo, iz.keyLo);
                const int keyHi = std::min(pKeyHi, iz.keyHi);
                const int velLo = std::max(pVelLo, iz.velLo);
                const int velHi = std::min(pVelHi, iz.velHi);
                if (keyLo > keyHi || velLo > velHi)
                    continue;

                const auto& sh = bank->sampleHeaders_[static_cast<size_t>(iz.sampleId)];
                if ((sh.sampleType & 0x0010) != 0)
                    continue;

                auto getI = [&iz](uint16_t op, int def = 0) -> int {
                    auto it = iz.gens.find(op);
                    return it != iz.gens.end() ? static_cast<int>(static_cast<int16_t>(it->second)) : def;
                };

                const int64_t startOff = static_cast<int64_t>(getI(kGenStartAddrsOffset, 0)) +
                                         static_cast<int64_t>(getI(kGenStartAddrsCoarseOffset, 0)) * 32768;
                const int64_t endOff = static_cast<int64_t>(getI(kGenEndAddrsOffset, 0)) +
                                       static_cast<int64_t>(getI(kGenEndAddrsCoarseOffset, 0)) * 32768;
                const int64_t loopStartOff = static_cast<int64_t>(getI(kGenStartloopAddrsOffset, 0)) +
                                             static_cast<int64_t>(getI(kGenStartloopAddrsCoarseOffset, 0)) * 32768;
                const int64_t loopEndOff = static_cast<int64_t>(getI(kGenEndloopAddrsOffset, 0)) +
                                           static_cast<int64_t>(getI(kGenEndloopAddrsCoarseOffset, 0)) * 32768;

                const int64_t totalSamples = static_cast<int64_t>(bank->samples_.size());
                const int64_t effStart = std::clamp<int64_t>(static_cast<int64_t>(sh.start) + startOff, 0, totalSamples);
                const int64_t effEnd = std::clamp<int64_t>(static_cast<int64_t>(sh.end) + endOff, 0, totalSamples);
                if (effEnd <= effStart)
                    continue;

                const int64_t effLoopStart = static_cast<int64_t>(sh.loopStart) + loopStartOff;
                const int64_t effLoopEnd = static_cast<int64_t>(sh.loopEnd) + loopEndOff;

                Sf2Zone z;
                z.keyLo = keyLo;
                z.keyHi = keyHi;
                z.velLo = velLo;
                z.velHi = velHi;
                z.sampleId = iz.sampleId;
                z.sampleRate = sh.sampleRate;
                z.start = static_cast<uint32_t>(effStart);
                z.end = static_cast<uint32_t>(effEnd);
                z.sampleType = sh.sampleType;
                z.sampleLink = sh.sampleLink;

                const int overrideRoot = getI(kGenOverridingRootKey, -1);
                z.rootKey = (overrideRoot >= 0 && overrideRoot <= 127)
                    ? overrideRoot
                    : (sh.originalPitch <= 127 ? static_cast<int>(sh.originalPitch) : 60);

                z.coarseTune = getI(kGenCoarseTune, 0) + getPAdd(kGenCoarseTune);
                z.fineTune = getI(kGenFineTune, 0) + getPAdd(kGenFineTune);
                z.chCorrection = static_cast<int>(sh.correction);
                z.scaleTuning = std::max(0, getI(kGenScaleTuning, 100) + getPAdd(kGenScaleTuning));

                const int attenCb = std::clamp(getI(kGenInitialAttenuation, 0) + getPAdd(kGenInitialAttenuation), 0, 1440);
                z.attenuationGain = std::pow(10.0f, -static_cast<float>(attenCb) / 200.0f);

                const int panRaw = std::clamp(getI(kGenPan, 0) + getPAdd(kGenPan), -500, 500);
                z.pan = static_cast<float>(panRaw) / 500.0f;

                const int fcCents = getI(kGenInitialFilterFc, 13500) + getPAdd(kGenInitialFilterFc);
                z.filterFcHz = absCentToHz(fcCents);

                z.attackSec = timecentToSec(getI(kGenAttackVolEnv, -12000) + getPAdd(kGenAttackVolEnv), 0.002f);
                z.holdSec = timecentToSec(getI(kGenHoldVolEnv, -12000) + getPAdd(kGenHoldVolEnv), 0.0f);
                z.decaySec = timecentToSec(getI(kGenDecayVolEnv, -12000) + getPAdd(kGenDecayVolEnv), 0.005f);
                const int sustainCb = std::clamp(getI(kGenSustainVolEnv, 0) + getPAdd(kGenSustainVolEnv), 0, 1000);
                z.sustainLevel = sustainCb >= 980 ? 0.001f : std::pow(10.0f, -static_cast<float>(sustainCb) / 200.0f);
                z.releaseSec = timecentToSec(getI(kGenReleaseVolEnv, -12000) + getPAdd(kGenReleaseVolEnv), 0.02f);

                int mode = 0;
                if (auto it = iz.gens.find(kGenSampleModes); it != iz.gens.end())
                    mode = static_cast<int>(it->second & 0x3u);

                const bool validLoop = (mode == 1 || mode == 3) &&
                                       effLoopEnd > effLoopStart &&
                                       effLoopStart >= effStart &&
                                       effLoopEnd <= effEnd;
                z.sampleModes = validLoop ? mode : 0;
                z.loopStart = validLoop ? static_cast<uint32_t>(effLoopStart) : z.start;
                z.loopEnd = validLoop ? static_cast<uint32_t>(effLoopEnd) : z.end;

                if (sh.sf3DecodedStereo && sh.sf3RightEnd > sh.sf3RightStart && sh.sf3RightEnd <= bank->samples_.size()) {
                    const float basePan = z.pan;
                    const float leftScale = std::clamp(1.0f - basePan, 0.0f, 1.0f);
                    const float rightScale = std::clamp(1.0f + basePan, 0.0f, 1.0f);

                    Sf2Zone zl = z;
                    zl.pan = -1.0f;
                    zl.sampleType = 4;
                    zl.attenuationGain *= leftScale;

                    Sf2Zone zr = z;
                    const uint32_t rDelta = sh.sf3RightStart - sh.start;
                    zr.start = std::min<uint32_t>(z.start + rDelta, sh.sf3RightEnd);
                    zr.end = std::min<uint32_t>(z.end + rDelta, sh.sf3RightEnd);
                    zr.loopStart = validLoop ? std::min<uint32_t>(z.loopStart + rDelta, zr.end) : zr.start;
                    zr.loopEnd = validLoop ? std::min<uint32_t>(z.loopEnd + rDelta, zr.end) : zr.end;
                    zr.pan = 1.0f;
                    zr.sampleType = 2;
                    zr.attenuationGain *= rightScale;

                    preset.zones.push_back(std::move(zl));
                    preset.zones.push_back(std::move(zr));
                } else {
                    preset.zones.push_back(z);
                }
            }
        }

        bank->presets_.push_back(std::move(preset));
    }

    if (bank->empty()) {
        setErr("SoundFont sem presets ou zonas PCM validas");
        return nullptr;
    }

    return bank;
}

const Sf2Preset* Sf2Bank::findPreset(int bank, int preset) const {
    for (const auto& p : presets_) {
        if (p.bank == bank && p.preset == preset)
            return &p;
    }
    if (bank == 0 && preset == 0 && !presets_.empty())
        return &presets_[0];
    return nullptr;
}

// =============================================================================
// Sf2VoicePool
// =============================================================================

void Sf2VoicePool::retireVoiceBank(Sf2Voice& v) noexcept {
    if (!v.bank) return;
    const Sf2Bank* raw = v.bank.get();
    const size_t count = retiredCount_.load(std::memory_order_relaxed);
    const size_t capped = std::min(count, kRetiredCapacity);
    // Deduplicate raw pointer so repeated deaths of the same active bank never fill the ring.
    for (size_t i = 0; i < capped; ++i) {
        if (retiredBanks_[i].get() == raw) {
            return;
        }
    }
    if (count < kRetiredCapacity) {
        retiredBanks_[count] = std::move(v.bank);
        retiredCount_.store(count + 1, std::memory_order_relaxed);
    }
}

void Sf2VoicePool::releaseStealSiblings(const Sf2Voice& stolen) noexcept {
    if (stolen.pairId == 0) return;
    for (auto& v : voices_) {
        if (&v != &stolen && v.active && v.pairId == stolen.pairId &&
            v.section == stolen.section && v.midiNote == stolen.midiNote) {
            v.active = false;
            v.held = false;
            v.releasing = false;
            v.envStage = 0;
            v.envLevel = 0.0f;
            v.pairId = 0;
            retireVoiceBank(v);
        }
    }
}

void Sf2VoicePool::reclaimRetiredBanks(std::array<std::shared_ptr<const Sf2Bank>, kRetiredCapacity>& outFreed) {
    const size_t count = retiredCount_.exchange(0, std::memory_order_relaxed);
    const size_t capped = std::min(count, kRetiredCapacity);
    for (size_t i = 0; i < capped; ++i) {
        outFreed[i] = std::move(retiredBanks_[i]);
    }
    // Also clear any deduplicated bank reference still attached to an inactive voice slot.
    size_t writeIdx = capped;
    for (auto& v : voices_) {
        if (!v.active && v.bank) {
            if (writeIdx < kRetiredCapacity) {
                outFreed[writeIdx++] = std::move(v.bank);
            }
        }
    }
}

void Sf2VoicePool::reclaimRetiredBanks() {
    std::array<std::shared_ptr<const Sf2Bank>, kRetiredCapacity> freed{};
    reclaimRetiredBanks(freed);
}

void Sf2VoicePool::reset() {
    for (auto& v : voices_) {
        v.active = false;
        v.held = false;
        v.releasing = false;
        v.envStage = 0;
        v.envLevel = 0.0f;
        retireVoiceBank(v);
    }
}

Sf2Voice* Sf2VoicePool::allocateVoice(size_t maxActiveVoices) {
    const size_t cap = std::clamp<size_t>(maxActiveVoices, 1, kMaxVoices);
    size_t activeCount = 0;
    Sf2Voice* freeSlot = nullptr;
    Sf2Voice* bestSteal = nullptr;
    float minScore = 999.0f;

    for (auto& v : voices_) {
        if (!v.active) {
            if (!freeSlot) freeSlot = &v;
            continue;
        }
        ++activeCount;
        const float score = v.envLevel + (v.held ? 2.0f : 0.0f) + (v.releasing ? 0.0f : 0.5f);
        if (score < minScore) {
            minScore = score;
            bestSteal = &v;
        }
    }

    if (freeSlot && activeCount < cap) {
        return freeSlot;
    }
    return bestSteal ? bestSteal : (freeSlot ? freeSlot : &voices_[0]);
}

void Sf2VoicePool::triggerNote(Sf2SectionKind section,
                               const std::shared_ptr<const Sf2Bank>& bank,
                               int bankNum,
                               int presetNum,
                               int midiNote,
                               float velocity) {
    if (!bank || bank->empty())
        return;

    const auto* preset = bank->findPreset(bankNum, presetNum);
    if (!preset)
        return;

    const int vel127 = std::clamp(static_cast<int>(std::lround(velocity * 127.0f)), 1, 127);

    // Stop prior held voice on same note + section cleanly before spawning
    for (auto& v : voices_) {
        if (v.active && v.midiNote == midiNote && v.section == section) {
            v.held = false;
            v.releasing = true;
            v.envStage = 5;
        }
    }

    // Fixed-size stack pointer list to avoid heap allocation during note trigger
    std::array<const Sf2Zone*, 32> matched{};
    size_t matchedCount = 0;

    for (const auto& zone : preset->zones) {
        if (midiNote >= zone.keyLo && midiNote <= zone.keyHi &&
            vel127 >= zone.velLo && vel127 <= zone.velHi) {
            if (matchedCount < matched.size())
                matched[matchedCount++] = &zone;
        }
    }

    // Fallback stage 1: key matches, pick closest velocity layer(s)
    if (matchedCount == 0) {
        int bestVelDist = 10000;
        for (const auto& zone : preset->zones) {
            if (midiNote < zone.keyLo || midiNote > zone.keyHi)
                continue;
            const int dVel = vel127 < zone.velLo ? (zone.velLo - vel127)
                           : (vel127 > zone.velHi ? (vel127 - zone.velHi) : 0);
            if (dVel < bestVelDist) {
                bestVelDist = dVel;
                matchedCount = 0;
                matched[matchedCount++] = &zone;
            } else if (dVel == bestVelDist && matchedCount < matched.size()) {
                matched[matchedCount++] = &zone;
            }
        }
    }

    // Fallback stage 2: nearest key zone(s) across the entire preset
    if (matchedCount == 0) {
        int bestKeyDist = 10000;
        int bestVelDist = 10000;
        for (const auto& zone : preset->zones) {
            const int dKey = midiNote < zone.keyLo ? (zone.keyLo - midiNote)
                           : (midiNote > zone.keyHi ? (midiNote - zone.keyHi) : 0);
            const int dVel = vel127 < zone.velLo ? (zone.velLo - vel127)
                           : (vel127 > zone.velHi ? (vel127 - zone.velHi) : 0);
            if (dKey < bestKeyDist || (dKey == bestKeyDist && dVel < bestVelDist)) {
                bestKeyDist = dKey;
                bestVelDist = dVel;
                matchedCount = 0;
                matched[matchedCount++] = &zone;
            } else if (dKey == bestKeyDist && dVel == bestVelDist && matchedCount < matched.size()) {
                matched[matchedCount++] = &zone;
            }
        }
    }

    const uint32_t pairId = (matchedCount > 1) ? (nextPairId_ ? nextPairId_++ : (nextPairId_ = 2, 1u)) : 0u;

    for (size_t i = 0; i < matchedCount; ++i) {
        const auto& zone = *matched[i];
        auto* v = allocateVoice(maxActiveVoices_.load(std::memory_order_relaxed));
        if (v->active && v->pairId != 0) {
            // Avoid stealing only one channel of a stereo pair and leaving the sibling orphaned.
            releaseStealSiblings(*v);
        }
        if (v->bank && v->bank.get() != bank.get()) {
            retireVoiceBank(*v);
        }
        v->active = true;
        v->held = true;
        v->releasing = false;
        v->midiNote = midiNote;
        v->section = section;
        v->bank = bank;
        v->zone = zone;
        v->position = static_cast<double>(zone.start);
        v->pairId = pairId;

        const double semitones =
            static_cast<double>(midiNote - zone.rootKey) * (static_cast<double>(zone.scaleTuning) / 100.0) +
            static_cast<double>(zone.coarseTune) +
            static_cast<double>(zone.fineTune + zone.chCorrection) / 100.0;
        v->stepBase = std::pow(2.0, semitones / 12.0) * static_cast<double>(zone.sampleRate);

        v->velocityGain = std::clamp(velocity, 0.08f, 1.0f) * zone.attenuationGain;
        v->envStage = 1;
        v->envLevel = 0.0f;
        v->holdElapsedSec = 0.0f;
        v->filterZ = 0.0f;
        v->lfoPhase = 0.0;
    }
}

void Sf2VoicePool::releaseNote(int midiNote, bool sustainDown) {
    for (auto& v : voices_) {
        if (v.active && v.midiNote == midiNote) {
            v.held = false;
            if (!sustainDown) {
                v.releasing = true;
                v.envStage = 5;
            }
        }
    }
}

void Sf2VoicePool::releaseNote(Sf2SectionKind section, int midiNote, bool sustainDown) {
    for (auto& v : voices_) {
        if (v.active && v.section == section && v.midiNote == midiNote) {
            v.held = false;
            if (!sustainDown) {
                v.releasing = true;
                v.envStage = 5;
            }
        }
    }
}

void Sf2VoicePool::releaseSustained() {
    for (auto& v : voices_) {
        if (v.active && !v.held) {
            v.releasing = true;
            v.envStage = 5;
        }
    }
}

void Sf2VoicePool::releaseSustained(Sf2SectionKind section) {
    for (auto& v : voices_) {
        if (v.active && v.section == section && !v.held) {
            v.releasing = true;
            v.envStage = 5;
        }
    }
}

void Sf2VoicePool::releaseSection(Sf2SectionKind section) {
    for (auto& v : voices_) {
        if (v.active && v.section == section) {
            v.held = false;
            v.releasing = true;
            v.envStage = 5;
        }
    }
}

void Sf2VoicePool::stopSection(Sf2SectionKind section) {
    for (auto& v : voices_) {
        if (v.active && v.section == section) {
            v.active = false;
            v.held = false;
            v.releasing = false;
            v.envStage = 0;
            v.envLevel = 0.0f;
            retireVoiceBank(v);
        }
    }
}

void Sf2VoicePool::renderSplit(const Sf2RenderBuses& buses, const Sf2RenderParams& params, int numSamples) {
    if (numSamples <= 0) return;

    ScopedFlushDenormals ftzGuard;
    setMaxActiveVoices(params.maxActiveVoices);

    const float sr = static_cast<float>(std::max(8000.0, params.hostSampleRate));
    const float dt = 1.0f / sr;
    const double invHostSr = 1.0 / static_cast<double>(sr);
    constexpr float kTwoPi = 6.28318530718f;

    const float synthFc = 120.0f * std::pow(160.0f, std::clamp(params.synthCutoff, 0.02f, 1.0f));
    const float pianoFc = 2600.0f + params.pianoBright * 16500.0f;

    for (auto& v : voices_) {
        if (!v.active || !v.bank) {
            v.active = false;
            continue;
        }

        const auto& samples = v.bank->getSamples();
        const auto& sm24Vec = v.bank->getSamples24Lsb();
        const bool hasSm24 = v.bank->has24BitExtension() && sm24Vec.size() >= samples.size();
        const int16_t* pcmPtr = samples.data();
        const uint8_t* sm24Ptr = hasSm24 ? sm24Vec.data() : nullptr;

        const auto& z = v.zone;
        if (z.end <= z.start || z.end > samples.size()) {
            v.active = false;
            retireVoiceBank(v);
            continue;
        }

        const size_t secIdx = static_cast<size_t>(v.section);
        const bool isOrgan = (v.section == Sf2SectionKind::Organ);
        const bool isPiano = (v.section == Sf2SectionKind::PianoA || v.section == Sf2SectionKind::PianoB);
        const float layerGain = (secIdx < kNumSf2Sections) ? params.sectionGains[secIdx] : 1.0f;
        const float pitchBendRatio = (secIdx < kNumSf2Sections) ? params.pitchBendRatios[secIdx] : 1.0f;
        const float modWheel = (secIdx < kNumSf2Sections) ? std::clamp(params.modWheels[secIdx], 0.0f, 1.0f) : 0.0f;

        float* outL = nullptr;
        float* outR = nullptr;
        switch (v.section) {
            case Sf2SectionKind::Organ:    outL = buses.organL;    outR = buses.organR;    break;
            case Sf2SectionKind::PianoA:   outL = buses.pianoAL;   outR = buses.pianoAR;   break;
            case Sf2SectionKind::PianoB:   outL = buses.pianoBL;   outR = buses.pianoBR;   break;
            case Sf2SectionKind::SynthA:   outL = buses.synthAL;   outR = buses.synthAR;   break;
            case Sf2SectionKind::SynthB:   outL = buses.synthBL;   outR = buses.synthBR;   break;
            case Sf2SectionKind::SynthC:   outL = buses.synthCL;   outR = buses.synthCR;   break;
            case Sf2SectionKind::StringsB: outL = buses.stringsBL; outR = buses.stringsBR; break;
        }
        if (!outL || !outR)
            continue;

        const float atkSec = (isPiano || isOrgan) ? z.attackSec : std::max(z.attackSec, 0.002f + params.synthAttack * 0.9f);
        const float relSec = isOrgan
            ? std::max(z.releaseSec, 0.045f)
            : (isPiano
                ? std::max(z.releaseSec, params.pianoSoftRelease ? 0.55f : 0.18f)
                : std::max(z.releaseSec, 0.03f + params.synthRelease * 1.4f));

        const float atkStep = dt / std::max(0.002f, atkSec);
        const float decStep = dt / std::max(0.005f, z.decaySec);
        const float relStep = dt / std::max(0.012f, relSec);

        const float panAngle = (std::clamp(z.pan, -1.0f, 1.0f) + 1.0f) * 0.78539816f;
        const float panL = std::cos(panAngle);
        const float panR = std::sin(panAngle);

        const float effFc = isOrgan
            ? z.filterFcHz
            : std::min(z.filterFcHz, isPiano ? pianoFc : synthFc);
        const bool applyLp = (effFc < sr * 0.42f);
        const float lpCoeff = applyLp ? std::clamp(kTwoPi * effFc * dt / (1.0f + kTwoPi * effFc * dt), 0.01f, 0.99f) : 1.0f;

        const double baseStep = v.stepBase * invHostSr * static_cast<double>(pitchBendRatio);
        const bool applyVibrato = (modWheel > 0.005f);
        constexpr double kVibFreqHz = 5.5;
        const double lfoInc = kVibFreqHz * invHostSr;
        const double vibDepthRatio = static_cast<double>(modWheel) * 0.0175; // ~30 cents max
        const uint32_t maxIdx = z.end - 1;
        const uint32_t loopLen = (z.loopEnd > z.loopStart) ? (z.loopEnd - z.loopStart) : 0;
        const double loopEndD = static_cast<double>(z.loopEnd);
        const double loopLenD = static_cast<double>(loopLen);
        const bool loopAllowed = (loopLen > 0) && (z.sampleModes == 1 || z.sampleModes == 3);
        const float gainScale = v.velocityGain * layerGain * 0.65f;
        const bool useHermite = params.useHermiteInterpolation;

        for (int s = 0; s < numSamples; ++s) {
            if (v.envStage == 1) {
                v.envLevel += atkStep;
                if (v.envLevel >= 1.0f) {
                    v.envLevel = 1.0f;
                    v.envStage = (z.holdSec > 0.001f) ? 2 : 3;
                }
            } else if (v.envStage == 2) {
                v.holdElapsedSec += dt;
                if (v.holdElapsedSec >= z.holdSec)
                    v.envStage = 3;
            } else if (v.envStage == 3) {
                v.envLevel -= (1.0f - z.sustainLevel) * decStep;
                if (v.envLevel <= z.sustainLevel) {
                    v.envLevel = z.sustainLevel;
                    v.envStage = 4;
                }
            } else if (v.envStage == 5) {
                v.envLevel -= relStep;
                if (v.envLevel <= 0.0004f) {
                    v.envLevel = 0.0f;
                    v.active = false;
                    retireVoiceBank(v);
                    break;
                }
            }

            const bool loopActive = loopAllowed && (z.sampleModes == 1 || !v.releasing);
            if (v.position >= static_cast<double>(maxIdx)) {
                if (loopActive) {
                    while (v.position >= loopEndD)
                        v.position -= loopLenD;
                } else {
                    v.active = false;
                    retireVoiceBank(v);
                    break;
                }
            }

            const uint32_t idx1 = static_cast<uint32_t>(v.position);
            uint32_t idx2 = idx1 + 1;
            if (loopActive && idx2 >= z.loopEnd) {
                idx2 = z.loopStart;
            } else if (idx2 > maxIdx) {
                idx2 = maxIdx;
            }

            const float frac = static_cast<float>(v.position - static_cast<double>(idx1));
            float sampleVal = 0.0f;

            if (useHermite) {
                uint32_t idx0 = (idx1 > z.start) ? (idx1 - 1) : (loopActive ? (z.loopEnd - 1) : z.start);
                uint32_t idx3 = idx2 + 1;
                if (loopActive && idx3 >= z.loopEnd) {
                    idx3 = z.loopStart;
                } else if (idx3 > maxIdx) {
                    idx3 = maxIdx;
                }
                const float y0 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx0);
                const float y1 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx1);
                const float y2 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx2);
                const float y3 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx3);
                sampleVal = hermite4(y0, y1, y2, y3, frac);
            } else {
                const float s1 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx1);
                const float s2 = readPcmNormalized(pcmPtr, sm24Ptr, hasSm24, idx2);
                sampleVal = s1 + (s2 - s1) * frac;
            }

            if (applyLp) {
                v.filterZ += lpCoeff * (sampleVal - v.filterZ);
                sampleVal = v.filterZ;
            }

            const float amp = sampleVal * v.envLevel * gainScale;
            outL[s] += amp * panL;
            outR[s] += amp * panR;

            double step = baseStep;
            if (applyVibrato) {
                v.lfoPhase += lfoInc;
                if (v.lfoPhase >= 1.0) v.lfoPhase -= 1.0;
                // Smooth triangle LFO (-1..+1) — zero trig calls per sample
                const double tri = (v.lfoPhase < 0.5) ? (4.0 * v.lfoPhase - 1.0) : (3.0 - 4.0 * v.lfoPhase);
                step = baseStep * (1.0 + tri * vibDepthRatio);
            }
            v.position += step;
            if (loopActive && v.position >= loopEndD) {
                while (v.position >= loopEndD)
                    v.position -= loopLenD;
            }
        }
    }
}

void Sf2VoicePool::render(float* organOutL,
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
                          float synthRelease) {
    Sf2RenderBuses buses;
    buses.organL = organOutL;
    buses.organR = organOutR;
    buses.pianoAL = pianoOutL;
    buses.pianoAR = pianoOutR;
    buses.pianoBL = pianoOutL;
    buses.pianoBR = pianoOutR;
    buses.synthAL = synthOutL;
    buses.synthAR = synthOutR;
    buses.synthBL = synthOutL;
    buses.synthBR = synthOutR;
    buses.synthCL = synthOutL;
    buses.synthCR = synthOutR;
    buses.stringsBL = synthOutL;
    buses.stringsBR = synthOutR;

    Sf2RenderParams params;
    params.hostSampleRate = hostSampleRate;
    params.sectionGains = { organLevel, pianoLevelA, pianoLevelB, synthLevelA, synthLevelB, synthLevelC, synthLevelC };
    params.pitchBendRatios = { pitchBendRatio, pitchBendRatio, pitchBendRatio, pitchBendRatio, pitchBendRatio, pitchBendRatio, pitchBendRatio };
    params.pianoBright = pianoBright;
    params.pianoSoftRelease = pianoSoftRelease;
    params.synthCutoff = synthCutoff;
    params.synthAttack = synthAttack;
    params.synthRelease = synthRelease;
    renderSplit(buses, params, numSamples);
}

} // namespace nord
