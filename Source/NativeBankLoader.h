#pragma once

#include "Sf2Engine.h"
#include "SfzParser.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nord {

enum class NativeLoadStatus {
    Loaded,
    Failed
};

struct NativePresetInfo {
    int bank = 0;
    int preset = 0;
    std::string name;
};

struct NativeLoadResult {
    NativeLoadStatus status = NativeLoadStatus::Failed;
    std::string path;
    std::string format;
    std::string bankName;
    std::string error;
    std::shared_ptr<const Sf2Bank> bank;
    std::vector<NativePresetInfo> presets;
};

using NativeLoadCallback = std::function<void(const NativeLoadResult&)>;

class NativeBankLoader {
public:
    explicit NativeBankLoader(size_t maxCacheEntries = 12,
                              size_t maxCacheBytes = 768ull * 1024ull * 1024ull);
    ~NativeBankLoader();

    NativeBankLoader(const NativeBankLoader&) = delete;
    NativeBankLoader& operator=(const NativeBankLoader&) = delete;

    // Plug in JUCE AudioFormatManager (registerBasicFormats) or CoreAudio ExtAudioFile
    void setAudioFileDecoder(AudioFileDecodeFn fn);

    // Synchronous decode (call only from background/worker threads, never on the audio thread)
    NativeLoadResult loadFromPath(const std::string& path);

    // Asynchronous queue executed on dedicated background thread
    void loadAsync(const std::string& path, NativeLoadCallback callback);

    void clearCache();
    void removeFromCache(const std::string& path);

    static std::string detectFormatExtension(const std::string& path);
    static bool isSupportedExtension(const std::string& ext);

#if defined(NORD_HAS_JUCE)
    // Helper creating a decoder backed by juce::AudioFormatManager::registerBasicFormats()
    static AudioFileDecodeFn makeJuceAudioFileDecoder();
#endif

private:
    struct CacheEntry {
        std::string key;
        std::shared_ptr<const Sf2Bank> bank;
        std::string format;
        std::vector<NativePresetInfo> presets;
        size_t approxBytes = 0;
    };

    struct Job {
        std::string path;
        NativeLoadCallback callback;
    };

    void workerLoop();
    bool tryGetFromCache(const std::string& key, NativeLoadResult& outResult);
    void putInCache(const std::string& key, const NativeLoadResult& result);
    static std::vector<NativePresetInfo> extractPresets(const std::shared_ptr<const Sf2Bank>& bank);
    static size_t estimateBankBytes(const std::shared_ptr<const Sf2Bank>& bank);

    AudioFileDecodeFn audioDecoder_;
    std::mutex decoderMutex_;

    const size_t maxCacheEntries_;
    const size_t maxCacheBytes_;
    size_t currentCacheBytes_ = 0;
    std::list<CacheEntry> lruList_;
    std::unordered_map<std::string, std::list<CacheEntry>::iterator> cacheMap_;
    std::mutex cacheMutex_;

    std::queue<Job> jobs_;
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

} // namespace nord
