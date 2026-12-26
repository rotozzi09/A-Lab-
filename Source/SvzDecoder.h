#pragma once

#include "Sf2Engine.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nord {

class SvzDecoder {
public:
    static bool isSvzContainer(const uint8_t* data, size_t size) noexcept {
        return data != nullptr && size >= 0x60u && std::memcmp(data, "SVZa", 4) == 0;
    }

    static std::shared_ptr<const Sf2Bank> parseFromMemory(const std::string& sourceId,
                                                          const uint8_t* bytes,
                                                          size_t size,
                                                          std::string* outError = nullptr) {
        auto setErr = [outError](const std::string& msg) {
            if (outError) *outError = msg;
        };

        if (!isSvzContainer(bytes, size)) {
            setErr("Arquivo .svz invalido (cabecalho SVZa ausente ou truncado).");
            return nullptr;
        }

        auto readU16LE = [bytes, size](size_t off) -> uint16_t {
            if (off + 2u > size) return 0;
            return static_cast<uint16_t>(bytes[off]) |
                   (static_cast<uint16_t>(bytes[off + 1u]) << 8);
        };
        auto readU32LE = [bytes, size](size_t off) -> uint32_t {
            if (off + 4u > size) return 0;
            return static_cast<uint32_t>(bytes[off]) |
                   (static_cast<uint32_t>(bytes[off + 1u]) << 8) |
                   (static_cast<uint32_t>(bytes[off + 2u]) << 16) |
                   (static_cast<uint32_t>(bytes[off + 3u]) << 24);
        };
        auto readI16LE = [bytes, size](size_t off) -> int16_t {
            if (off + 2u > size) return 0;
            const uint16_t v = static_cast<uint16_t>(bytes[off]) |
                               (static_cast<uint16_t>(bytes[off + 1u]) << 8);
            return static_cast<int16_t>(v);
        };
        auto readCStr = [bytes, size](size_t off, size_t maxLen) -> std::string {
            std::string out;
            out.reserve(maxLen);
            for (size_t i = 0; i < maxLen && (off + i) < size; ++i) {
                const uint8_t c = bytes[off + i];
                if (c == 0) break;
                out.push_back((c >= 32 && c < 127) ? static_cast<char>(c) : ' ');
            }
            while (!out.empty() && out.back() == ' ') out.pop_back();
            size_t lead = 0;
            while (lead < out.size() && out[lead] == ' ') ++lead;
            if (lead > 0) out.erase(0, lead);
            return out;
        };

        struct TocEntry {
            uint32_t off = 0;
            uint32_t size = 0;
            bool present = false;
        };
        TocEntry patToc, uspToc, mspToc, usdToc;

        for (size_t i = 0; i < 5u; ++i) {
            const size_t o = 0x10u + 16u * i;
            if (o + 16u > size) break;
            const uint32_t eOff = readU32LE(o + 8u);
            const uint32_t eSize = readU32LE(o + 12u);
            if (std::memcmp(bytes + o, "PATa", 4) == 0) patToc = { eOff, eSize, true };
            else if (std::memcmp(bytes + o, "USPa", 4) == 0) uspToc = { eOff, eSize, true };
            else if (std::memcmp(bytes + o, "MSPa", 4) == 0) mspToc = { eOff, eSize, true };
            else if (std::memcmp(bytes + o, "USDa", 4) == 0) usdToc = { eOff, eSize, true };
        }

        if (!patToc.present || !uspToc.present || !mspToc.present || !usdToc.present) {
            setErr("Arquivo .svz incompleto (secoes PATa/USPa/MSPa/USDa ausentes).");
            return nullptr;
        }
        if (patToc.off + 16u > size || uspToc.off + 16u > size ||
            mspToc.off + 16u > size || usdToc.off + 16u > size) {
            setErr("Tabela interna do .svz fora dos limites do arquivo.");
            return nullptr;
        }

        struct SvzSample {
            std::string name;
            int root = 60;
            uint8_t loopMode = 1;
            uint32_t start = 0;
            uint32_t loopStart = 0;
            uint32_t end = 0;
            size_t at = 0;
            uint32_t channels = 1;
            uint32_t rate = 44100;
            uint32_t offset = 0;
            uint32_t frames = 0;
            bool hasLoop = false;
            uint32_t relLoopStart = 0;
            bool valid = false;
        };

        const uint32_t uspCount = readU32LE(uspToc.off);
        const uint32_t uspStride = readU32LE(uspToc.off + 4u);
        const size_t uspFirst = static_cast<size_t>(uspToc.off) + readU32LE(uspToc.off + 8u);
        const size_t actualUspStride = (uspStride >= 40u) ? uspStride : 64u;

        std::vector<SvzSample> samples;
        samples.reserve(std::min<uint32_t>(uspCount, 8192u));
        for (uint32_t i = 0; i < uspCount; ++i) {
            const size_t e = uspFirst + static_cast<size_t>(i) * actualUspStride;
            if (e + 40u > size) break;
            SvzSample s;
            s.name = readCStr(e, 16u);
            s.loopMode = bytes[e + 20u];
            s.root = static_cast<int>(bytes[e + 25u]);
            s.start = readU32LE(e + 28u);
            s.loopStart = readU32LE(e + 32u);
            s.end = readU32LE(e + 36u);
            samples.push_back(std::move(s));
        }

        struct SvzMultisample {
            std::string name;
            uint16_t keys[128]{};
        };

        const uint32_t mspCount = readU32LE(mspToc.off);
        const uint32_t mspStride = readU32LE(mspToc.off + 4u);
        const size_t mspFirst = static_cast<size_t>(mspToc.off) + readU32LE(mspToc.off + 8u);
        std::vector<SvzMultisample> multisamples;
        multisamples.reserve(std::min<uint32_t>(mspCount, 2048u));
        if (mspStride >= 16u + 8u * 128u) {
            for (uint32_t k = 0; k < mspCount; ++k) {
                const size_t b = mspFirst + static_cast<size_t>(k) * mspStride;
                if (b + 16u + 8u * 128u > size) break;
                SvzMultisample ms;
                ms.name = readCStr(b, 16u);
                for (int key = 0; key < 128; ++key) {
                    ms.keys[key] = readU16LE(b + 16u + static_cast<size_t>(key) * 8u);
                }
                multisamples.push_back(std::move(ms));
            }
        }

        // Read USDa sample block headers (SMPd)
        const uint32_t usdCount = readU32LE(usdToc.off);
        const uint32_t maxUsd = std::min<uint32_t>(usdCount, static_cast<uint32_t>(samples.size()));
        for (uint32_t i = 0; i < maxUsd; ++i) {
            const size_t entryOff = static_cast<size_t>(usdToc.off) + 16u + static_cast<size_t>(i) * 16u;
            if (entryOff + 16u > size) break;
            const uint32_t rel = readU32LE(entryOff + 4u);
            const size_t at = static_cast<size_t>(usdToc.off) + rel;
            if (at + 96u > size) continue;
            if (std::memcmp(bytes + at, "SMPd", 4) != 0) {
                setErr("Bloco SMPd invalido no sample " + std::to_string(i + 1) + " do .svz.");
                return nullptr;
            }
            SvzSample& s = samples[i];
            s.at = at;
            const uint32_t total = readU32LE(at + 4u) >> 1;
            const uint32_t flags = readU32LE(at + 8u);
            s.channels = ((flags & 0x0fu) == 1u) ? 1u : 2u;
            const uint32_t sr = readU32LE(at + 12u);
            s.rate = (sr >= 1000u && sr <= 384000u) ? sr : 44100u;

            const uint32_t end = (s.end > s.start && s.end <= total) ? s.end : total;
            s.offset = (s.start < end) ? s.start : 0u;
            s.frames = (end > s.offset) ? (end - s.offset) : 0u;
            if (s.loopMode == 0 && s.loopStart >= s.offset && (end - s.loopStart) >= 8u) {
                s.hasLoop = true;
                s.relLoopStart = s.loopStart - s.offset;
            }
            const size_t pcmBytes = static_cast<size_t>(s.frames) * s.channels * 2u;
            const size_t pcmStart = at + 96u + static_cast<size_t>(s.offset) * s.channels * 2u;
            if (s.frames > 0 && pcmStart + pcmBytes <= size) {
                s.valid = true;
            }
        }

        // Parse tones (PATa)
        constexpr uint32_t kToneSize = 1632u;
        constexpr int kPartials = 4;
        constexpr size_t kPSwitch = 0x98u;
        constexpr size_t kPKeys = 0x9cu;
        constexpr size_t kPVels = 0xa0u;
        constexpr size_t kPWave = 0xe0u;
        constexpr size_t kPStride = 0x7cu;

        auto isUserGroup = [](uint16_t g) noexcept {
            return g == 0u || g == 8u || g == 11001u;
        };

        const uint32_t patCount = readU32LE(patToc.off);
        const uint32_t patStride = readU32LE(patToc.off + 4u);
        const size_t patFirst = static_cast<size_t>(patToc.off) + readU32LE(patToc.off + 8u);
        if (patStride != kToneSize) {
            setErr("Estrutura de tom .svz inesperada (" + std::to_string(patStride) + " bytes).");
            return nullptr;
        }

        std::vector<int16_t> outPcm;
        // Maps (sampleIndex, channelIndex) -> [start, end) inside outPcm
        std::map<std::pair<uint32_t, uint32_t>, std::pair<uint32_t, uint32_t>> pcmRanges;
        auto ensureChannel = [&](uint32_t sampleIdx, uint32_t ch) -> std::pair<uint32_t, uint32_t> {
            const auto key = std::make_pair(sampleIdx, ch);
            const auto it = pcmRanges.find(key);
            if (it != pcmRanges.end()) return it->second;
            const SvzSample& s = samples[sampleIdx];
            const uint32_t startPos = static_cast<uint32_t>(outPcm.size());
            outPcm.resize(static_cast<size_t>(startPos) + s.frames);
            const size_t pcmBase = s.at + 96u + static_cast<size_t>(s.offset) * s.channels * 2u;
            for (uint32_t f = 0; f < s.frames; ++f) {
                const size_t byteOff = pcmBase + (static_cast<size_t>(f) * s.channels + ch) * 2u;
                outPcm[static_cast<size_t>(startPos) + f] = readI16LE(byteOff);
            }
            const auto range = std::make_pair(startPos, startPos + s.frames);
            pcmRanges.emplace(key, range);
            return range;
        };

        std::vector<Sf2Preset> presets;
        int nextPresetSlot = 0;

        for (uint32_t t = 0; t < patCount; ++t) {
            const size_t tb = patFirst + static_cast<size_t>(t) * kToneSize;
            if (tb + kToneSize > size) break;

            Sf2Preset preset;
            preset.name = readCStr(tb, 16u);
            if (preset.name.empty()) {
                preset.name = "Fantom Tone " + std::to_string(t + 1);
            }

            for (int pi = 0; pi < kPartials; ++pi) {
                const bool on = readU32LE(tb + kPSwitch + static_cast<size_t>(pi) * 12u) != 0;
                if (!on) continue;

                const size_t wb = tb + kPWave + static_cast<size_t>(pi) * kPStride;
                const uint16_t group = readU16LE(wb);
                const uint16_t waveL = readU16LE(wb + 2u);
                uint16_t waveR = readU16LE(wb + 4u);
                const bool inFileL = waveL >= 1u && waveL <= multisamples.size();
                if (!isUserGroup(group) || !inFileL) continue;
                if (!(waveR >= 1u && waveR <= multisamples.size())) waveR = 0;

                const int keyLo = std::clamp<int>(bytes[tb + kPKeys + static_cast<size_t>(pi) * 12u], 0, 127);
                const int keyHi = std::clamp<int>(bytes[tb + kPKeys + static_cast<size_t>(pi) * 12u + 1u], keyLo, 127);
                const int velLo = std::clamp<int>(bytes[tb + kPVels + static_cast<size_t>(pi) * 12u], 0, 127);
                const int velHi = std::clamp<int>(bytes[tb + kPVels + static_cast<size_t>(pi) * 12u + 1u], velLo, 127);

                struct SideSpec { uint16_t msIdx; float pan; };
                const SideSpec sides[2] = {
                    { waveL, waveR ? -1.0f : 0.0f },
                    { waveR, 1.0f }
                };
                const int sideCount = waveR ? 2 : 1;

                for (int si = 0; si < sideCount; ++si) {
                    const auto& ms = multisamples[sides[si].msIdx - 1u];
                    for (int k = keyLo; k <= keyHi; ++k) {
                        const uint16_t rawIdx = ms.keys[k];
                        if (rawIdx == 0 || rawIdx > samples.size()) continue;
                        int hi = k;
                        while (hi < keyHi && ms.keys[hi + 1] == rawIdx) ++hi;
                        const uint32_t sIdx = static_cast<uint32_t>(rawIdx - 1u);
                        const SvzSample& s = samples[sIdx];
                        if (s.valid) {
                            for (uint32_t ch = 0; ch < s.channels; ++ch) {
                                const auto range = ensureChannel(sIdx, ch);
                                Sf2Zone z;
                                z.keyLo = k;
                                z.keyHi = hi;
                                z.velLo = velLo;
                                z.velHi = velHi;
                                z.sampleId = static_cast<int>(sIdx);
                                z.sampleRate = s.rate;
                                z.start = range.first;
                                z.end = range.second;
                                if (s.hasLoop) {
                                    z.sampleModes = 1;
                                    z.loopStart = range.first + s.relLoopStart;
                                    z.loopEnd = range.second;
                                } else {
                                    z.sampleModes = 0;
                                    z.loopStart = range.first;
                                    z.loopEnd = range.second;
                                }
                                z.rootKey = std::clamp(s.root, 0, 127);
                                z.releaseSec = 0.6f;
                                z.attackSec = 0.002f;
                                if (s.channels == 2u) {
                                    z.pan = (ch == 0u) ? -1.0f : 1.0f;
                                } else {
                                    z.pan = sides[si].pan;
                                }
                                preset.zones.push_back(z);
                            }
                        }
                        k = hi;
                    }
                }
            }

            if (!preset.zones.empty()) {
                preset.bank = nextPresetSlot / 128;
                preset.preset = nextPresetSlot % 128;
                ++nextPresetSlot;
                presets.push_back(std::move(preset));
            }
        }

        if (presets.empty() || outPcm.empty()) {
            setErr("Este .svz nao possui tons com multisamples embutidos no arquivo.");
            return nullptr;
        }

        // Derive bank name from filename
        std::string bankName = sourceId;
        const size_t slash = bankName.find_last_of("/\\");
        if (slash != std::string::npos) bankName = bankName.substr(slash + 1u);
        const size_t dot = bankName.find_last_of('.');
        if (dot != std::string::npos) bankName.resize(dot);
        if (bankName.empty()) bankName = presets.front().name;

        return Sf2Bank::createDecodedBank(sourceId, std::move(bankName), std::move(outPcm), std::move(presets));
    }
};

} // namespace nord
