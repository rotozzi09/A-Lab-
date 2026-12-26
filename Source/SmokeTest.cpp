#include "CrossPlatformHost.h"
#include "EmbeddedWebUI.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

int main() {
    constexpr double kSampleRate = 48000.0;
    constexpr int kFrames = 256;
    constexpr uint32_t kToneLen = 4096;

    std::vector<int16_t> sineSamples(kToneLen, 0);
    for (uint32_t i = 0; i < kToneLen; ++i) {
        const double s = std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(i) / 100.0);
        sineSamples[i] = static_cast<int16_t>(s * 24000.0);
    }

    nord::Sf2Zone zone;
    zone.keyLo = 0;
    zone.keyHi = 127;
    zone.velLo = 0;
    zone.velHi = 127;
    zone.start = 0;
    zone.end = kToneLen;
    zone.loopStart = 0;
    zone.loopEnd = kToneLen;
    zone.sampleModes = 1;
    zone.sampleRate = 48000;
    zone.rootKey = 60;
    zone.attackSec = 0.002f;
    zone.releaseSec = 0.05f;

    nord::Sf2Preset preset;
    preset.name = "SmokeSine";
    preset.bank = 0;
    preset.preset = 0;
    preset.zones.push_back(zone);

    auto bank = nord::Sf2Bank::createDecodedBank(
        "smoke://sine",
        "SmokeBank",
        std::move(sineSamples),
        { preset }
    );

    if (!bank || bank->empty()) {
        std::cerr << "Failed to build decoded test bank\n";
        return 1;
    }

    nord::CrossPlatformHost host(kSampleRate, 1024);
    host.setStudioMode(false);
    host.setSectionGain(nord::Sf2SectionKind::PianoA, 1.0f);
    host.setSectionGain(nord::Sf2SectionKind::StringsB, 0.8f);

    // Trigger via low-level pool render sanity check
    nord::Sf2VoicePool pool;
    pool.setMaxActiveVoices(80);
    pool.triggerNote(nord::Sf2SectionKind::PianoA, bank, 0, 0, 60, 0.9f);
    pool.triggerNote(nord::Sf2SectionKind::StringsB, bank, 0, 0, 64, 0.8f);

    std::vector<float> organL(kFrames, 0.0f), organR(kFrames, 0.0f);
    std::vector<float> pianoAL(kFrames, 0.0f), pianoAR(kFrames, 0.0f);
    std::vector<float> pianoBL(kFrames, 0.0f), pianoBR(kFrames, 0.0f);
    std::vector<float> synthAL(kFrames, 0.0f), synthAR(kFrames, 0.0f);
    std::vector<float> synthBL(kFrames, 0.0f), synthBR(kFrames, 0.0f);
    std::vector<float> synthCL(kFrames, 0.0f), synthCR(kFrames, 0.0f);
    std::vector<float> stringsBL(kFrames, 0.0f), stringsBR(kFrames, 0.0f);

    nord::Sf2RenderBuses buses;
    buses.organL = organL.data();
    buses.organR = organR.data();
    buses.pianoAL = pianoAL.data();
    buses.pianoAR = pianoAR.data();
    buses.pianoBL = pianoBL.data();
    buses.pianoBR = pianoBR.data();
    buses.synthAL = synthAL.data();
    buses.synthAR = synthAR.data();
    buses.synthBL = synthBL.data();
    buses.synthBR = synthBR.data();
    buses.synthCL = synthCL.data();
    buses.synthCR = synthCR.data();
    buses.stringsBL = stringsBL.data();
    buses.stringsBR = stringsBR.data();

    nord::Sf2RenderParams params;
    params.hostSampleRate = kSampleRate;
    params.maxActiveVoices = 80;
    params.useHermiteInterpolation = true;

    pool.renderSplit(buses, params, kFrames);

    float peakPianoA = 0.0f;
    float peakStringsB = 0.0f;
    for (int i = 0; i < kFrames; ++i) {
        peakPianoA = std::max(peakPianoA, std::fabs(pianoAL[i]));
        peakStringsB = std::max(peakStringsB, std::fabs(stringsBL[i]));
    }

    if (peakPianoA <= 1e-4f || peakStringsB <= 1e-4f) {
        std::cerr << "Render produced silence: pianoA=" << peakPianoA
                  << " stringsB=" << peakStringsB << "\n";
        return 2;
    }

    pool.stopSection(nord::Sf2SectionKind::PianoA);
    pool.stopSection(nord::Sf2SectionKind::StringsB);
    pool.reclaimRetiredBanks();

    std::vector<float> hostL(kFrames, 0.0f), hostR(kFrames, 0.0f);
    host.organNoteOn(0, 60);
    host.setFxParam("delay", 0.5f);
    host.setFxParam("delayTime", 0.0f);
    host.setFxParam("reverb", 0.5f);
    host.setFxParam("reverbType", 0.0f, "hall");
    host.setFxParam("reverbSize", 0.7f);
    host.setFxParam("reverbTone", 0.6f);
    host.setFxParam("stringsCutoff", 0.4f, "", "", "A");
    host.setFxParam("master", 0.8f);
    host.renderStereo(hostL.data(), hostR.data(), kFrames, kSampleRate);
    float peakOrgan = 0.0f;
    for (int i = 0; i < kFrames; ++i) {
        peakOrgan = std::max(peakOrgan, std::fabs(hostL[i]));
    }
    if (peakOrgan <= 1e-4f) {
        std::cerr << "Organ render produced silence: " << peakOrgan << "\n";
        return 3;
    }

    // Verify delay & reverb tails ring after organ note stops
    host.organAllOff();
    float peakTail = 0.0f;
    for (int block = 0; block < 40; ++block) {
        host.renderStereo(hostL.data(), hostR.data(), kFrames, kSampleRate);
        if (block >= 15) {
            for (int i = 0; i < kFrames; ++i) peakTail = std::max(peakTail, std::fabs(hostL[i]));
        }
    }
    if (peakTail <= 1e-5f) {
        std::cerr << "MasterFxChain delay/reverb tail produced silence: " << peakTail << "\n";
        return 4;
    }
    host.reclaimRetiredBanks();

    // Verify encrypted embedded WebUI archive decrypts cleanly in RAM
    nord::EmbeddedWebUIAsset webAsset;
    if (nord::embeddedWebUIAssetCount() < 25) {
        std::cerr << "Too few embedded WebUI assets: " << nord::embeddedWebUIAssetCount() << "\n";
        return 5;
    }
    if (!nord::lookupEmbeddedWebUI("https://workestra.local/index.html", webAsset) ||
        webAsset.bytes.empty() ||
        std::string(webAsset.bytes.begin(), webAsset.bytes.end()).find("WorkestraPiano") == std::string::npos) {
        std::cerr << "Embedded index.html failed to decrypt\n";
        return 6;
    }
    if (!nord::lookupEmbeddedWebUI("/js/app.js?v=32", webAsset) || webAsset.bytes.size() < 1000) {
        std::cerr << "Embedded /js/app.js?v=32 failed to decrypt\n";
        return 7;
    }
    const char* themeFiles[] = {
        "/assets/aistudio/white_linen.jpg",
        "/assets/aistudio/image_d10c8c61.png",
        "/assets/aistudio/image_afb2f480.png",
        "/assets/aistudio/image_e8296e15.png",
        "/assets/aistudio/image_f6e84f60.png",
        "/assets/aistudio/image_f6c7746a.png",
    };
    for (const char* tf : themeFiles) {
        if (!nord::lookupEmbeddedWebUI(tf, webAsset) || webAsset.bytes.size() < 1000) {
            std::cerr << "Embedded theme missing: " << tf << "\n";
            return 8;
        }
    }
    if (nord::lookupEmbeddedWebUI("/assets/aistudio/Sf2Engine_e25ca661.cpp", webAsset)) {
        std::cerr << "Stray source file must not be embedded\n";
        return 9;
    }

    std::cout << "WorkestraAudioCheck OK (pianoA=" << peakPianoA
              << ", stringsB=" << peakStringsB
              << ", organ=" << peakOrgan
              << ", fxTail=" << peakTail
              << ", webui=" << nord::embeddedWebUIAssetCount() << ")\n";
    return 0;
}
