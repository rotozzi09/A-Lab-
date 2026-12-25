#include "SfzParser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace nord {
namespace {

std::string trimCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string normalizeSlashes(std::string p) {
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    return p;
}

std::string parentDirectory(const std::string& path) {
    const std::string norm = normalizeSlashes(path);
    const size_t slash = norm.find_last_of('/');
    if (slash == std::string::npos) return {};
    return norm.substr(0, slash);
}

std::string baseFilenameNoExt(const std::string& path) {
    std::string norm = normalizeSlashes(path);
    const size_t slash = norm.find_last_of('/');
    if (slash != std::string::npos) norm = norm.substr(slash + 1);
    const size_t dot = norm.find_last_of('.');
    if (dot != std::string::npos) norm = norm.substr(0, dot);
    return norm;
}

bool isAbsolutePath(const std::string& p) {
    if (p.empty()) return false;
    if (p[0] == '/') return true;
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') return true;
    return false;
}

std::string joinPath(const std::string& base, const std::string& rel) {
    std::string r = normalizeSlashes(trimCopy(rel));
    if (r.empty()) return {};
    if (isAbsolutePath(r) || base.empty()) return r;
    std::string b = normalizeSlashes(base);
    if (!b.empty() && b.back() == '/') b.pop_back();
    if (!r.empty() && r.front() == '/') return b + r;
    return b + "/" + r;
}

std::string stripLineComment(const std::string& line) {
    const size_t pos = line.find("//");
    if (pos == std::string::npos) return line;
    return line.substr(0, pos);
}

float dbToGain(float db) {
    return std::pow(10.0f, db / 20.0f);
}

int16_t floatToPcm16(float x) {
    const float c = std::max(-1.0f, std::min(1.0f, x));
    return static_cast<int16_t>(std::lrintf(c * 32767.0f));
}

bool parseIntSafe(const std::string& s, int& out) {
    try {
        size_t idx = 0;
        const int v = std::stoi(s, &idx);
        if (idx == 0) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

bool parseInt64Safe(const std::string& s, int64_t& out) {
    try {
        size_t idx = 0;
        const long long v = std::stoll(s, &idx);
        if (idx == 0) return false;
        out = static_cast<int64_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseFloatSafe(const std::string& s, float& out) {
    try {
        size_t idx = 0;
        const float v = std::stof(s, &idx);
        if (idx == 0) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

bool isValidOpcodeChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

void applyOpcode(SfzRegion& target, const std::string& keyLower, const std::string& value) {
    if (keyLower == "sample") {
        target.samplePath = trimCopy(value);
        return;
    }

    int iv = 0;
    int64_t i64 = 0;
    float fv = 0.0f;

    if (keyLower == "lokey") {
        if (SfzParser::parseNoteNumber(value, iv)) target.keyLo = std::clamp(iv, 0, 127);
    } else if (keyLower == "hikey") {
        if (SfzParser::parseNoteNumber(value, iv)) target.keyHi = std::clamp(iv, 0, 127);
    } else if (keyLower == "key") {
        if (SfzParser::parseNoteNumber(value, iv)) {
            iv = std::clamp(iv, 0, 127);
            target.keyLo = iv;
            target.keyHi = iv;
            target.rootKey = iv;
        }
    } else if (keyLower == "pitch_keycenter") {
        if (SfzParser::parseNoteNumber(value, iv)) target.rootKey = std::clamp(iv, 0, 127);
    } else if (keyLower == "lovel") {
        if (parseIntSafe(value, iv)) target.velLo = std::clamp(iv, 0, 127);
    } else if (keyLower == "hivel") {
        if (parseIntSafe(value, iv)) target.velHi = std::clamp(iv, 0, 127);
    } else if (keyLower == "transpose") {
        if (parseIntSafe(value, iv)) target.transpose = std::clamp(iv, -48, 48);
    } else if (keyLower == "tune") {
        if (parseIntSafe(value, iv)) target.tuneCents = std::clamp(iv, -1200, 1200);
    } else if (keyLower == "pan") {
        if (parseFloatSafe(value, fv)) target.pan = std::clamp(fv / 100.0f, -1.0f, 1.0f);
    } else if (keyLower == "volume") {
        if (parseFloatSafe(value, fv)) target.volumeDb = std::clamp(fv, -96.0f, 24.0f);
    } else if (keyLower == "loop_mode") {
        const std::string mode = toLowerCopy(trimCopy(value));
        if (mode == "loop_continuous") target.loopMode = 1;
        else if (mode == "loop_sustain") target.loopMode = 3;
        else target.loopMode = 0; // no_loop / one_shot
    } else if (keyLower == "loop_start" || keyLower == "loopstart") {
        if (parseInt64Safe(value, i64)) target.loopStart = std::max<int64_t>(0, i64);
    } else if (keyLower == "loop_end" || keyLower == "loopend") {
        if (parseInt64Safe(value, i64)) target.loopEnd = std::max<int64_t>(0, i64);
    } else if (keyLower == "ampeg_attack") {
        if (parseFloatSafe(value, fv)) target.attackSec = std::clamp(fv, 0.0005f, 30.0f);
    } else if (keyLower == "ampeg_hold") {
        if (parseFloatSafe(value, fv)) target.holdSec = std::clamp(fv, 0.0f, 30.0f);
    } else if (keyLower == "ampeg_decay") {
        if (parseFloatSafe(value, fv)) target.decaySec = std::clamp(fv, 0.001f, 30.0f);
    } else if (keyLower == "ampeg_sustain") {
        if (parseFloatSafe(value, fv)) target.sustainLevel = std::clamp(fv / 100.0f, 0.0f, 1.0f);
    } else if (keyLower == "ampeg_release") {
        if (parseFloatSafe(value, fv)) target.releaseSec = std::clamp(fv, 0.002f, 30.0f);
    } else if (keyLower == "offset") {
        if (parseInt64Safe(value, i64)) target.offset = std::max<int64_t>(0, i64);
    } else if (keyLower == "end") {
        if (parseInt64Safe(value, i64)) target.end = std::max<int64_t>(0, i64);
    }
}

// Parse key=value pairs on a line while preserving spaces inside sample= / default_path= values.
void parseLineOpcodes(const std::string& rawLine,
                      std::vector<std::pair<std::string, std::string>>& outPairs) {
    const std::string line = trimCopy(rawLine);
    size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
        if (pos >= line.size()) break;

        const size_t keyStart = pos;
        while (pos < line.size() && isValidOpcodeChar(line[pos])) ++pos;
        if (pos >= line.size() || line[pos] != '=') {
            // Skip stray token until whitespace
            while (pos < line.size() && !std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
            continue;
        }
        const std::string key = toLowerCopy(line.substr(keyStart, pos - keyStart));
        ++pos; // skip '='

        const bool allowsSpaces = (key == "sample" || key == "default_path");
        std::string val;
        if (allowsSpaces) {
            const size_t valStart = pos;
            size_t scan = pos;
            size_t valEnd = line.size();
            while (scan < line.size()) {
                if (std::isspace(static_cast<unsigned char>(line[scan]))) {
                    size_t next = scan;
                    while (next < line.size() && std::isspace(static_cast<unsigned char>(line[next]))) ++next;
                    size_t kw = next;
                    while (kw < line.size() && isValidOpcodeChar(line[kw])) ++kw;
                    if (kw > next && kw < line.size() && line[kw] == '=') {
                        valEnd = scan;
                        pos = next;
                        break;
                    }
                    scan = next;
                    continue;
                }
                ++scan;
            }
            if (valEnd == line.size()) pos = line.size();
            val = trimCopy(line.substr(valStart, valEnd - valStart));
        } else {
            const size_t valStart = pos;
            while (pos < line.size() && !std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
            val = line.substr(valStart, pos - valStart);
        }
        outPairs.emplace_back(key, val);
    }
}

struct CachedSampleRange {
    uint32_t sampleRate = 44100;
    uint32_t numChannels = 1;
    uint32_t leftStart = 0;
    uint32_t leftEnd = 0;
    uint32_t rightStart = 0;
    uint32_t rightEnd = 0;
};

} // namespace

bool SfzParser::parseNoteNumber(const std::string& tokenRaw, int& outMidi) {
    const std::string t = trimCopy(tokenRaw);
    if (t.empty()) return false;
    if (std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-') {
        return parseIntSafe(t, outMidi);
    }
    static const int kOffsets[7] = { 9, 11, 0, 2, 4, 5, 7 }; // A..G
    const char letter = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
    if (letter < 'A' || letter > 'G') return false;
    int semitone = kOffsets[letter - 'A'];
    size_t idx = 1;
    if (idx < t.size() && (t[idx] == '#' || t[idx] == 'b' || t[idx] == 'B')) {
        if (t[idx] == '#') semitone += 1;
        else semitone -= 1;
        ++idx;
    }
    int octave = 0;
    if (!parseIntSafe(t.substr(idx), octave)) return false;
    outMidi = (octave + 1) * 12 + semitone;
    return true;
}

std::shared_ptr<const Sf2Bank> SfzParser::parseFromFile(
    const std::string& sfzPath,
    const AudioFileDecodeFn& audioDecoder,
    std::string* outError) {
    std::ifstream ifs(sfzPath, std::ios::binary);
    if (!ifs.is_open()) {
        if (outError) *outError = "Nao foi possivel abrir o arquivo SFZ: " + sfzPath;
        return nullptr;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parseFromText(sfzPath, parentDirectory(sfzPath), oss.str(), audioDecoder, outError);
}

std::shared_ptr<const Sf2Bank> SfzParser::parseFromText(
    const std::string& sourceId,
    const std::string& baseDirectory,
    const std::string& sfzText,
    const AudioFileDecodeFn& audioDecoder,
    std::string* outError) {
    if (!audioDecoder) {
        if (outError) *outError = "Decodificador de audio nativo nao configurado para SFZ.";
        return nullptr;
    }

    enum class Section { None, Control, Global, Group, Region };
    Section current = Section::None;
    std::string defaultPath;
    SfzRegion globalState;
    SfzRegion groupState;
    SfzRegion regionState;
    bool hasRegion = false;
    std::vector<SfzRegion> regions;

    auto flushRegion = [&]() {
        if (hasRegion && !regionState.samplePath.empty()) {
            regions.push_back(regionState);
        }
        hasRegion = false;
    };

    std::istringstream iss(sfzText);
    std::string line;
    while (std::getline(iss, line)) {
        line = stripLineComment(line);
        size_t pos = 0;
        while (pos < line.size()) {
            const size_t lt = line.find('<', pos);
            if (lt == std::string::npos) {
                const std::string segment = line.substr(pos);
                std::vector<std::pair<std::string, std::string>> pairs;
                parseLineOpcodes(segment, pairs);
                for (const auto& kv : pairs) {
                    if (current == Section::Control && kv.first == "default_path") {
                        defaultPath = normalizeSlashes(kv.second);
                    } else if (current == Section::Global) {
                        applyOpcode(globalState, kv.first, kv.second);
                    } else if (current == Section::Group) {
                        applyOpcode(groupState, kv.first, kv.second);
                    } else if (current == Section::Region) {
                        applyOpcode(regionState, kv.first, kv.second);
                    }
                }
                break;
            }

            // Parse opcodes before next '<header>'
            if (lt > pos) {
                const std::string segment = line.substr(pos, lt - pos);
                std::vector<std::pair<std::string, std::string>> pairs;
                parseLineOpcodes(segment, pairs);
                for (const auto& kv : pairs) {
                    if (current == Section::Control && kv.first == "default_path") {
                        defaultPath = normalizeSlashes(kv.second);
                    } else if (current == Section::Global) {
                        applyOpcode(globalState, kv.first, kv.second);
                    } else if (current == Section::Group) {
                        applyOpcode(groupState, kv.first, kv.second);
                    } else if (current == Section::Region) {
                        applyOpcode(regionState, kv.first, kv.second);
                    }
                }
            }

            const size_t gt = line.find('>', lt + 1);
            if (gt == std::string::npos) break;
            const std::string header = toLowerCopy(trimCopy(line.substr(lt + 1, gt - lt - 1)));
            pos = gt + 1;

            if (header == "control") {
                flushRegion();
                current = Section::Control;
            } else if (header == "global") {
                flushRegion();
                globalState = SfzRegion{};
                groupState = globalState;
                current = Section::Global;
            } else if (header == "group") {
                flushRegion();
                groupState = globalState;
                current = Section::Group;
            } else if (header == "region") {
                flushRegion();
                regionState = groupState;
                hasRegion = true;
                current = Section::Region;
            } else {
                // Unsupported header (e.g., <curve>, <effect>) — ignore body safely
                flushRegion();
                current = Section::None;
            }
        }
    }
    flushRegion();

    if (regions.empty()) {
        if (outError) *outError = "Arquivo SFZ nao contem regioes validas com opcode sample=.";
        return nullptr;
    }

    std::vector<int16_t> pool;
    std::unordered_map<std::string, CachedSampleRange> decodedCache;
    Sf2Preset preset;
    preset.name = baseFilenameNoExt(sourceId);
    if (preset.name.empty()) preset.name = "SFZ Instrument";
    preset.bank = 0;
    preset.preset = 0;

    size_t loadedRegions = 0;
    std::string lastDecodeErr;

    for (const auto& reg : regions) {
        std::string resolved;
        if (isAbsolutePath(reg.samplePath)) {
            resolved = normalizeSlashes(reg.samplePath);
        } else if (!defaultPath.empty()) {
            resolved = joinPath(joinPath(baseDirectory, defaultPath), reg.samplePath);
        } else {
            resolved = joinPath(baseDirectory, reg.samplePath);
        }

        CachedSampleRange range;
        auto it = decodedCache.find(resolved);
        if (it != decodedCache.end()) {
            range = it->second;
        } else {
            DecodedAudioFile decoded;
            std::string err;
            if (!audioDecoder(resolved, decoded, err) || decoded.left.empty()) {
                lastDecodeErr = err.empty() ? ("Falha ao decodificar sample SFZ: " + resolved) : err;
                continue;
            }

            range.sampleRate = decoded.sampleRate > 0 ? decoded.sampleRate : 44100;
            const bool isStereo = !decoded.right.empty() && decoded.right.size() == decoded.left.size();
            range.numChannels = isStereo ? 2 : 1;

            range.leftStart = static_cast<uint32_t>(pool.size());
            pool.reserve(pool.size() + decoded.left.size() * (isStereo ? 2 : 1) + 64);
            for (float s : decoded.left) pool.push_back(floatToPcm16(s));
            range.leftEnd = static_cast<uint32_t>(pool.size());
            for (int pad = 0; pad < 32; ++pad) pool.push_back(0);

            if (isStereo) {
                range.rightStart = static_cast<uint32_t>(pool.size());
                for (float s : decoded.right) pool.push_back(floatToPcm16(s));
                range.rightEnd = static_cast<uint32_t>(pool.size());
                for (int pad = 0; pad < 32; ++pad) pool.push_back(0);
            }

            decodedCache.emplace(resolved, range);
        }

        const uint32_t frameLen = range.leftEnd - range.leftStart;
        if (frameLen == 0) continue;

        const uint32_t off = (reg.offset > 0 && static_cast<uint32_t>(reg.offset) < frameLen)
            ? static_cast<uint32_t>(reg.offset)
            : 0u;
        const uint32_t endOff = (reg.end > 0 && static_cast<uint32_t>(reg.end) <= frameLen && static_cast<uint32_t>(reg.end) > off)
            ? static_cast<uint32_t>(reg.end)
            : frameLen;

        auto buildZone = [&](uint32_t baseStart, uint16_t sampleType, float pan) {
            Sf2Zone z;
            z.keyLo = std::min(reg.keyLo, reg.keyHi);
            z.keyHi = std::max(reg.keyLo, reg.keyHi);
            z.velLo = std::min(reg.velLo, reg.velHi);
            z.velHi = std::max(reg.velLo, reg.velHi);
            z.sampleRate = range.sampleRate;
            z.start = baseStart + off;
            z.end = baseStart + endOff;
            z.loopStart = (reg.loopStart >= 0)
                ? (baseStart + std::min(static_cast<uint32_t>(reg.loopStart), endOff))
                : z.start;
            z.loopEnd = (reg.loopEnd > 0)
                ? (baseStart + std::min(static_cast<uint32_t>(reg.loopEnd), endOff))
                : z.end;
            z.sampleModes = (reg.loopMode != 0 && z.loopEnd > z.loopStart + 8) ? reg.loopMode : 0;
            z.rootKey = reg.rootKey;
            z.coarseTune = reg.transpose;
            z.fineTune = reg.tuneCents;
            z.attenuationGain = dbToGain(reg.volumeDb);
            z.pan = std::clamp(pan, -1.0f, 1.0f);
            z.attackSec = reg.attackSec;
            z.holdSec = reg.holdSec;
            z.decaySec = reg.decaySec;
            z.sustainLevel = reg.sustainLevel;
            z.releaseSec = reg.releaseSec;
            z.sampleType = sampleType;
            return z;
        };

        if (range.numChannels == 2) {
            // Stereo pair: preserve user pan balance
            const float leftGainScale = std::clamp(1.0f - reg.pan, 0.0f, 1.0f);
            const float rightGainScale = std::clamp(1.0f + reg.pan, 0.0f, 1.0f);
            Sf2Zone zl = buildZone(range.leftStart, 4, -1.0f);
            zl.attenuationGain *= leftGainScale;
            Sf2Zone zr = buildZone(range.rightStart, 2, 1.0f);
            zr.attenuationGain *= rightGainScale;
            preset.zones.push_back(std::move(zl));
            preset.zones.push_back(std::move(zr));
        } else {
            preset.zones.push_back(buildZone(range.leftStart, 1, reg.pan));
        }
        ++loadedRegions;
    }

    if (loadedRegions == 0 || pool.empty() || preset.zones.empty()) {
        if (outError) {
            *outError = lastDecodeErr.empty()
                ? "Nenhum sample valido foi carregado para o instrumento SFZ."
                : lastDecodeErr;
        }
        return nullptr;
    }

    std::vector<Sf2Preset> presets;
    presets.push_back(std::move(preset));
    return Sf2Bank::createDecodedBank(sourceId, baseFilenameNoExt(sourceId), std::move(pool), std::move(presets));
}

} // namespace nord
