#include "CrossPlatformHost.h"
#include "EmbeddedWebUI.h"
#include "SvzDecoder.h"
#include "NordBackupExtractor.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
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
    // Verify MOD1 per-section link, Chorus, Comp, EQ, Delay, Reverb
    host.setFxParam("mod1Type", 0.0f, "tremolo");
    host.setFxParam("mod1Rate", 0.8f);
    host.setFxParam("mod1Amount", 0.9f);
    host.setFxParam("modSend", 0.8f, "", "organ", "A");
    host.setFxParam("modSend", 0.7f, "", "synth:B", "B");
    host.setFxParam("modSend", 0.7f, "", "strings:A", "A");
    host.setFxParam("chorus", 0.4f);
    host.setFxParam("comp", 0.6f);
    host.setFxParam("bass", 0.75f);
    host.setFxParam("mid", 0.4f);
    host.setFxParam("treble", 0.7f);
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
        if (!std::isfinite(hostL[i]) || !std::isfinite(hostR[i])) {
            std::cerr << "Non-finite FX output sample\n";
            return 3;
        }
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

    // Verify native C++ SvzDecoder parses a valid minimal SVZa container and renders audio
    {
        auto putU16 = [](std::vector<uint8_t>& buf, size_t off, uint16_t v) {
            buf[off] = static_cast<uint8_t>(v & 0xffu);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
        };
        auto putU32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t v) {
            buf[off] = static_cast<uint8_t>(v & 0xffu);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
            buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
            buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
        };
        constexpr size_t kUspOff = 0x60u;
        constexpr size_t kUspSize = 16u + 64u;
        constexpr size_t kMspOff = kUspOff + kUspSize;
        constexpr size_t kMspStride = 16u + 8u * 128u;
        constexpr size_t kMspSize = 16u + kMspStride;
        constexpr size_t kPatOff = kMspOff + kMspSize;
        constexpr size_t kPatStride = 1632u;
        constexpr size_t kPatSize = 16u + kPatStride;
        constexpr size_t kUsdOff = kPatOff + kPatSize;
        constexpr uint32_t kSvzFrames = 256u;
        constexpr size_t kSmpdRel = 32u;
        constexpr size_t kUsdSize = kSmpdRel + 96u + kSvzFrames * 2u;
        std::vector<uint8_t> svz(kUsdOff + kUsdSize, 0u);
        std::memcpy(svz.data(), "SVZa", 4);
        std::memcpy(svz.data() + 0x10, "USPaZCOR", 8); putU32(svz, 0x18, kUspOff); putU32(svz, 0x1c, kUspSize);
        std::memcpy(svz.data() + 0x20, "MSPaZCOR", 8); putU32(svz, 0x28, kMspOff); putU32(svz, 0x2c, kMspSize);
        std::memcpy(svz.data() + 0x30, "PATaZCOR", 8); putU32(svz, 0x38, kPatOff); putU32(svz, 0x3c, kPatSize);
        std::memcpy(svz.data() + 0x40, "USDaZCOR", 8); putU32(svz, 0x48, kUsdOff); putU32(svz, 0x4c, kUsdSize);
        // USPa: 1 mono sample at root 60
        putU32(svz, kUspOff, 1u); putU32(svz, kUspOff + 4u, 64u); putU32(svz, kUspOff + 8u, 16u);
        std::memcpy(svz.data() + kUspOff + 16u, "TestSmp", 7);
        svz[kUspOff + 16u + 20u] = 1u; // one-shot
        svz[kUspOff + 16u + 25u] = 60u;
        putU32(svz, kUspOff + 16u + 36u, kSvzFrames);
        // MSPa: map all keys 0..127 -> sample 1
        putU32(svz, kMspOff, 1u); putU32(svz, kMspOff + 4u, kMspStride); putU32(svz, kMspOff + 8u, 16u);
        for (int k = 0; k < 128; ++k) putU16(svz, kMspOff + 16u + 16u + k * 8u, 1u);
        // PATa: 1 playable tone using group 8, waveL=1
        putU32(svz, kPatOff, 1u); putU32(svz, kPatOff + 4u, kPatStride); putU32(svz, kPatOff + 8u, 16u);
        const size_t tb = kPatOff + 16u;
        std::memcpy(svz.data() + tb, "FantomTest", 10);
        putU32(svz, tb + 0x98u, 1u);
        svz[tb + 0x9cu] = 0u; svz[tb + 0x9du] = 127u;
        svz[tb + 0xa0u] = 0u; svz[tb + 0xa1u] = 127u;
        putU16(svz, tb + 0xe0u, 8u);
        putU16(svz, tb + 0xe2u, 1u);
        // USDa + SMPd
        putU32(svz, kUsdOff, 1u); putU32(svz, kUsdOff + 8u, 16u);
        putU32(svz, kUsdOff + 16u + 4u, kSmpdRel);
        const size_t smpd = kUsdOff + kSmpdRel;
        std::memcpy(svz.data() + smpd, "SMPd", 4);
        putU32(svz, smpd + 4u, kSvzFrames * 2u);
        putU32(svz, smpd + 8u, 1u); // mono
        putU32(svz, smpd + 12u, 48000u);
        for (uint32_t i = 0; i < kSvzFrames; ++i) {
            const int16_t s = static_cast<int16_t>(std::sin(2.0 * 3.14159265358979323846 * i / 32.0) * 20000.0);
            putU16(svz, smpd + 96u + i * 2u, static_cast<uint16_t>(s));
        }
        std::string svzErr;
        auto svzBank = nord::SvzDecoder::parseFromMemory("test.svz", svz.data(), svz.size(), &svzErr);
        if (!svzBank || svzBank->empty() || svzBank->getPresets().size() != 1) {
            std::cerr << "SvzDecoder failed: " << svzErr << "\n";
            return 10;
        }
        pool.triggerNote(nord::Sf2SectionKind::PianoA, svzBank, 0, 0, 60, 0.9f);
        std::fill(pianoAL.begin(), pianoAL.end(), 0.0f);
        std::fill(pianoAR.begin(), pianoAR.end(), 0.0f);
        pool.renderSplit(buses, params, kFrames);
        float peakSvz = 0.0f;
        for (int i = 0; i < kFrames; ++i) peakSvz = std::max(peakSvz, std::fabs(pianoAL[i]));
        pool.stopSection(nord::Sf2SectionKind::PianoA);
        pool.reclaimRetiredBanks();
        if (peakSvz <= 1e-4f) {
            std::cerr << "SvzDecoder audio produced silence: " << peakSvz << "\n";
            return 11;
        }
    }

    // Verify NordBackupExtractor handles .ns4b ZIP with STORE + DEFLATE entries and .ns4p programs
    {
        auto appendU16 = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xffu));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        };
        auto appendU32 = [](std::vector<uint8_t>& b, uint32_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xffu));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
            b.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
            b.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        };

        struct FakeZipItem {
            std::string name;
            uint16_t method;
            std::vector<uint8_t> comp;
            uint32_t uncompSize;
            uint32_t crc;
            uint32_t lfhOff;
        };

        const std::string pnoStr = "CBIN-FAKE-NPNO-DATA-1234567890";
        std::vector<uint8_t> pnoPlain(pnoStr.begin(), pnoStr.end());
        // Raw DEFLATE stored block (BFINAL=1, BTYPE=00) of "NSMP4-TEST-SAMPLE"
        const std::string smpStr = "NSMP4-TEST-SAMPLE";
        std::vector<uint8_t> smpPlain(smpStr.begin(), smpStr.end());
        std::vector<uint8_t> smpDeflate;
        smpDeflate.push_back(0x01u); // BFINAL=1, BTYPE=00
        const uint16_t slen = static_cast<uint16_t>(smpPlain.size());
        const uint16_t snlen = static_cast<uint16_t>(slen ^ 0xFFFFu);
        appendU16(smpDeflate, slen);
        appendU16(smpDeflate, snlen);
        smpDeflate.insert(smpDeflate.end(), smpPlain.begin(), smpPlain.end());

        // Compressed Fixed-Huffman raw deflate stream for "WORKESTRA-NSMP3"
        // Let's also verify STORE program file
        const std::string prgStr = "CBIN-NS4P-PROGRAM";
        std::vector<uint8_t> prgPlain(prgStr.begin(), prgStr.end());

        std::vector<FakeZipItem> items = {
            { "Piano/../../EvilPath/Grand.npno", 0, pnoPlain, static_cast<uint32_t>(pnoPlain.size()), nord::detail::updateCrc32(0, pnoPlain.data(), pnoPlain.size()), 0 },
            { "Sample/Strings.nsmp4", 8, smpDeflate, static_cast<uint32_t>(smpPlain.size()), nord::detail::updateCrc32(0, smpPlain.data(), smpPlain.size()), 0 },
            { "Program/Worship.ns4p", 0, prgPlain, static_cast<uint32_t>(prgPlain.size()), nord::detail::updateCrc32(0, prgPlain.data(), prgPlain.size()), 0 },
        };

        std::vector<uint8_t> zipBytes;
        for (auto& it : items) {
            it.lfhOff = static_cast<uint32_t>(zipBytes.size());
            zipBytes.insert(zipBytes.end(), {'P', 'K', 0x03, 0x04});
            appendU16(zipBytes, 20); appendU16(zipBytes, 0); appendU16(zipBytes, it.method);
            appendU16(zipBytes, 0); appendU16(zipBytes, 0);
            appendU32(zipBytes, it.crc);
            appendU32(zipBytes, static_cast<uint32_t>(it.comp.size()));
            appendU32(zipBytes, it.uncompSize);
            appendU16(zipBytes, static_cast<uint16_t>(it.name.size()));
            appendU16(zipBytes, 0);
            zipBytes.insert(zipBytes.end(), it.name.begin(), it.name.end());
            zipBytes.insert(zipBytes.end(), it.comp.begin(), it.comp.end());
        }
        const uint32_t cdOff = static_cast<uint32_t>(zipBytes.size());
        for (const auto& it : items) {
            zipBytes.insert(zipBytes.end(), {'P', 'K', 0x01, 0x02});
            appendU16(zipBytes, 20); appendU16(zipBytes, 20);
            appendU16(zipBytes, 0); appendU16(zipBytes, it.method);
            appendU16(zipBytes, 0); appendU16(zipBytes, 0);
            appendU32(zipBytes, it.crc);
            appendU32(zipBytes, static_cast<uint32_t>(it.comp.size()));
            appendU32(zipBytes, it.uncompSize);
            appendU16(zipBytes, static_cast<uint16_t>(it.name.size()));
            appendU16(zipBytes, 0); appendU16(zipBytes, 0);
            appendU16(zipBytes, 0); appendU16(zipBytes, 0);
            appendU32(zipBytes, 0);
            appendU32(zipBytes, it.lfhOff);
            zipBytes.insert(zipBytes.end(), it.name.begin(), it.name.end());
        }
        const uint32_t cdSize = static_cast<uint32_t>(zipBytes.size()) - cdOff;
        zipBytes.insert(zipBytes.end(), {'P', 'K', 0x05, 0x06});
        appendU16(zipBytes, 0); appendU16(zipBytes, 0);
        appendU16(zipBytes, static_cast<uint16_t>(items.size()));
        appendU16(zipBytes, static_cast<uint16_t>(items.size()));
        appendU32(zipBytes, cdSize);
        appendU32(zipBytes, cdOff);
        appendU16(zipBytes, 0);

#ifdef _WIN32
        const char* envTmp = std::getenv("TEMP");
        const std::string tmpDir = (envTmp && *envTmp) ? std::string(envTmp) : std::string(".");
        const std::string tmpBackup = tmpDir + "\\workestra_smoke_test.ns4b";
        const std::string tmpCache = tmpDir + "\\workestra_smoke_cache";
#else
        const std::string tmpBackup = "/tmp/workestra_smoke_test.ns4b";
        const std::string tmpCache = "/tmp/workestra_smoke_cache";
#endif
        {
            std::ofstream ofs = nord::detail::openOutputBinary(tmpBackup);
            ofs.write(reinterpret_cast<const char*>(zipBytes.data()), static_cast<std::streamsize>(zipBytes.size()));
        }
        const auto extRes = nord::extractNordBackup(tmpBackup, tmpCache);
        nord::detail::removeFileQuiet(tmpBackup);
        if (!extRes.ok || extRes.entries.size() != 2 || extRes.programCount != 1) {
            std::cerr << "NordBackupExtractor count mismatch: ok=" << extRes.ok
                      << " entries=" << extRes.entries.size()
                      << " prog=" << extRes.programCount
                      << " err=" << extRes.error << "\n";
            return 12;
        }
        if (extRes.entries[0].name != "Grand.npno" || extRes.entries[0].kind != "piano" ||
            extRes.entries[1].name != "Strings.nsmp4" || extRes.entries[1].kind != "sample") {
            std::cerr << "NordBackupExtractor entry metadata mismatch\n";
            return 13;
        }
        for (const auto& e : extRes.entries) {
            std::ifstream checkIfs = nord::detail::openInputBinary(e.path);
            checkIfs.seekg(0, std::ios::beg);
            std::string got((std::istreambuf_iterator<char>(checkIfs)), std::istreambuf_iterator<char>());
            checkIfs.close();
            nord::detail::removeFileQuiet(e.path);
            const std::string expected = (e.kind == "piano") ? pnoStr : smpStr;
            if (got != expected) {
                std::cerr << "NordBackupExtractor payload mismatch for " << e.name << "\n";
                return 14;
            }
        }
    }

    std::cout << "WorkestraAudioCheck OK (pianoA=" << peakPianoA
              << ", stringsB=" << peakStringsB
              << ", organ=" << peakOrgan
              << ", fxTail=" << peakTail
              << ", webui=" << nord::embeddedWebUIAssetCount()
              << ", svz=ok, ns4b=ok)\n";
    return 0;
}
