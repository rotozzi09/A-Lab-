#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <wrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <propsys.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include "WebView2.h"
#include "CrossPlatformHost.h"
#include "EmbeddedWebUI.h"
#include "NordBackupExtractor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

const PROPERTYKEY kPropDeviceFriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
    14
};

const GUID kSubFormatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};

// ============================================================================
// UTF-8 / UTF-16 & Path Helpers
// ============================================================================

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::wstring getExeDirectory() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) return L".";
    std::wstring p(buf, len);
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : p.substr(0, pos);
}

bool dirExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

// ============================================================================
// Minimal Self-Contained JSON Parser & Serializer
// ============================================================================

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::map<std::string, JsonValue> objVal;

    static JsonValue makeNull() { return JsonValue{}; }
    static JsonValue makeBool(bool b) { JsonValue v; v.type = Type::Bool; v.boolVal = b; return v; }
    static JsonValue makeNum(double n) { JsonValue v; v.type = Type::Number; v.numVal = n; return v; }
    static JsonValue makeStr(std::string s) { JsonValue v; v.type = Type::String; v.strVal = std::move(s); return v; }
    static JsonValue makeArr() { JsonValue v; v.type = Type::Array; return v; }
    static JsonValue makeObj() { JsonValue v; v.type = Type::Object; return v; }

    const JsonValue* find(const char* key) const {
        if (type != Type::Object) return nullptr;
        auto it = objVal.find(key);
        return it == objVal.end() ? nullptr : &it->second;
    }

    std::string getStr(const char* key, const char* def = "") const {
        const auto* v = find(key);
        return (v && v->type == Type::String) ? v->strVal : std::string(def);
    }

    double getNum(const char* key, double def = 0.0) const {
        const auto* v = find(key);
        return (v && v->type == Type::Number) ? v->numVal : def;
    }

    int getInt(const char* key, int def = 0) const {
        const auto* v = find(key);
        return (v && v->type == Type::Number) ? static_cast<int>(std::llround(v->numVal)) : def;
    }

    bool getBool(const char* key, bool def = false) const {
        const auto* v = find(key);
        return (v && v->type == Type::Bool) ? v->boolVal : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& src) : s_(src) {}

    bool parse(JsonValue& out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return i_ == s_.size();
    }

private:
    const std::string& s_;
    size_t i_ = 0;

    void skipWs() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n')) ++i_;
    }

    bool parseValue(JsonValue& out) {
        skipWs();
        if (i_ >= s_.size()) return false;
        char c = s_[i_];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            std::string str;
            if (!parseString(str)) return false;
            out = JsonValue::makeStr(std::move(str));
            return true;
        }
        if (c == 't' && s_.compare(i_, 4, "true") == 0) { i_ += 4; out = JsonValue::makeBool(true); return true; }
        if (c == 'f' && s_.compare(i_, 5, "false") == 0) { i_ += 5; out = JsonValue::makeBool(false); return true; }
        if (c == 'n' && s_.compare(i_, 4, "null") == 0) { i_ += 4; out = JsonValue::makeNull(); return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parseNumber(out);
        return false;
    }

    bool parseString(std::string& out) {
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        out.clear();
        while (i_ < s_.size()) {
            char c = s_[i_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i_ >= s_.size()) return false;
                char e = s_[i_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (i_ + 4 > s_.size()) return false;
                        unsigned int cp = std::strtoul(s_.substr(i_, 4).c_str(), nullptr, 16);
                        i_ += 4;
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonValue& out) {
        size_t start = i_;
        if (s_[i_] == '-') ++i_;
        while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_]))) ++i_;
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_]))) ++i_;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
            while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_]))) ++i_;
        }
        char* endPtr = nullptr;
        double val = std::strtod(s_.c_str() + start, &endPtr);
        if (endPtr == s_.c_str() + start) return false;
        out = JsonValue::makeNum(val);
        return true;
    }

    bool parseArray(JsonValue& out) {
        ++i_; // '['
        out = JsonValue::makeArr();
        skipWs();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        while (i_ < s_.size()) {
            JsonValue elem;
            if (!parseValue(elem)) return false;
            out.arrVal.push_back(std::move(elem));
            skipWs();
            if (i_ >= s_.size()) return false;
            if (s_[i_] == ']') { ++i_; return true; }
            if (s_[i_] != ',') return false;
            ++i_;
        }
        return false;
    }

    bool parseObject(JsonValue& out) {
        ++i_; // '{'
        out = JsonValue::makeObj();
        skipWs();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        while (i_ < s_.size()) {
            skipWs();
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (i_ >= s_.size() || s_[i_] != ':') return false;
            ++i_;
            JsonValue val;
            if (!parseValue(val)) return false;
            out.objVal[std::move(key)] = std::move(val);
            skipWs();
            if (i_ >= s_.size()) return false;
            if (s_[i_] == '}') { ++i_; return true; }
            if (s_[i_] != ',') return false;
            ++i_;
        }
        return false;
    }
};

std::string jsonEscape(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string jsonSerialize(const JsonValue& v) {
    switch (v.type) {
        case JsonValue::Type::Null: return "null";
        case JsonValue::Type::Bool: return v.boolVal ? "true" : "false";
        case JsonValue::Type::Number: {
            std::ostringstream oss;
            oss << std::setprecision(15) << v.numVal;
            return oss.str();
        }
        case JsonValue::Type::String: return jsonEscape(v.strVal);
        case JsonValue::Type::Array: {
            std::string out = "[";
            for (size_t i = 0; i < v.arrVal.size(); ++i) {
                if (i > 0) out.push_back(',');
                out += jsonSerialize(v.arrVal[i]);
            }
            out.push_back(']');
            return out;
        }
        case JsonValue::Type::Object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, val] : v.objVal) {
                if (!first) out.push_back(',');
                first = false;
                out += jsonEscape(k);
                out.push_back(':');
                out += jsonSerialize(val);
            }
            out.push_back('}');
            return out;
        }
    }
    return "null";
}

std::vector<uint8_t> decodeBase64(const std::string& input) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::vector<uint8_t> out;
    out.reserve((input.size() * 3) / 4);
    int val = 0, valb = -8;
    for (unsigned char c : input) {
        int d = T[c];
        if (d == -1) continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

// ============================================================================
// Windows Media Foundation Audio Decoder (WAV, MP3, FLAC, AAC, AIFF)
// ============================================================================

bool decodeAudioFileWithMediaFoundation(const std::string& filePath,
                                        nord::DecodedAudioFile& outAudio,
                                        std::string& outError) {
    std::wstring wpath = utf8ToWide(filePath);
    if (wpath.empty()) {
        outError = "Caminho de arquivo invalido.";
        return false;
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hrMf = MFStartup(MF_VERSION);
    if (FAILED(hrMf)) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        outError = "Falha ao inicializar Windows Media Foundation.";
        return false;
    }

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(wpath.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        MFShutdown();
        if (SUCCEEDED(hrCo)) CoUninitialize();
        outError = "Media Foundation nao conseguiu abrir o arquivo.";
        return false;
    }

    ComPtr<IMFMediaType> partialType;
    MFCreateMediaType(&partialType);
    partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, partialType.Get());
    if (FAILED(hr)) {
        MFShutdown();
        if (SUCCEEDED(hrCo)) CoUninitialize();
        outError = "Formato de audio nao suportado pelo Media Foundation.";
        return false;
    }

    ComPtr<IMFMediaType> actualType;
    reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actualType);
    UINT32 channels = 2;
    UINT32 sampleRate = 44100;
    if (actualType) {
        actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
        actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
    }
    if (channels == 0) channels = 1;
    if (sampleRate == 0) sampleRate = 44100;

    outAudio.sampleRate = sampleRate;
    outAudio.numChannels = channels >= 2 ? 2u : 1u;
    outAudio.left.clear();
    outAudio.right.clear();

    for (;;) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;
        BYTE* data = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen)) && data && curLen > 0) {
            const float* fdata = reinterpret_cast<const float*>(data);
            const size_t totalFloats = curLen / sizeof(float);
            const size_t frames = totalFloats / channels;
            for (size_t f = 0; f < frames; ++f) {
                outAudio.left.push_back(fdata[f * channels]);
                if (outAudio.numChannels == 2u) {
                    outAudio.right.push_back(fdata[f * channels + 1]);
                }
            }
            buf->Unlock();
        }
    }

    reader.Reset();
    MFShutdown();
    if (SUCCEEDED(hrCo)) CoUninitialize();

    if (outAudio.left.empty()) {
        outError = "Nenhuma amostra decodificada.";
        return false;
    }
    return true;
}

// ============================================================================
// WASAPI Audio Engine + Windows MIDI Engine
// ============================================================================

struct AudioDeviceInfo {
    std::string id;
    std::string name;
    bool isDefault = false;
};

struct MidiDeviceInfo {
    std::string id;
    std::string name;
    UINT devIndex = 0;
};

class WindowsAudioMidiEngine {
public:
    using EventFn = std::function<void(const std::string&, const JsonValue&)>;

    explicit WindowsAudioMidiEngine(EventFn onEvent)
        : onEvent_(std::move(onEvent)), host_(48000.0, 4096) {
        host_.setAudioFileDecoder(decodeAudioFileWithMediaFoundation);
        initAppFolders();
    }

    ~WindowsAudioMidiEngine() {
        stopAudio();
        closeMidiInputs();
    }

    void start() {
        startAudio();
        rescanMidiInternal();
        reclaimThread_ = std::thread([this]() {
            while (!stopping_.load(std::memory_order_relaxed)) {
                Sleep(150);
                host_.reclaimRetiredBanks();
            }
        });
    }

    void shutdown() {
        stopping_.store(true, std::memory_order_relaxed);
        if (reclaimThread_.joinable()) reclaimThread_.join();
        stopAudio();
        closeMidiInputs();
    }

    JsonValue handleRequest(const std::string& type, const JsonValue& payload, HWND hwnd) {
        if (type == "getAudioMidiState") {
            return buildAudioMidiState();
        }
        if (type == "rescanMidi") {
            rescanMidiInternal();
            return buildAudioMidiState();
        }
        if (type == "setAudioDevice") {
            selectedDeviceId_ = payload.getStr("deviceId", "default");
            restartAudio();
            return buildAudioMidiState();
        }
        if (type == "setAudioDriver" || type == "setAudioInputDevice" ||
            type == "setSampleRate" || type == "setBufferSamples" ||
            type == "setAudioChannels" || type == "setAudioRouting") {
            return buildAudioMidiState();
        }
        if (type == "pickSoundFiles") {
            return pickFilesDialog(hwnd);
        }
        if (type == "extractNordBackup") {
            return extractNordBackupReq(payload);
        }
        if (type == "loadSound") {
            return loadSound(payload);
        }
        handleFireAndForget(type, payload);
        return JsonValue::makeObj();
    }

    void handleFireAndForget(const std::string& type, const JsonValue& payload) {
        if (type == "noteOn") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            int note = std::clamp(payload.getInt("note", 60), 0, 127);
            float vel = std::clamp(static_cast<float>(payload.getNum("vel", 100.0)) / 127.0f, 0.01f, 1.0f);
            host_.noteOn(sec, note, vel);
        } else if (type == "noteOff") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            int note = std::clamp(payload.getInt("note", 60), 0, 127);
            host_.noteOff(sec, note);
        } else if (type == "sustain") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            host_.setSustain(sec, payload.getBool("down", false));
        } else if (type == "pitchBend") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            host_.setPitchBendSemitones(sec, static_cast<float>(payload.getNum("semis", 0.0)));
        } else if (type == "modWheel") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            host_.setModWheel(sec, static_cast<float>(payload.getNum("value", 0.0)));
        } else if (type == "allOff") {
            std::string secStr = payload.getStr("section", "");
            if (secStr.empty()) {
                host_.allNotesOff();
            } else {
                host_.allNotesOff(sectionFromStrings(secStr, payload.getStr("layer", "A")));
            }
        } else if (type == "selectPreset") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            host_.selectPreset(sec, payload.getInt("bank", 0), payload.getInt("preset", 0));
        } else if (type == "unloadSound") {
            auto sec = sectionFromStrings(payload.getStr("section", "piano"), payload.getStr("layer", "A"));
            host_.unloadSlot(sec);
        } else if (type == "organ") {
            std::string action = payload.getStr("action", "");
            if (action == "bar") {
                host_.setOrganBar(payload.getInt("manual", 0), payload.getInt("index", 0), payload.getInt("level", 0));
            } else if (action == "model") {
                host_.setOrganModel(payload.getInt("manual", 0), payload.getStr("model", "b3"));
            } else if (action == "perc") {
                const auto* perc = payload.find("perc");
                if (perc) {
                    host_.setOrganPerc(perc->getBool("on", false), perc->getBool("third", false), perc->getBool("fast", false));
                }
            } else if (action == "vib") {
                host_.setOrganVib(payload.getInt("mode", 0));
            } else if (action == "drive") {
                host_.setOrganDrive(static_cast<float>(payload.getNum("value", 0.3)));
            } else if (action == "rotary") {
                host_.setOrganRotary(payload.getInt("mode", 0));
            }
        } else if (type == "fx") {
            std::string param = payload.getStr("param", "");
            if (param == "perfMode") {
                host_.setStudioMode(payload.getStr("value", "live") == "studio");
            } else if (param == "sectionLevel") {
                std::string sec = payload.getStr("section", "piano");
                float val = static_cast<float>(payload.getNum("value", 0.8));
                float gain = val * val * 1.65f;
                if (sec == "piano") {
                    pianoSecLevel_ = gain;
                    host_.setSectionGain(nord::Sf2SectionKind::PianoA, pianoSecLevel_ * layerGain_[1]);
                    host_.setSectionGain(nord::Sf2SectionKind::PianoB, pianoSecLevel_ * layerGain_[2]);
                } else if (sec == "strings") {
                    stringsSecLevel_ = gain;
                    host_.setSectionGain(nord::Sf2SectionKind::SynthC, stringsSecLevel_ * layerGain_[5]);
                    host_.setSectionGain(nord::Sf2SectionKind::StringsB, stringsSecLevel_ * layerGain_[6]);
                } else if (sec == "synth") {
                    synthSecLevel_ = gain;
                    host_.setSectionGain(nord::Sf2SectionKind::SynthA, synthSecLevel_ * layerGain_[3]);
                    host_.setSectionGain(nord::Sf2SectionKind::SynthB, synthSecLevel_ * layerGain_[4]);
                } else if (sec == "organ") {
                    organSecLevel_ = gain;
                    host_.setSectionGain(nord::Sf2SectionKind::Organ, organSecLevel_ * layerGain_[0]);
                }
            } else {
                const auto* valNode = payload.find("value");
                float numVal = (valNode && valNode->type == JsonValue::Type::Number) ? static_cast<float>(valNode->numVal) : 0.0f;
                std::string strVal = (valNode && valNode->type == JsonValue::Type::String) ? valNode->strVal : "";
                host_.setFxParam(param, numVal, strVal, payload.getStr("section", ""), payload.getStr("layer", "A"));
            }
        } else if (type == "layer") {
            std::string secStr = payload.getStr("section", "piano");
            std::string layerStr = payload.getStr("layer", "A");
            const auto* patch = payload.find("patch");
            if (patch) {
                auto sec = sectionFromStrings(secStr, layerStr);
                size_t idx = static_cast<size_t>(sec);
                if (patch->find("level")) {
                    float lvl = std::clamp(static_cast<float>(patch->getNum("level", 0.8)), 0.0f, 1.0f);
                    float g = (lvl / 0.8f) * (lvl / 0.8f);
                    layerGain_[idx] = g;
                    float secG = (secStr == "organ") ? organSecLevel_ : (secStr == "piano" ? pianoSecLevel_ : (secStr == "strings" ? stringsSecLevel_ : synthSecLevel_));
                    host_.setSectionGain(sec, secG * g);
                }
            }
        } else if (type == "setMidiConfig") {
            std::lock_guard<std::mutex> lock(midiMutex_);
            midiInputFilter_ = payload.getStr("inputId", "all");
            if (const auto* arr = payload.find("enabledInputIds"); arr && arr->type == JsonValue::Type::Array) {
                hasEnabledFilter_ = true;
                enabledMidiIds_.clear();
                for (const auto& item : arr->arrVal) {
                    if (item.type == JsonValue::Type::String) enabledMidiIds_.push_back(item.strVal);
                }
            }
        }
    }

private:
    static nord::Sf2SectionKind sectionFromStrings(const std::string& sec, const std::string& layer) {
        if (sec == "organ") return nord::Sf2SectionKind::Organ;
        if (sec == "piano") return (layer == "B") ? nord::Sf2SectionKind::PianoB : nord::Sf2SectionKind::PianoA;
        if (sec == "synth") return (layer == "B") ? nord::Sf2SectionKind::SynthB : nord::Sf2SectionKind::SynthA;
        if (sec == "strings") return (layer == "B") ? nord::Sf2SectionKind::StringsB : nord::Sf2SectionKind::SynthC;
        return nord::Sf2SectionKind::PianoA;
    }

    void initAppFolders() {
        wchar_t appData[MAX_PATH]{};
        DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", appData, MAX_PATH);
        std::wstring base = (len > 0) ? std::wstring(appData) : getExeDirectory();
        cacheDir_ = base + L"\\WorkestraPiano\\Cache";
        CreateDirectoryW((base + L"\\WorkestraPiano").c_str(), nullptr);
        CreateDirectoryW(cacheDir_.c_str(), nullptr);
    }

    JsonValue loadSound(const JsonValue& payload) {
        std::string sec = payload.getStr("section", "piano");
        std::string layer = payload.getStr("layer", "A");
        std::string name = payload.getStr("name", "sound.sf2");
        std::string path = payload.getStr("path", "");
        std::string b64 = payload.getStr("base64", "");
        int bank = payload.getInt("bank", 0);
        int preset = payload.getInt("preset", 0);

        std::string resolvedPath = path;
        if (resolvedPath.empty() && !b64.empty()) {
            auto bytes = decodeBase64(b64);
            if (!bytes.empty()) {
                std::string safeName;
                for (char c : name) {
                    safeName.push_back((std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') ? c : '_');
                }
                std::wstring destW = cacheDir_ + L"\\" + utf8ToWide(safeName);
                std::ofstream ofs(std::filesystem::path(destW), std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                resolvedPath = wideToUtf8(destW);
            }
        }

        if (resolvedPath.empty()) {
            JsonValue res = JsonValue::makeObj();
            res.objVal["status"] = JsonValue::makeStr("failed");
            res.objVal["error"] = JsonValue::makeStr("Arquivo nao encontrado.");
            return res;
        }

        auto kind = sectionFromStrings(sec, layer);
        auto loadRes = host_.loadBankSync(kind, resolvedPath, bank, preset);
        if (loadRes.status != nord::NativeLoadStatus::Loaded || !loadRes.bank) {
            JsonValue res = JsonValue::makeObj();
            res.objVal["status"] = JsonValue::makeStr("failed");
            res.objVal["error"] = JsonValue::makeStr(loadRes.error.empty() ? "Formato invalido." : loadRes.error);
            return res;
        }

        JsonValue out = JsonValue::makeObj();
        out.objVal["status"] = JsonValue::makeStr("loaded");
        out.objVal["format"] = JsonValue::makeStr(loadRes.format);
        out.objVal["name"] = JsonValue::makeStr(loadRes.bankName.empty() ? name : loadRes.bankName);
        out.objVal["path"] = JsonValue::makeStr(loadRes.path);
        out.objVal["bank"] = JsonValue::makeNum(bank);
        out.objVal["preset"] = JsonValue::makeNum(preset);
        JsonValue presetsArr = JsonValue::makeArr();
        for (const auto& p : loadRes.presets) {
            JsonValue po = JsonValue::makeObj();
            po.objVal["bank"] = JsonValue::makeNum(p.bank);
            po.objVal["preset"] = JsonValue::makeNum(p.preset);
            po.objVal["name"] = JsonValue::makeStr(p.name);
            presetsArr.arrVal.push_back(std::move(po));
        }
        out.objVal["presets"] = std::move(presetsArr);
        return out;
    }

    JsonValue extractNordBackupReq(const JsonValue& payload) {
        std::string name = payload.getStr("name", "backup.ns4b");
        std::string path = payload.getStr("path", "");
        std::string b64 = payload.getStr("base64", "");

        std::wstring backupsDirW = cacheDir_ + L"\\NordBackups";
        CreateDirectoryW(backupsDirW.c_str(), nullptr);

        std::string resolvedPath = path;
        std::wstring tempW;
        if (resolvedPath.empty() && !b64.empty()) {
            auto bytes = decodeBase64(b64);
            if (!bytes.empty()) {
                std::string safe;
                for (char c : name) {
                    safe.push_back((std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') ? c : '_');
                }
                tempW = backupsDirW + L"\\upload_" + utf8ToWide(safe.empty() ? "backup.ns4b" : safe);
                std::ofstream ofs(std::filesystem::path(tempW), std::ios::binary | std::ios::trunc);
                ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                resolvedPath = wideToUtf8(tempW);
            }
        }

        if (resolvedPath.empty()) {
            JsonValue res = JsonValue::makeObj();
            res.objVal["ok"] = JsonValue::makeBool(false);
            res.objVal["error"] = JsonValue::makeStr("Arquivo de backup Nord nao encontrado.");
            return res;
        }

        nord::NordBackupExtractResult res = nord::extractNordBackup(resolvedPath, wideToUtf8(backupsDirW));
        if (!tempW.empty()) {
            std::error_code ec;
            std::filesystem::remove(std::filesystem::path(tempW), ec);
        }

        JsonValue out = JsonValue::makeObj();
        out.objVal["ok"] = JsonValue::makeBool(res.ok);
        out.objVal["error"] = JsonValue::makeStr(res.error);
        out.objVal["backupName"] = JsonValue::makeStr(res.backupName);
        out.objVal["programCount"] = JsonValue::makeNum(res.programCount);
        out.objVal["skippedCount"] = JsonValue::makeNum(res.skippedCount);
        JsonValue arr = JsonValue::makeArr();
        for (const auto& e : res.entries) {
            JsonValue item = JsonValue::makeObj();
            item.objVal["name"] = JsonValue::makeStr(e.name);
            item.objVal["path"] = JsonValue::makeStr(e.path);
            item.objVal["size"] = JsonValue::makeNum(static_cast<double>(e.size));
            item.objVal["kind"] = JsonValue::makeStr(e.kind);
            item.objVal["archivePath"] = JsonValue::makeStr(e.archivePath);
            arr.arrVal.push_back(std::move(item));
        }
        out.objVal["entries"] = std::move(arr);
        return out;
    }

    JsonValue pickFilesDialog(HWND hwnd) {
        std::vector<wchar_t> fileBuf(32768, L'\0');
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd;
        ofn.lpstrFilter = L"Instrumentos, Backups Nord & Audio (*.sf2;*.sf3;*.sfz;*.npno;*.nsmp;*.nsmp3;*.nsmp4;*.ns4b;*.ns3fb;*.ns3b;*.ns2b;*.ne6b;*.ne5b;*.nl4b;*.svz;*.wav;*.aiff;*.flac;*.ogg;*.mp3)\0*.sf2;*.sf3;*.sfz;*.npno;*.nsmp;*.nsmp3;*.nsmp4;*.ns4b;*.ns3fb;*.ns3b;*.ns2b;*.ne6b;*.ne5b;*.nl4b;*.svz;*.wav;*.aif;*.aiff;*.flac;*.ogg;*.mp3\0Todos os arquivos (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf.data();
        ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
        ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT;

        JsonValue files = JsonValue::makeArr();

        if (GetOpenFileNameW(&ofn)) {
            const wchar_t* p = fileBuf.data();
            std::wstring first(p);
            p += first.size() + 1;
            auto pushFile = [&](const std::wstring& fullW, const std::string& fname) {
                std::error_code ec;
                auto fsz = std::filesystem::file_size(std::filesystem::path(fullW), ec);
                JsonValue f = JsonValue::makeObj();
                f.objVal["path"] = JsonValue::makeStr(wideToUtf8(fullW));
                f.objVal["name"] = JsonValue::makeStr(fname);
                f.objVal["size"] = JsonValue::makeNum(ec ? 0.0 : static_cast<double>(fsz));
                files.arrVal.push_back(std::move(f));
            };
            if (*p == L'\0') {
                std::string u = wideToUtf8(first);
                size_t slash = u.find_last_of("\\/");
                pushFile(first, slash == std::string::npos ? u : u.substr(slash + 1));
            } else {
                while (*p) {
                    std::wstring full = first + L"\\" + p;
                    pushFile(full, wideToUtf8(p));
                    p += std::wcslen(p) + 1;
                }
            }
        }
        return files;
    }

    std::vector<AudioDeviceInfo> enumerateWasapiOutputs() {
        std::vector<AudioDeviceInfo> list;
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            std::string defId;
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
                LPWSTR idW = nullptr;
                if (SUCCEEDED(defDev->GetId(&idW)) && idW) {
                    defId = wideToUtf8(idW);
                    CoTaskMemFree(idW);
                }
            }
            ComPtr<IMMDeviceCollection> col;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
                UINT count = 0;
                col->GetCount(&count);
                for (UINT i = 0; i < count; ++i) {
                    ComPtr<IMMDevice> dev;
                    if (FAILED(col->Item(i, &dev)) || !dev) continue;
                    LPWSTR idW = nullptr;
                    if (FAILED(dev->GetId(&idW)) || !idW) continue;
                    std::string id = wideToUtf8(idW);
                    CoTaskMemFree(idW);
                    std::string name = "Windows Audio";
                    ComPtr<IPropertyStore> props;
                    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                        PROPVARIANT var;
                        PropVariantInit(&var);
                        if (SUCCEEDED(props->GetValue(kPropDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
                            name = wideToUtf8(var.pwszVal);
                        }
                        PropVariantClear(&var);
                    }
                    list.push_back({ id, name, id == defId });
                }
            }
        }
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return list;
    }

    std::vector<AudioDeviceInfo> enumerateAsioDrivers() {
        std::vector<AudioDeviceInfo> list;
        HKEY hAsio = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &hAsio) != ERROR_SUCCESS) {
            return list;
        }
        DWORD idx = 0;
        wchar_t keyName[256]{};
        DWORD nameLen = static_cast<DWORD>(std::size(keyName));
        while (RegEnumKeyExW(hAsio, idx++, keyName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            std::string label = wideToUtf8(keyName);
            HKEY hSub = nullptr;
            if (RegOpenKeyExW(hAsio, keyName, 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
                wchar_t desc[256]{};
                DWORD descBytes = sizeof(desc);
                DWORD valType = 0;
                if (RegQueryValueExW(hSub, L"Description", nullptr, &valType, reinterpret_cast<LPBYTE>(desc), &descBytes) == ERROR_SUCCESS &&
                    (valType == REG_SZ || valType == REG_EXPAND_SZ) && desc[0] != L'\0') {
                    label = wideToUtf8(desc);
                }
                RegCloseKey(hSub);
            }
            list.push_back({ "asio:" + label, label + " (ASIO)", false });
            nameLen = static_cast<DWORD>(std::size(keyName));
        }
        RegCloseKey(hAsio);
        return list;
    }

    void startAudio() {
        if (audioRunning_.load()) return;
        audioStop_.store(false);
        audioRunning_.store(true);
        audioThread_ = std::thread([this]() { audioThreadProc(); });
    }

    void stopAudio() {
        audioStop_.store(true);
        if (audioThread_.joinable()) audioThread_.join();
        audioRunning_.store(false);
    }

    void restartAudio() {
        stopAudio();
        startAudio();
    }

    void audioThreadProc() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD taskIdx = 0;
        HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> renderClient;
        HANDLE hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            if (selectedDeviceId_ != "default" && !selectedDeviceId_.empty()) {
                enumerator->GetDevice(utf8ToWide(selectedDeviceId_).c_str(), &device);
            }
            if (!device) {
                enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            }
        }

        WAVEFORMATEX* mixFmt = nullptr;
        UINT32 bufferFrames = 0;
        if (device && SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) {
            if (SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt) {
                // Request 32-bit IEEE float stereo/multi-channel mix format at shared rate
                WAVEFORMATEXTENSIBLE fmt{};
                fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                fmt.Format.nChannels = std::max<WORD>(2, mixFmt->nChannels);
                fmt.Format.nSamplesPerSec = mixFmt->nSamplesPerSec;
                fmt.Format.wBitsPerSample = 32;
                fmt.Format.nBlockAlign = fmt.Format.nChannels * 4;
                fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * fmt.Format.nBlockAlign;
                fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
                fmt.Samples.wValidBitsPerSample = 32;
                fmt.dwChannelMask = (fmt.Format.nChannels >= 2) ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) : SPEAKER_FRONT_CENTER;
                fmt.SubFormat = kSubFormatIeeeFloat;

                WAVEFORMATEX* closest = nullptr;
                HRESULT sup = client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &fmt.Format, &closest);
                const WAVEFORMATEX* chosen = (sup == S_OK) ? &fmt.Format : (closest ? closest : mixFmt);

                activeSampleRate_.store(static_cast<double>(chosen->nSamplesPerSec));
                host_.setSampleRate(activeSampleRate_.load());

                REFERENCE_TIME hnsDuration = 100000; // 10ms shared period
                HRESULT hrInit = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                    hnsDuration, 0, chosen, nullptr);
                if (FAILED(hrInit)) {
                    hrInit = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 200000, 0, mixFmt, nullptr);
                }

                if (SUCCEEDED(hrInit) &&
                    SUCCEEDED(client->GetBufferSize(&bufferFrames)) &&
                    SUCCEEDED(client->GetService(IID_PPV_ARGS(&renderClient)))) {
                    activeBufferSize_.store(static_cast<int>(bufferFrames));
                    const bool eventDriven = SUCCEEDED(client->SetEventHandle(hEvent));
                    const UINT32 outCh = chosen->nChannels;
                    const bool isFloat = (chosen->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
                                         (chosen->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                                          IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(chosen)->SubFormat, kSubFormatIeeeFloat));

                    std::vector<float> bufL(bufferFrames, 0.0f);
                    std::vector<float> bufR(bufferFrames, 0.0f);

                    client->Start();
                    while (!audioStop_.load(std::memory_order_relaxed)) {
                        if (eventDriven) {
                            WaitForSingleObject(hEvent, 20);
                        } else {
                            Sleep(4);
                        }
                        UINT32 padding = 0;
                        if (FAILED(client->GetCurrentPadding(&padding))) break;
                        UINT32 avail = (bufferFrames > padding) ? (bufferFrames - padding) : 0;
                        if (avail == 0) continue;

                        BYTE* dst = nullptr;
                        if (SUCCEEDED(renderClient->GetBuffer(avail, &dst)) && dst) {
                            const double sr = activeSampleRate_.load();
                            constexpr UINT32 kMaxChunk = 4096;
                            UINT32 rendered = 0;
                            while (rendered < avail) {
                                const UINT32 chunk = std::min(avail - rendered, kMaxChunk);
                                host_.renderStereo(bufL.data() + rendered, bufR.data() + rendered, static_cast<int>(chunk), sr);
                                rendered += chunk;
                            }
                            if (isFloat) {
                                float* out = reinterpret_cast<float*>(dst);
                                for (UINT32 i = 0; i < avail; ++i) {
                                    if (outCh == 1) {
                                        out[i] = 0.5f * (bufL[i] + bufR[i]);
                                    } else {
                                        out[i * outCh] = bufL[i];
                                        out[i * outCh + 1] = bufR[i];
                                        for (UINT32 c = 2; c < outCh; ++c) out[i * outCh + c] = 0.0f;
                                    }
                                }
                            } else {
                                int16_t* out = reinterpret_cast<int16_t*>(dst);
                                for (UINT32 i = 0; i < avail; ++i) {
                                    auto toI16 = [](float x) -> int16_t {
                                        float c = std::clamp(x, -1.0f, 1.0f);
                                        return static_cast<int16_t>(std::lrintf(c * 32767.0f));
                                    };
                                    if (outCh == 1) {
                                        out[i] = toI16(0.5f * (bufL[i] + bufR[i]));
                                    } else {
                                        out[i * outCh] = toI16(bufL[i]);
                                        out[i * outCh + 1] = toI16(bufR[i]);
                                        for (UINT32 c = 2; c < outCh; ++c) out[i * outCh + c] = 0;
                                    }
                                }
                            }
                            renderClient->ReleaseBuffer(avail, 0);
                        }
                    }
                    client->Stop();
                }
                if (closest) CoTaskMemFree(closest);
                CoTaskMemFree(mixFmt);
            }
        }

        if (hEvent) CloseHandle(hEvent);
        if (hTask) AvRevertMmThreadCharacteristics(hTask);
        CoUninitialize();
    }

    static void CALLBACK midiInCallback(HMIDIIN, UINT wMsg, DWORD_PTR dwInstance, DWORD_PTR dwParam1, DWORD_PTR) {
        if (wMsg != MIM_DATA) return;
        auto* self = reinterpret_cast<WindowsAudioMidiEngine*>(dwInstance);
        if (!self) return;
        const uint8_t st = static_cast<uint8_t>(dwParam1 & 0xFF);
        const uint8_t d1 = static_cast<uint8_t>((dwParam1 >> 8) & 0x7F);
        const uint8_t d2 = static_cast<uint8_t>((dwParam1 >> 16) & 0x7F);
        const uint8_t cmd = st & 0xF0;

        if (self->onEvent_) {
            JsonValue ev = JsonValue::makeObj();
            ev.objVal["status"] = JsonValue::makeNum(st);
            ev.objVal["data1"] = JsonValue::makeNum(d1);
            ev.objVal["data2"] = JsonValue::makeNum(d2);
            ev.objVal["channel"] = JsonValue::makeNum(static_cast<double>((st & 0x0F) + 1));
            ev.objVal["handledNatively"] = JsonValue::makeBool(false);
            self->onEvent_("midiEvent", ev);
        } else if (cmd == 0x90 && d2 > 0) {
            self->host_.noteOn(nord::Sf2SectionKind::PianoA, d1, static_cast<float>(d2) / 127.0f);
        } else if (cmd == 0x80 || (cmd == 0x90 && d2 == 0)) {
            self->host_.noteOff(nord::Sf2SectionKind::PianoA, d1);
        } else if (cmd == 0xB0 && d1 == 64) {
            self->host_.setSustain(nord::Sf2SectionKind::PianoA, d2 >= 64);
        }
    }

    void closeMidiInputs() {
        std::lock_guard<std::mutex> lock(midiMutex_);
        for (HMIDIIN h : openMidiHandles_) {
            midiInStop(h);
            midiInClose(h);
        }
        openMidiHandles_.clear();
        midiDevices_.clear();
    }

    void rescanMidiInternal() {
        closeMidiInputs();
        std::lock_guard<std::mutex> lock(midiMutex_);
        UINT count = midiInGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            MIDIINCAPSW caps{};
            if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            std::string id = "winmidi-" + std::to_string(i);
            midiDevices_.push_back({ id, wideToUtf8(caps.szPname), i });
            HMIDIIN h = nullptr;
            if (midiInOpen(&h, i, reinterpret_cast<DWORD_PTR>(&midiInCallback), reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION) == MMSYSERR_NOERROR && h) {
                midiInStart(h);
                openMidiHandles_.push_back(h);
            }
        }
    }

    JsonValue buildAudioMidiState() {
        const double sr = activeSampleRate_.load();
        const int buf = activeBufferSize_.load();
        const double latencyMs = (sr > 0.0) ? (static_cast<double>(buf) / sr) * 1000.0 : 10.0;
        auto wasapiDevs = enumerateWasapiOutputs();
        std::string activeName = "Windows Default WASAPI";
        for (const auto& d : wasapiDevs) {
            if ((selectedDeviceId_ == "default" && d.isDefault) || d.id == selectedDeviceId_) {
                activeName = d.name;
                break;
            }
        }

        JsonValue state = JsonValue::makeObj();
        state.objVal["driver"] = JsonValue::makeStr("wasapi");
        state.objVal["driverMode"] = JsonValue::makeStr("wasapi");
        state.objVal["platform"] = JsonValue::makeStr("windows");
        state.objVal["transport"] = JsonValue::makeStr("WASAPI");
        state.objVal["running"] = JsonValue::makeBool(audioRunning_.load());
        state.objVal["sampleRate"] = JsonValue::makeNum(sr);
        state.objVal["bufferSize"] = JsonValue::makeNum(buf);
        state.objVal["bufferSamples"] = JsonValue::makeNum(buf);
        state.objVal["latencyMs"] = JsonValue::makeNum(latencyMs);
        state.objVal["outputChannels"] = JsonValue::makeNum(2);
        state.objVal["activeDeviceName"] = JsonValue::makeStr(activeName);
        state.objVal["selectedDeviceId"] = JsonValue::makeStr(selectedDeviceId_);
        state.objVal["selectedOutputId"] = JsonValue::makeStr(selectedDeviceId_);

        JsonValue srArr = JsonValue::makeArr();
        srArr.arrVal.push_back(JsonValue::makeNum(sr));
        state.objVal["supportedSampleRates"] = std::move(srArr);

        JsonValue bufArr = JsonValue::makeArr();
        bufArr.arrVal.push_back(JsonValue::makeNum(buf));
        state.objVal["supportedBufferSizes"] = std::move(bufArr);

        JsonValue outs = JsonValue::makeArr();
        JsonValue audioDevs = JsonValue::makeArr();
        for (const auto& d : wasapiDevs) {
            JsonValue o = JsonValue::makeObj();
            o.objVal["id"] = JsonValue::makeStr(d.id);
            o.objVal["uid"] = JsonValue::makeStr(d.id);
            o.objVal["name"] = JsonValue::makeStr(d.name);
            o.objVal["isDefault"] = JsonValue::makeBool(d.isDefault);
            outs.arrVal.push_back(o);
            audioDevs.arrVal.push_back(std::move(o));
        }
        auto asioDevs = enumerateAsioDrivers();
        JsonValue asioArr = JsonValue::makeArr();
        for (const auto& a : asioDevs) {
            JsonValue ao = JsonValue::makeObj();
            ao.objVal["id"] = JsonValue::makeStr(a.id);
            ao.objVal["uid"] = JsonValue::makeStr(a.id);
            ao.objVal["name"] = JsonValue::makeStr(a.name);
            ao.objVal["driver"] = JsonValue::makeStr("asio");
            asioArr.arrVal.push_back(std::move(ao));
        }
        state.objVal["asioDrivers"] = std::move(asioArr);
        state.objVal["supportsAsio"] = JsonValue::makeBool(!asioDevs.empty());
        state.objVal["outputs"] = std::move(outs);
        state.objVal["audioDevices"] = std::move(audioDevs);
        state.objVal["audioInputDevices"] = JsonValue::makeArr();

        JsonValue ins = JsonValue::makeArr();
        size_t midiCount = 0;
        {
            std::lock_guard<std::mutex> lock(midiMutex_);
            midiCount = midiDevices_.size();
            for (const auto& m : midiDevices_) {
                JsonValue mo = JsonValue::makeObj();
                mo.objVal["id"] = JsonValue::makeStr(m.id);
                mo.objVal["name"] = JsonValue::makeStr(m.name);
                ins.arrVal.push_back(std::move(mo));
            }
        }
        state.objVal["midiInputs"] = std::move(ins);
        state.objVal["midiOutputs"] = JsonValue::makeArr();
        state.objVal["midiClientReady"] = JsonValue::makeBool(true);
        state.objVal["midiInputPortReady"] = JsonValue::makeBool(true);
        state.objVal["midiSourcesCount"] = JsonValue::makeNum(static_cast<double>(midiCount));
        state.objVal["midiConnectedCount"] = JsonValue::makeNum(static_cast<double>(midiCount));
        return state;
    }

    EventFn onEvent_;
    nord::CrossPlatformHost host_;
    std::wstring cacheDir_;

    std::string selectedDeviceId_ = "default";
    std::atomic<double> activeSampleRate_{48000.0};
    std::atomic<int> activeBufferSize_{480};
    std::atomic<bool> audioStop_{false};
    std::atomic<bool> audioRunning_{false};
    std::atomic<bool> stopping_{false};
    std::thread audioThread_;
    std::thread reclaimThread_;

    std::mutex midiMutex_;
    std::vector<MidiDeviceInfo> midiDevices_;
    std::vector<HMIDIIN> openMidiHandles_;
    std::string midiInputFilter_ = "all";
    bool hasEnabledFilter_ = false;
    std::vector<std::string> enabledMidiIds_;

    float organSecLevel_ = 0.896f;
    float pianoSecLevel_ = 0.896f;
    float stringsSecLevel_ = 0.896f;
    float synthSecLevel_ = 0.896f;
    std::array<float, nord::kNumSf2Sections> layerGain_{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
};

// ============================================================================
// Win32 + WebView2 Host Window
// ============================================================================

struct AppWindowState {
    HWND hwnd = nullptr;
    std::atomic<bool> closing{false};
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> webview;
    std::unique_ptr<WindowsAudioMidiEngine> engine;
};

constexpr UINT WM_APP_EVAL_JS = WM_APP + 1;

void postJsToWindow(HWND hwnd, const std::wstring& script) {
    if (!hwnd || !IsWindow(hwnd)) return;
    auto* copy = new std::wstring(script);
    if (!PostMessageW(hwnd, WM_APP_EVAL_JS, 0, reinterpret_cast<LPARAM>(copy))) {
        delete copy;
    }
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<AppWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_SIZE:
            if (app && app->controller) {
                RECT bounds{};
                GetClientRect(hwnd, &bounds);
                app->controller->put_Bounds(bounds);
            }
            return 0;
        case WM_APP_EVAL_JS: {
            std::unique_ptr<std::wstring> script(reinterpret_cast<std::wstring*>(lParam));
            if (app && !app->closing.load(std::memory_order_relaxed) && app->webview && script) {
                app->webview->ExecuteScript(script->c_str(), nullptr);
            }
            return 0;
        }
        case WM_DESTROY:
            if (app) {
                app->closing.store(true, std::memory_order_relaxed);
                if (app->engine) app->engine->shutdown();
            }
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto app = std::make_unique<AppWindowState>();

    HICON hIconBig = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    HICON hIconSmall = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    if (!hIconBig) hIconBig = LoadIconW(nullptr, IDI_APPLICATION);
    if (!hIconSmall) hIconSmall = hIconBig;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSmall;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(20, 20, 23));
    wc.lpszClassName = L"WorkestraPianoWinClass";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"WorkestraPiano \u2014 Native WASAPI / ASIO Audio",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1460, 860,
        nullptr, nullptr, hInstance, nullptr
    );
    app->hwnd = hwnd;
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIconBig));
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIconSmall));
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app.get()));

    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

    app->engine = std::make_unique<WindowsAudioMidiEngine>([hwnd](const std::string& evType, const JsonValue& data) {
        std::string js = "window.__workestraNativeEvent && window.__workestraNativeEvent(" +
                         jsonEscape(evType) + "," + jsonSerialize(data) + ");";
        postJsToWindow(hwnd, utf8ToWide(js));
    });
    app->engine->start();

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    wchar_t appData[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", appData, MAX_PATH);
    std::wstring userDataDir = std::wstring(appData) + L"\\WorkestraPiano\\WebView2";

    AppWindowState* appPtr = app.get();
    CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        userDataDir.c_str(),
        nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [appPtr](HRESULT envHr, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(envHr) || !env) return envHr;
                appPtr->env = env;
                env->CreateCoreWebView2Controller(
                    appPtr->hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [appPtr](HRESULT ctrlHr, ICoreWebView2Controller* controller) -> HRESULT {
                            if (FAILED(ctrlHr) || !controller) return ctrlHr;
                            appPtr->controller = controller;
                            controller->get_CoreWebView2(&appPtr->webview);

                            RECT bounds{};
                            GetClientRect(appPtr->hwnd, &bounds);
                            controller->put_Bounds(bounds);

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(appPtr->webview->get_Settings(&settings)) && settings) {
                                settings->put_IsWebMessageEnabled(TRUE);
                                settings->put_AreDefaultScriptDialogsEnabled(TRUE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                                ComPtr<ICoreWebView2Settings3> settings3;
                                if (SUCCEEDED(settings.As(&settings3)) && settings3) {
                                    settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                                }
                            }

                            // Serve all WebUI files directly from encrypted in-binary RAM archive (no loose WebUI folder)
                            appPtr->webview->AddWebResourceRequestedFilter(
                                L"https://workestra.local/*",
                                COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                            EventRegistrationToken reqToken{};
                            appPtr->webview->add_WebResourceRequested(
                                Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                    [appPtr](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                                        if (!appPtr->env) return S_OK;
                                        ComPtr<ICoreWebView2WebResourceRequest> req;
                                        if (FAILED(args->get_Request(&req)) || !req) return S_OK;
                                        LPWSTR uriW = nullptr;
                                        if (FAILED(req->get_Uri(&uriW)) || !uriW) return S_OK;
                                        const std::string uri = wideToUtf8(uriW);
                                        CoTaskMemFree(uriW);

                                        nord::EmbeddedWebUIAsset asset;
                                        if (nord::lookupEmbeddedWebUI(uri, asset)) {
                                            ComPtr<IStream> stream;
                                            stream.Attach(SHCreateMemStream(
                                                asset.bytes.data(),
                                                static_cast<UINT>(asset.bytes.size())));
                                            std::wstring headersW =
                                                L"Content-Type: " + utf8ToWide(asset.mimeType) +
                                                L"\r\nCache-Control: no-store"
                                                L"\r\nAccess-Control-Allow-Origin: *";
                                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                                            if (SUCCEEDED(appPtr->env->CreateWebResourceResponse(
                                                    stream.Get(), 200, L"OK", headersW.c_str(), &resp)) && resp) {
                                                args->put_Response(resp.Get());
                                            }
                                        } else {
                                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                                            if (SUCCEEDED(appPtr->env->CreateWebResourceResponse(
                                                    nullptr, 404, L"Not Found", L"Content-Type: text/plain", &resp)) && resp) {
                                                args->put_Response(resp.Get());
                                            }
                                        }
                                        return S_OK;
                                    }).Get(),
                                &reqToken);

                            // Expose WKWebView-compatible window.webkit.messageHandlers.workestraNative shim
                            appPtr->webview->AddScriptToExecuteOnDocumentCreated(
                                L"window.webkit = window.webkit || {};"
                                L"window.webkit.messageHandlers = window.webkit.messageHandlers || {};"
                                L"window.webkit.messageHandlers.workestraNative = {"
                                L"  postMessage: function(msg) { window.chrome.webview.postMessage(msg); }"
                                L"};",
                                nullptr);

                            EventRegistrationToken token{};
                            appPtr->webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [appPtr](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR jsonW = nullptr;
                                        if (FAILED(args->get_WebMessageAsJson(&jsonW)) || !jsonW) return S_OK;
                                        std::string json = wideToUtf8(jsonW);
                                        CoTaskMemFree(jsonW);

                                        JsonValue msg;
                                        JsonParser parser(json);
                                        if (!parser.parse(msg) || msg.type != JsonValue::Type::Object) return S_OK;

                                        std::string type = msg.getStr("type", "");
                                        const JsonValue* payloadPtr = msg.find("payload");
                                        JsonValue payload = payloadPtr ? *payloadPtr : JsonValue::makeObj();

                                        const JsonValue* reqIdVal = msg.find("reqId");
                                        if (reqIdVal && reqIdVal->type == JsonValue::Type::Number) {
                                            int reqId = static_cast<int>(std::llround(reqIdVal->numVal));
                                            if (type == "pickSoundFiles") {
                                                JsonValue res = appPtr->engine->handleRequest(type, payload, appPtr->hwnd);
                                                std::string js = "window.__workestraNativeResolve && window.__workestraNativeResolve(" +
                                                                 std::to_string(reqId) + ", true, " + jsonSerialize(res) + ", null);";
                                                postJsToWindow(appPtr->hwnd, utf8ToWide(js));
                                            } else {
                                                std::thread([appPtr, reqId, type, payload]() {
                                                    JsonValue res = appPtr->engine->handleRequest(type, payload, appPtr->hwnd);
                                                    std::string js = "window.__workestraNativeResolve && window.__workestraNativeResolve(" +
                                                                     std::to_string(reqId) + ", true, " + jsonSerialize(res) + ", null);";
                                                    postJsToWindow(appPtr->hwnd, utf8ToWide(js));
                                                }).detach();
                                            }
                                        } else {
                                            appPtr->engine->handleFireAndForget(type, payload);
                                        }
                                        return S_OK;
                                    }).Get(),
                                &token);

                            appPtr->webview->Navigate(L"https://workestra.local/index.html");
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
