#include "NativeBankLoader.h"
#include "NordBankDecoder.h"
#include "SvzDecoder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

#if defined(NORD_HAS_STB_VORBIS) && NORD_HAS_STB_VORBIS
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#endif

#if defined(NORD_HAS_JUCE)
#include <juce_audio_formats/juce_audio_formats.h>
#endif

namespace nord {
namespace {

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string baseNameNoExt(const std::string& path) {
    std::string p = path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    const size_t slash = p.find_last_of('/');
    if (slash != std::string::npos) p = p.substr(slash + 1);
    const size_t dot = p.find_last_of('.');
    if (dot != std::string::npos) p = p.substr(0, dot);
    return p;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& outBytes, std::string& outError) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        outError = "Nao foi possivel abrir o arquivo: " + path;
        return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size <= 0) {
        outError = "Arquivo vazio ou invalido: " + path;
        return false;
    }
    outBytes.resize(static_cast<size_t>(size));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(outBytes.data()), size)) {
        outError = "Erro de leitura do disco em: " + path;
        outBytes.clear();
        return false;
    }
    return true;
}

int16_t floatToPcm16(float x) {
    const float c = std::max(-1.0f, std::min(1.0f, x));
    return static_cast<int16_t>(std::lrintf(c * 32767.0f));
}

bool isRiffSfbk(const std::vector<uint8_t>& bytes) {
    return bytes.size() >= 12 &&
           std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
           std::memcmp(bytes.data() + 8, "sfbk", 4) == 0;
}

#if defined(NORD_HAS_STB_VORBIS) && NORD_HAS_STB_VORBIS
bool decodeOggWithStb(const std::vector<uint8_t>& bytes,
                      DecodedAudioFile& outAudio,
                      std::string& outError) {
    int channels = 0;
    int sampleRate = 0;
    short* interleaved = nullptr;
    const int frames = stb_vorbis_decode_memory(
        bytes.data(), static_cast<int>(bytes.size()), &channels, &sampleRate, &interleaved);
    if (frames <= 0 || !interleaved || channels <= 0) {
        if (interleaved) free(interleaved);
        outError = "Falha ao decodificar Ogg Vorbis via stb_vorbis.";
        return false;
    }
    outAudio.sampleRate = sampleRate > 0 ? static_cast<uint32_t>(sampleRate) : 44100u;
    outAudio.numChannels = channels >= 2 ? 2u : 1u;
    outAudio.left.resize(static_cast<size_t>(frames));
    if (outAudio.numChannels == 2u) {
        outAudio.right.resize(static_cast<size_t>(frames));
    } else {
        outAudio.right.clear();
    }
    for (int i = 0; i < frames; ++i) {
        outAudio.left[static_cast<size_t>(i)] =
            static_cast<float>(interleaved[i * channels]) / 32768.0f;
        if (outAudio.numChannels == 2u) {
            outAudio.right[static_cast<size_t>(i)] =
                static_cast<float>(interleaved[i * channels + 1]) / 32768.0f;
        }
    }
    free(interleaved);
    return true;
}
#endif

std::shared_ptr<const Sf2Bank> buildSingleAudioBank(const std::string& path,
                                                    const DecodedAudioFile& decoded,
                                                    std::string* outError) {
    if (decoded.left.empty()) {
        if (outError) *outError = "O arquivo de audio nao contem amostras validas.";
        return nullptr;
    }

    const bool isStereo = !decoded.right.empty() && decoded.right.size() == decoded.left.size();
    const uint32_t sr = decoded.sampleRate > 0 ? decoded.sampleRate : 44100u;

    std::vector<int16_t> pool;
    pool.reserve(decoded.left.size() * (isStereo ? 2 : 1) + 64);

    const uint32_t lStart = 0;
    for (float s : decoded.left) pool.push_back(floatToPcm16(s));
    const uint32_t lEnd = static_cast<uint32_t>(pool.size());
    for (int i = 0; i < 32; ++i) pool.push_back(0);

    uint32_t rStart = 0;
    uint32_t rEnd = 0;
    if (isStereo) {
        rStart = static_cast<uint32_t>(pool.size());
        for (float s : decoded.right) pool.push_back(floatToPcm16(s));
        rEnd = static_cast<uint32_t>(pool.size());
        for (int i = 0; i < 32; ++i) pool.push_back(0);
    }

    Sf2Preset preset;
    preset.name = baseNameNoExt(path);
    if (preset.name.empty()) preset.name = "Sample";
    preset.bank = 0;
    preset.preset = 0;

    auto makeZone = [&](uint32_t start, uint32_t end, uint16_t sampleType, float pan) {
        Sf2Zone z;
        z.keyLo = 0;
        z.keyHi = 127;
        z.velLo = 0;
        z.velHi = 127;
        z.sampleRate = sr;
        z.start = start;
        z.end = end;
        z.loopStart = start;
        z.loopEnd = end;
        z.sampleModes = 0;
        z.rootKey = 60;
        z.attenuationGain = 1.0f;
        z.pan = pan;
        z.attackSec = 0.002f;
        z.holdSec = 0.0f;
        z.decaySec = 0.02f;
        z.sustainLevel = 1.0f;
        z.releaseSec = 0.14f;
        z.sampleType = sampleType;
        return z;
    };

    if (isStereo) {
        preset.zones.push_back(makeZone(lStart, lEnd, 4, -1.0f));
        preset.zones.push_back(makeZone(rStart, rEnd, 2, 1.0f));
    } else {
        preset.zones.push_back(makeZone(lStart, lEnd, 1, 0.0f));
    }

    std::vector<Sf2Preset> presets;
    presets.push_back(std::move(preset));
    return Sf2Bank::createDecodedBank(path, baseNameNoExt(path), std::move(pool), std::move(presets));
}

} // namespace

NativeBankLoader::NativeBankLoader(size_t maxCacheEntries, size_t maxCacheBytes)
    : maxCacheEntries_(std::max<size_t>(1, maxCacheEntries)),
      maxCacheBytes_(std::max<size_t>(16ull * 1024ull * 1024ull, maxCacheBytes)) {
    worker_ = std::thread(&NativeBankLoader::workerLoop, this);
}

NativeBankLoader::~NativeBankLoader() {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        stopping_.store(true);
    }
    queueCv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void NativeBankLoader::setAudioFileDecoder(AudioFileDecodeFn fn) {
    std::lock_guard<std::mutex> lock(decoderMutex_);
    audioDecoder_ = std::move(fn);
}

std::string NativeBankLoader::detectFormatExtension(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    return toLower(path.substr(dot + 1));
}

bool NativeBankLoader::isSupportedExtension(const std::string& extRaw) {
    const std::string ext = toLower(extRaw);
    return ext == "sf2" || ext == "sf3" || ext == "sfz" ||
           ext == "npno" || ext == "nsmp" || ext == "nsmp3" || ext == "nsmp4" ||
           ext == "svz" ||
           ext == "wav" || ext == "aiff" || ext == "aif" ||
           ext == "flac" || ext == "ogg" || ext == "mp3";
}

std::vector<NativePresetInfo> NativeBankLoader::extractPresets(const std::shared_ptr<const Sf2Bank>& bank) {
    std::vector<NativePresetInfo> out;
    if (!bank) return out;
    const auto& presets = bank->getPresets();
    out.reserve(presets.size());
    for (const auto& p : presets) {
        out.push_back(NativePresetInfo{p.bank, p.preset, p.name});
    }
    return out;
}

size_t NativeBankLoader::estimateBankBytes(const std::shared_ptr<const Sf2Bank>& bank) {
    if (!bank) return 0;
    return bank->getSamples().size() * sizeof(int16_t) +
           bank->getSampleHeaders().size() * sizeof(Sf2SampleHeader) + 4096;
}

bool NativeBankLoader::tryGetFromCache(const std::string& key, NativeLoadResult& outResult) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    auto it = cacheMap_.find(key);
    if (it == cacheMap_.end()) return false;
    lruList_.splice(lruList_.begin(), lruList_, it->second);
    const auto& entry = lruList_.front();
    outResult.status = NativeLoadStatus::Loaded;
    outResult.path = key;
    outResult.format = entry.format;
    outResult.bankName = entry.bank ? entry.bank->getBankName() : std::string{};
    outResult.bank = entry.bank;
    outResult.presets = entry.presets;
    outResult.error.clear();
    return true;
}

void NativeBankLoader::putInCache(const std::string& key, const NativeLoadResult& result) {
    if (!result.bank) return;
    const size_t approx = estimateBankBytes(result.bank);
    std::lock_guard<std::mutex> lock(cacheMutex_);

    auto existing = cacheMap_.find(key);
    if (existing != cacheMap_.end()) {
        currentCacheBytes_ = (currentCacheBytes_ >= existing->second->approxBytes)
            ? (currentCacheBytes_ - existing->second->approxBytes)
            : 0;
        lruList_.erase(existing->second);
        cacheMap_.erase(existing);
    }

    while (!lruList_.empty() &&
           (lruList_.size() >= maxCacheEntries_ || currentCacheBytes_ + approx > maxCacheBytes_)) {
        const auto& victim = lruList_.back();
        currentCacheBytes_ = (currentCacheBytes_ >= victim.approxBytes)
            ? (currentCacheBytes_ - victim.approxBytes)
            : 0;
        cacheMap_.erase(victim.key);
        lruList_.pop_back();
    }

    CacheEntry entry;
    entry.key = key;
    entry.bank = result.bank;
    entry.format = result.format;
    entry.presets = result.presets;
    entry.approxBytes = approx;
    lruList_.push_front(std::move(entry));
    cacheMap_[key] = lruList_.begin();
    currentCacheBytes_ += approx;
}

void NativeBankLoader::clearCache() {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    lruList_.clear();
    cacheMap_.clear();
    currentCacheBytes_ = 0;
}

void NativeBankLoader::removeFromCache(const std::string& path) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    auto it = cacheMap_.find(path);
    if (it == cacheMap_.end()) return;
    currentCacheBytes_ = (currentCacheBytes_ >= it->second->approxBytes)
        ? (currentCacheBytes_ - it->second->approxBytes)
        : 0;
    lruList_.erase(it->second);
    cacheMap_.erase(it);
}

void NativeBankLoader::workerLoop() {
    while (true) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [this]() { return stopping_.load() || !jobs_.empty(); });
            if (stopping_.load() && jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop();
        }
        NativeLoadResult res = loadFromPath(job.path);
        if (job.callback) job.callback(res);
    }
}

void NativeBankLoader::loadAsync(const std::string& path, NativeLoadCallback callback) {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        jobs_.push(Job{path, std::move(callback)});
    }
    queueCv_.notify_one();
}

NativeLoadResult NativeBankLoader::loadFromPath(const std::string& path) {
    NativeLoadResult result;
    result.path = path;
    result.format = detectFormatExtension(path);

    if (path.empty()) {
        result.error = "Caminho de arquivo vazio.";
        return result;
    }

    if (tryGetFromCache(path, result)) {
        return result;
    }

    AudioFileDecodeFn decoder;
    {
        std::lock_guard<std::mutex> lock(decoderMutex_);
        decoder = audioDecoder_;
    }

    std::string err;
    std::shared_ptr<const Sf2Bank> bank;

    const std::string& ext = result.format;

    if (ext == "sfz") {
        bank = SfzParser::parseFromFile(path, decoder, &err);
    } else if (ext == "wav" || ext == "aiff" || ext == "aif" ||
               ext == "flac" || ext == "ogg" || ext == "mp3") {
        DecodedAudioFile decoded;
        bool ok = false;
        if (decoder) {
            ok = decoder(path, decoded, err);
        }
#if defined(NORD_HAS_STB_VORBIS) && NORD_HAS_STB_VORBIS
        if (!ok && ext == "ogg") {
            std::vector<uint8_t> raw;
            if (readFileBytes(path, raw, err)) {
                ok = decodeOggWithStb(raw, decoded, err);
            }
        }
#endif
        if (!ok) {
            result.error = err.empty()
                ? ("Falha ao decodificar arquivo de audio ." + ext + ".")
                : err;
            return result;
        }
        bank = buildSingleAudioBank(path, decoded, &err);
    } else if (ext == "svz") {
        std::vector<uint8_t> raw;
        if (!readFileBytes(path, raw, err)) {
            result.error = err;
            return result;
        }
        bank = SvzDecoder::parseFromMemory(path, raw.data(), raw.size(), &err);
    } else if (ext == "sf2" || ext == "sf3" ||
               ext == "npno" || ext == "nsmp" || ext == "nsmp3" || ext == "nsmp4") {
        std::vector<uint8_t> raw;
        if (!readFileBytes(path, raw, err)) {
            result.error = err;
            return result;
        }
        if (NordBankDecoder::isCbinContainer(raw.data(), raw.size()) ||
            ext == "npno" || ext == "nsmp" || ext == "nsmp3" || ext == "nsmp4") {
            bank = NordBankDecoder::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else if (SvzDecoder::isSvzContainer(raw.data(), raw.size())) {
            result.format = "svz";
            bank = SvzDecoder::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else if (isRiffSfbk(raw) || ext == "sf2" || ext == "sf3") {
            bank = Sf2Bank::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else {
            err = "Assinatura binaria invalida para formato ." + ext;
        }
    } else {
        // Magic-byte fallback if extension is missing or uncommon
        std::vector<uint8_t> raw;
        if (!readFileBytes(path, raw, err)) {
            result.error = "Formato nao suportado: ." + ext;
            return result;
        }
        if (NordBankDecoder::isCbinContainer(raw.data(), raw.size())) {
            result.format = "cbin";
            bank = NordBankDecoder::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else if (SvzDecoder::isSvzContainer(raw.data(), raw.size())) {
            result.format = "svz";
            bank = SvzDecoder::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else if (isRiffSfbk(raw)) {
            result.format = "sf2";
            bank = Sf2Bank::parseFromMemory(path, raw.data(), raw.size(), &err);
        } else {
            result.error = "Formato nao suportado pelo motor nativo C++: ." + ext;
            return result;
        }
    }

    if (!bank || bank->empty()) {
        result.status = NativeLoadStatus::Failed;
        result.error = err.empty()
            ? ("Falha ao carregar banco nativo: " + path)
            : err;
        return result;
    }

    result.status = NativeLoadStatus::Loaded;
    result.bankName = bank->getBankName();
    result.bank = std::move(bank);
    result.presets = extractPresets(result.bank);
    result.error.clear();
    putInCache(path, result);
    return result;
}

#if defined(NORD_HAS_JUCE)
AudioFileDecodeFn NativeBankLoader::makeJuceAudioFileDecoder() {
    return [](const std::string& filePath, DecodedAudioFile& outAudio, std::string& outError) -> bool {
        juce::AudioFormatManager formatManager;
        formatManager.registerBasicFormats();

        const juce::File file(juce::String::fromUTF8(filePath.c_str()));
        if (!file.existsAsFile()) {
            outError = "Arquivo de audio nao encontrado: " + filePath;
            return false;
        }

        std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(file));
        if (!reader) {
            outError = "Formato de audio nao suportado pelo JUCE: " + filePath;
            return false;
        }

        const int64_t totalFrames = static_cast<int64_t>(reader->lengthInSamples);
        if (totalFrames <= 0) {
            outError = "Arquivo de audio vazio: " + filePath;
            return false;
        }
        // Safety cap (~120M frames stereo) against corrupted headers
        if (totalFrames > 120000000LL) {
            outError = "Arquivo de audio excede o limite de memoria: " + filePath;
            return false;
        }

        const int numCh = std::min<int>(2, std::max<int>(1, static_cast<int>(reader->numChannels)));
        juce::AudioBuffer<float> buffer(numCh, static_cast<int>(totalFrames));
        if (!reader->read(&buffer, 0, static_cast<int>(totalFrames), 0, true, numCh > 1)) {
            outError = "Falha ao ler amostras via JUCE AudioFormatReader: " + filePath;
            return false;
        }

        outAudio.sampleRate = reader->sampleRate > 0.0
            ? static_cast<uint32_t>(std::llround(reader->sampleRate))
            : 44100u;
        outAudio.numChannels = static_cast<uint32_t>(numCh);
        outAudio.left.assign(buffer.getReadPointer(0), buffer.getReadPointer(0) + totalFrames);
        if (numCh > 1) {
            outAudio.right.assign(buffer.getReadPointer(1), buffer.getReadPointer(1) + totalFrames);
        } else {
            outAudio.right.clear();
        }
        return true;
    };
}
#endif

} // namespace nord
