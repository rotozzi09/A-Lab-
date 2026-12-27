#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#else
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nord {

struct NordBackupEntry {
    std::string name;
    std::string path;
    uint64_t size = 0;
    std::string kind;        // "piano", "sample", "audio"
    std::string archivePath; // path inside ZIP archive
};

struct NordBackupExtractResult {
    bool ok = false;
    std::string error;
    std::string backupName;
    std::vector<NordBackupEntry> entries;
    int programCount = 0;
    int skippedCount = 0;
};

namespace detail {

inline uint16_t readU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t readU64LE(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

inline std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline std::string pathExtensionLower(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return {};
    }
    return toLowerCopy(path.substr(dot + 1));
}

inline std::string pathBaseName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

inline std::string sanitizeFileName(const std::string& rawName) {
    std::string base = pathBaseName(rawName);
    std::string clean;
    clean.reserve(base.size());
    for (unsigned char ch : base) {
        if (ch < 32 || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            clean.push_back('_');
        } else {
            clean.push_back(static_cast<char>(ch));
        }
    }
    while (!clean.empty() && (clean.front() == '.' || clean.front() == ' ')) {
        clean.erase(clean.begin());
    }
    if (clean.empty()) clean = "sound.bin";
    return clean;
}

inline std::string sanitizeSubdirStem(const std::string& path) {
    std::string base = pathBaseName(path);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    std::string clean;
    for (unsigned char ch : base) {
        if (std::isalnum(ch) || ch == '-' || ch == '_') clean.push_back(static_cast<char>(ch));
        else if (ch == ' ') clean.push_back('_');
    }
    if (clean.empty()) clean = "NordBackup";
    if (clean.size() > 40) clean.resize(40);
    return clean;
}

inline uint64_t fnv1a64(const std::string& s, uint64_t seed = 14695981039346656037ULL) {
    uint64_t h = seed;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

#ifdef _WIN32
inline std::wstring utf8ToWidePath(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (needed <= 0) return std::wstring(s.begin(), s.end());
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], needed);
    return out;
}
#endif

inline bool ensureDirRecursive(const std::string& dir) {
    if (dir.empty()) return false;
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWidePath(dir)), ec);
    return !ec || std::filesystem::exists(std::filesystem::path(utf8ToWidePath(dir)), ec);
#else
    std::string cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        const char c = dir[i];
        cur.push_back(c);
        if (c == '/' || i + 1 == dir.size()) {
            if (cur == "/") continue;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                struct stat st {};
                if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
        }
    }
    return true;
#endif
}

inline bool fileExistsWithSize(const std::string& path, uint64_t expectedSize) {
#ifdef _WIN32
    std::error_code ec;
    auto p = std::filesystem::path(utf8ToWidePath(path));
    if (!std::filesystem::is_regular_file(p, ec)) return false;
    auto sz = std::filesystem::file_size(p, ec);
    return !ec && sz == expectedSize;
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    return static_cast<uint64_t>(st.st_size) == expectedSize;
#endif
}

inline void removeFileQuiet(const std::string& path) {
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWidePath(path)), ec);
#else
    ::unlink(path.c_str());
#endif
}

inline bool renameReplaceFile(const std::string& tmpPath, const std::string& finalPath) {
#ifdef _WIN32
    return MoveFileExW(utf8ToWidePath(tmpPath).c_str(),
                       utf8ToWidePath(finalPath).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return ::rename(tmpPath.c_str(), finalPath.c_str()) == 0;
#endif
}

inline std::ifstream openInputBinary(const std::string& path) {
#ifdef _WIN32
    return std::ifstream(std::filesystem::path(utf8ToWidePath(path)), std::ios::binary | std::ios::ate);
#else
    return std::ifstream(path, std::ios::binary | std::ios::ate);
#endif
}

inline std::ofstream openOutputBinary(const std::string& path) {
#ifdef _WIN32
    return std::ofstream(std::filesystem::path(utf8ToWidePath(path)), std::ios::binary | std::ios::trunc);
#else
    return std::ofstream(path, std::ios::binary | std::ios::trunc);
#endif
}

inline uint32_t updateCrc32(uint32_t crc, const uint8_t* data, size_t len) {
    static const std::array<uint32_t, 256> kTable = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c = kTable[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

class ZipStreamBitReader {
public:
    ZipStreamBitReader(std::ifstream& ifs, uint64_t compBytesRemaining)
        : ifs_(ifs), compRemaining_(compBytesRemaining) {
        buf_.resize(65536);
    }

    int readBit() {
        if (bitCount_ == 0) {
            if (!refillByte()) return -1;
        }
        const int b = static_cast<int>(bitBuf_ & 1ULL);
        bitBuf_ >>= 1;
        bitCount_ -= 1;
        return b;
    }

    int32_t readBits(int n) {
        if (n == 0) return 0;
        while (bitCount_ < n) {
            if (!refillByte()) return -1;
        }
        const uint64_t mask = (1ULL << n) - 1ULL;
        const int32_t val = static_cast<int32_t>(bitBuf_ & mask);
        bitBuf_ >>= n;
        bitCount_ -= n;
        return val;
    }

    void alignToByte() {
        const int drop = bitCount_ & 7;
        bitBuf_ >>= drop;
        bitCount_ -= drop;
    }

    bool readExactBytes(uint8_t* dst, size_t n) {
        alignToByte();
        size_t pos = 0;
        while (pos < n && bitCount_ >= 8) {
            dst[pos++] = static_cast<uint8_t>(bitBuf_ & 0xFFu);
            bitBuf_ >>= 8;
            bitCount_ -= 8;
        }
        while (pos < n) {
            if (bufPos_ >= bufLen_) {
                if (!fillBuffer()) return false;
            }
            const size_t avail = bufLen_ - bufPos_;
            const size_t take = std::min(n - pos, avail);
            std::memcpy(dst + pos, buf_.data() + bufPos_, take);
            bufPos_ += take;
            pos += take;
        }
        return true;
    }

private:
    bool fillBuffer() {
        if (compRemaining_ == 0) return false;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf_.size(), compRemaining_));
        ifs_.read(reinterpret_cast<char*>(buf_.data()), static_cast<std::streamsize>(want));
        const std::streamsize got = ifs_.gcount();
        if (got <= 0) {
            compRemaining_ = 0;
            return false;
        }
        bufPos_ = 0;
        bufLen_ = static_cast<size_t>(got);
        compRemaining_ -= static_cast<uint64_t>(got);
        return true;
    }

    bool refillByte() {
        if (bufPos_ >= bufLen_) {
            if (!fillBuffer()) return false;
        }
        bitBuf_ |= static_cast<uint64_t>(buf_[bufPos_++]) << bitCount_;
        bitCount_ += 8;
        return true;
    }

    std::ifstream& ifs_;
    uint64_t compRemaining_ = 0;
    std::vector<uint8_t> buf_;
    size_t bufPos_ = 0;
    size_t bufLen_ = 0;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;
};

struct HuffmanTable {
    static constexpr int kMaxBits = 15;
    std::array<uint16_t, kMaxBits + 1> counts{};
    std::vector<uint16_t> symbols;

    bool build(const uint8_t* lengths, int numSyms) {
        counts.fill(0);
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            if (lengths[i] > 0) counts[lengths[i]]++;
        }

        // Reject over-subscribed code trees; allow incomplete code trees (valid in RFC 1951 e.g. 1-symbol dist)
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= static_cast<int>(counts[len]);
            if (left < 0) return false;
        }

        std::array<uint16_t, kMaxBits + 1> offs{};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = static_cast<uint16_t>(offs[len] + counts[len]);
        }

        symbols.assign(static_cast<size_t>(offs[kMaxBits] + counts[kMaxBits]), 0u);
        for (int sym = 0; sym < numSyms; ++sym) {
            const uint8_t l = lengths[sym];
            if (l != 0) {
                symbols[offs[l]++] = static_cast<uint16_t>(sym);
            }
        }
        return true;
    }

    int decode(ZipStreamBitReader& br) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            const int bit = br.readBit();
            if (bit < 0) return -1;
            code |= bit;
            const int cnt = static_cast<int>(counts[len]);
            if (code - cnt < first) {
                const int pos = index + (code - first);
                if (pos < 0 || static_cast<size_t>(pos) >= symbols.size()) return -1;
                return static_cast<int>(symbols[static_cast<size_t>(pos)]);
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

inline bool inflateDeflateStreamToFile(std::ifstream& ifs,
                                       uint64_t compSize,
                                       std::ofstream& ofs,
                                       uint64_t& outWritten,
                                       uint32_t& outCrc32,
                                       std::string& outError) {
    static constexpr uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static constexpr uint8_t kClOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    ZipStreamBitReader br(ifs, compSize);
    std::vector<uint8_t> window(32768u, 0u);
    size_t winPos = 0;

    std::vector<uint8_t> outBuf;
    outBuf.reserve(65536u);
    uint64_t totalOut = 0;
    uint32_t crc = 0;

    auto flushOut = [&]() -> bool {
        if (outBuf.empty()) return true;
        crc = updateCrc32(crc, outBuf.data(), outBuf.size());
        ofs.write(reinterpret_cast<const char*>(outBuf.data()), static_cast<std::streamsize>(outBuf.size()));
        if (!ofs.good()) {
            outError = "Erro ao gravar arquivo extraido em disco.";
            return false;
        }
        outBuf.clear();
        return true;
    };

    auto emitByte = [&](uint8_t b) -> bool {
        window[winPos] = b;
        winPos = (winPos + 1u) & 32767u;
        outBuf.push_back(b);
        totalOut++;
        if (outBuf.size() >= 32768u) {
            return flushOut();
        }
        return true;
    };

    HuffmanTable fixedLitLen;
    HuffmanTable fixedDist;
    bool fixedBuilt = false;

    auto ensureFixedTables = [&]() {
        if (fixedBuilt) return;
        std::array<uint8_t, 288> ll{};
        for (int i = 0; i <= 143; ++i) ll[i] = 8;
        for (int i = 144; i <= 255; ++i) ll[i] = 9;
        for (int i = 256; i <= 279; ++i) ll[i] = 7;
        for (int i = 280; i <= 287; ++i) ll[i] = 8;
        fixedLitLen.build(ll.data(), 288);

        std::array<uint8_t, 32> dl{};
        dl.fill(5);
        fixedDist.build(dl.data(), 32);
        fixedBuilt = true;
    };

    int bfinal = 0;
    do {
        bfinal = br.readBit();
        const int btype = br.readBits(2);
        if (bfinal < 0 || btype < 0) {
            outError = "Fluxo DEFLATE truncado.";
            return false;
        }

        if (btype == 0) {
            uint8_t hdr[4]{};
            if (!br.readExactBytes(hdr, 4)) {
                outError = "Bloco armazenado DEFLATE invalido.";
                return false;
            }
            const uint16_t len = readU16LE(hdr);
            const uint16_t nlen = readU16LE(hdr + 2);
            if (static_cast<uint16_t>(len ^ 0xFFFFu) != nlen) {
                outError = "Checksum LEN/NLEN invalido no bloco DEFLATE.";
                return false;
            }
            if (len > 0) {
                std::vector<uint8_t> raw(len);
                if (!br.readExactBytes(raw.data(), len)) {
                    outError = "Dados insuficientes no bloco armazenado.";
                    return false;
                }
                for (uint8_t b : raw) {
                    if (!emitByte(b)) return false;
                }
            }
        } else if (btype == 1 || btype == 2) {
            HuffmanTable dynLitLen;
            HuffmanTable dynDist;
            const HuffmanTable* litTbl = nullptr;
            const HuffmanTable* distTbl = nullptr;

            if (btype == 1) {
                ensureFixedTables();
                litTbl = &fixedLitLen;
                distTbl = &fixedDist;
            } else {
                const int32_t hlitRaw = br.readBits(5);
                const int32_t hdistRaw = br.readBits(5);
                const int32_t hclenRaw = br.readBits(4);
                if (hlitRaw < 0 || hdistRaw < 0 || hclenRaw < 0) {
                    outError = "Cabecalho Huffman dinamico truncado.";
                    return false;
                }
                const int hlit = hlitRaw + 257;
                const int hdist = hdistRaw + 1;
                const int hclen = hclenRaw + 4;
                if (hlit > 286 || hdist > 30) {
                    outError = "Tabela Huffman dinamica fora do limite.";
                    return false;
                }

                std::array<uint8_t, 19> clLens{};
                for (int i = 0; i < hclen; ++i) {
                    const int32_t v = br.readBits(3);
                    if (v < 0) {
                        outError = "Comprimentos de codigo DEFLATE truncados.";
                        return false;
                    }
                    clLens[kClOrder[i]] = static_cast<uint8_t>(v);
                }

                HuffmanTable clTable;
                if (!clTable.build(clLens.data(), 19)) {
                    outError = "Tabela Huffman de comprimentos invalida.";
                    return false;
                }

                std::vector<uint8_t> lengths(static_cast<size_t>(hlit + hdist), 0u);
                int idx = 0;
                while (idx < hlit + hdist) {
                    const int sym = clTable.decode(br);
                    if (sym < 0) {
                        outError = "Simbolo invalido nos comprimentos Huffman.";
                        return false;
                    }
                    if (sym < 16) {
                        lengths[static_cast<size_t>(idx++)] = static_cast<uint8_t>(sym);
                    } else {
                        int rep = 0;
                        uint8_t val = 0;
                        if (sym == 16) {
                            if (idx == 0) {
                                outError = "Repeticao Huffman sem simbolo anterior.";
                                return false;
                            }
                            const int32_t ex = br.readBits(2);
                            if (ex < 0) return false;
                            rep = 3 + ex;
                            val = lengths[static_cast<size_t>(idx - 1)];
                        } else if (sym == 17) {
                            const int32_t ex = br.readBits(3);
                            if (ex < 0) return false;
                            rep = 3 + ex;
                        } else {
                            const int32_t ex = br.readBits(7);
                            if (ex < 0) return false;
                            rep = 11 + ex;
                        }
                        if (idx + rep > hlit + hdist) {
                            outError = "Estouro de tabela de comprimentos Huffman.";
                            return false;
                        }
                        while (rep-- > 0) {
                            lengths[static_cast<size_t>(idx++)] = val;
                        }
                    }
                }

                if (lengths[256] == 0) {
                    outError = "Simbolo fim-de-bloco (256) ausente.";
                    return false;
                }
                if (!dynLitLen.build(lengths.data(), hlit) ||
                    !dynDist.build(lengths.data() + hlit, hdist)) {
                    outError = "Arvore Huffman dinamica invalida.";
                    return false;
                }
                litTbl = &dynLitLen;
                distTbl = &dynDist;
            }

            while (true) {
                const int sym = litTbl->decode(br);
                if (sym < 0) {
                    outError = "Fluxo Huffman corrompido.";
                    return false;
                }
                if (sym < 256) {
                    if (!emitByte(static_cast<uint8_t>(sym))) return false;
                } else if (sym == 256) {
                    break;
                } else {
                    const int lenIdx = sym - 257;
                    if (lenIdx < 0 || lenIdx >= 29) {
                        outError = "Codigo de comprimento LZ77 invalido.";
                        return false;
                    }
                    const int32_t lenEx = br.readBits(kLenExtra[lenIdx]);
                    if (lenEx < 0) {
                        outError = "Bits extras de comprimento truncados.";
                        return false;
                    }
                    const int matchLen = static_cast<int>(kLenBase[lenIdx]) + lenEx;

                    const int distSym = distTbl->decode(br);
                    if (distSym < 0 || distSym >= 30) {
                        outError = "Codigo de distancia LZ77 invalido.";
                        return false;
                    }
                    const int32_t distEx = br.readBits(kDistExtra[distSym]);
                    if (distEx < 0) {
                        outError = "Bits extras de distancia truncados.";
                        return false;
                    }
                    const uint32_t dist = static_cast<uint32_t>(kDistBase[distSym]) + static_cast<uint32_t>(distEx);
                    if (dist == 0 || dist > 32768u || static_cast<uint64_t>(dist) > totalOut) {
                        outError = "Distancia LZ77 fora da janela.";
                        return false;
                    }
                    for (int k = 0; k < matchLen; ++k) {
                        const uint8_t b = window[(winPos - dist) & 32767u];
                        if (!emitByte(b)) return false;
                    }
                }
            }
        } else {
            outError = "Tipo de bloco DEFLATE reservado (3) nao suportado.";
            return false;
        }
    } while (!bfinal);

    if (!flushOut()) return false;
    outWritten = totalOut;
    outCrc32 = crc;
    return true;
}

inline bool copyStoredStreamToFile(std::ifstream& ifs,
                                   uint64_t sizeBytes,
                                   std::ofstream& ofs,
                                   uint64_t& outWritten,
                                   uint32_t& outCrc32,
                                   std::string& outError) {
    std::vector<uint8_t> buf(65536u);
    uint64_t remaining = sizeBytes;
    uint64_t written = 0;
    uint32_t crc = 0;
    while (remaining > 0) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(want));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) {
            outError = "Arquivo ZIP truncado ao ler entrada armazenada.";
            return false;
        }
        crc = updateCrc32(crc, buf.data(), static_cast<size_t>(got));
        ofs.write(reinterpret_cast<const char*>(buf.data()), got);
        if (!ofs.good()) {
            outError = "Erro de escrita em disco ao extrair backup Nord.";
            return false;
        }
        written += static_cast<uint64_t>(got);
        remaining -= static_cast<uint64_t>(got);
    }
    outWritten = written;
    outCrc32 = crc;
    return true;
}

inline std::string classifyBackupEntryKind(const std::string& ext) {
    if (ext == "npno") return "piano";
    if (ext == "nsmp" || ext == "nsmp3" || ext == "nsmp4") return "sample";
    if (ext == "sf2" || ext == "sf3" || ext == "sfz" || ext == "svz" ||
        ext == "wav" || ext == "aif" || ext == "aiff" || ext == "flac" ||
        ext == "ogg" || ext == "mp3") {
        return "audio";
    }
    return {};
}

inline bool isNordProgramExtension(const std::string& ext) {
    return ext == "ns4p" || ext == "ns4l" || ext == "ns4s" ||
           ext == "ns3p" || ext == "ns3f" || ext == "ns3l" ||
           ext == "ns2p" || ext == "ns2l" || ext == "ns2s" ||
           ext == "ne6p" || ext == "ne5p" || ext == "nl4p";
}

} // namespace detail

inline NordBackupExtractResult extractNordBackup(const std::string& backupPath,
                                                 const std::string& cacheRootDir) {
    NordBackupExtractResult res;
    res.backupName = detail::pathBaseName(backupPath);

    std::ifstream ifs = detail::openInputBinary(backupPath);
    if (!ifs.is_open()) {
        res.error = "Nao foi possivel abrir o arquivo de backup: " + backupPath;
        return res;
    }

    const std::streamoff endOff = ifs.tellg();
    if (endOff < 22) {
        res.error = "Arquivo muito pequeno para ser um backup Nord (.ns4b/.zip).";
        return res;
    }
    const uint64_t fileSize = static_cast<uint64_t>(endOff);

    // Locate End of Central Directory (PK\x05\x06) in the tail of the archive
    const uint64_t tailSize = std::min<uint64_t>(fileSize, 65536ULL + 22ULL);
    const uint64_t tailOffset = fileSize - tailSize;
    std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
    ifs.seekg(static_cast<std::streamoff>(tailOffset), std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tailSize))) {
        res.error = "Falha ao ler indice do backup.";
        return res;
    }

    size_t eocdInTail = std::string::npos;
    for (size_t i = tail.size() - 22; ; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            const uint16_t commentLen = detail::readU16LE(tail.data() + i + 20);
            if (i + 22 + commentLen == tail.size()) {
                eocdInTail = i;
                break;
            }
        }
        if (i == 0) break;
    }

    if (eocdInTail == std::string::npos) {
        res.error = "Arquivo nao reconhecido como backup Nord ZIP valido (.ns4b).";
        return res;
    }

    const uint8_t* eocd = tail.data() + eocdInTail;
    uint64_t totalEntries = detail::readU16LE(eocd + 10);
    uint64_t cdSize = detail::readU32LE(eocd + 12);
    uint64_t cdOffset = detail::readU32LE(eocd + 16);

    // ZIP64 check (EOCD64 locator is 20 bytes immediately before EOCD)
    const uint64_t eocdAbs = tailOffset + eocdInTail;
    if (eocdAbs >= 20) {
        uint8_t loc[20]{};
        ifs.seekg(static_cast<std::streamoff>(eocdAbs - 20), std::ios::beg);
        if (ifs.read(reinterpret_cast<char*>(loc), 20) &&
            loc[0] == 0x50 && loc[1] == 0x4B && loc[2] == 0x06 && loc[3] == 0x07) {
            const uint64_t zip64EocdOff = detail::readU64LE(loc + 8);
            if (zip64EocdOff + 56 <= fileSize) {
                uint8_t z64[56]{};
                ifs.seekg(static_cast<std::streamoff>(zip64EocdOff), std::ios::beg);
                if (ifs.read(reinterpret_cast<char*>(z64), 56) &&
                    z64[0] == 0x50 && z64[1] == 0x4B && z64[2] == 0x06 && z64[3] == 0x06) {
                    totalEntries = detail::readU64LE(z64 + 32);
                    cdSize = detail::readU64LE(z64 + 40);
                    cdOffset = detail::readU64LE(z64 + 48);
                }
            }
        }
    }

    if (cdOffset + cdSize > fileSize || cdSize > 64ULL * 1024ULL * 1024ULL) {
        res.error = "Diretorio central ZIP invalido ou corrompido.";
        return res;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (cdSize > 0) {
        ifs.seekg(static_cast<std::streamoff>(cdOffset), std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cdSize))) {
            res.error = "Falha ao ler diretorio central do backup.";
            return res;
        }
    }

    // Build stable per-backup cache folder: <cacheRootDir>/<stem>_<hash>
    std::ostringstream hashSs;
    hashSs << detail::sanitizeSubdirStem(backupPath) << "_"
           << std::hex << std::setw(12) << std::setfill('0')
           << (detail::fnv1a64(backupPath + ":" + std::to_string(fileSize)) & 0xFFFFFFFFFFFFULL);
    const std::string outDir = (!cacheRootDir.empty() && (cacheRootDir.back() == '/' || cacheRootDir.back() == '\\'))
        ? (cacheRootDir + hashSs.str())
        : (cacheRootDir + "/" + hashSs.str());

    if (!detail::ensureDirRecursive(outDir)) {
        res.error = "Nao foi possivel criar pasta de cache para extrair backup.";
        return res;
    }

    struct ZipTarget {
        std::string archivePath;
        std::string safeName;
        std::string kind;
        uint16_t flags = 0;
        uint16_t method = 0;
        uint32_t crc32 = 0;
        uint64_t compSize = 0;
        uint64_t uncompSize = 0;
        uint64_t localHeaderOffset = 0;
    };

    std::vector<ZipTarget> targets;
    std::set<std::string> usedLowerNames;

    size_t pos = 0;
    uint64_t parsed = 0;
    while (pos + 46 <= cd.size() && parsed < totalEntries + 1024ULL) {
        if (cd[pos] != 0x50 || cd[pos + 1] != 0x4B || cd[pos + 2] != 0x01 || cd[pos + 3] != 0x02) {
            break;
        }
        parsed++;
        const uint16_t flags = detail::readU16LE(cd.data() + pos + 8);
        const uint16_t method = detail::readU16LE(cd.data() + pos + 10);
        const uint32_t crc32 = detail::readU32LE(cd.data() + pos + 16);
        uint64_t compSize = detail::readU32LE(cd.data() + pos + 20);
        uint64_t uncompSize = detail::readU32LE(cd.data() + pos + 24);
        const uint16_t nameLen = detail::readU16LE(cd.data() + pos + 28);
        const uint16_t extraLen = detail::readU16LE(cd.data() + pos + 30);
        const uint16_t commentLen = detail::readU16LE(cd.data() + pos + 32);
        uint64_t localOff = detail::readU32LE(cd.data() + pos + 42);

        const size_t nextPos = pos + 46 + nameLen + extraLen + commentLen;
        if (nextPos > cd.size()) break;

        std::string archivePath(reinterpret_cast<const char*>(cd.data() + pos + 46), nameLen);
        for (char& c : archivePath) {
            if (c == '\\') c = '/';
        }

        // Parse ZIP64 extra field (tag 0x0001) if needed
        const uint8_t* extra = cd.data() + pos + 46 + nameLen;
        size_t ep = 0;
        while (ep + 4 <= extraLen) {
            const uint16_t tag = detail::readU16LE(extra + ep);
            const uint16_t sz = detail::readU16LE(extra + ep + 2);
            if (ep + 4 + sz > extraLen) break;
            if (tag == 0x0001) {
                size_t zp = ep + 4;
                const size_t zEnd = ep + 4 + sz;
                if (uncompSize == 0xFFFFFFFFULL && zp + 8 <= zEnd) {
                    uncompSize = detail::readU64LE(extra + zp);
                    zp += 8;
                }
                if (compSize == 0xFFFFFFFFULL && zp + 8 <= zEnd) {
                    compSize = detail::readU64LE(extra + zp);
                    zp += 8;
                }
                if (localOff == 0xFFFFFFFFULL && zp + 8 <= zEnd) {
                    localOff = detail::readU64LE(extra + zp);
                }
                break;
            }
            ep += 4 + sz;
        }

        pos = nextPos;

        if (archivePath.empty() || archivePath.back() == '/') {
            continue;
        }
        const std::string ext = detail::pathExtensionLower(archivePath);
        const std::string kind = detail::classifyBackupEntryKind(ext);
        if (kind.empty()) {
            if (detail::isNordProgramExtension(ext)) res.programCount++;
            else res.skippedCount++;
            continue;
        }
        if ((flags & 1u) != 0 || (method != 0 && method != 8)) {
            res.skippedCount++;
            continue;
        }

        std::string safeName = detail::sanitizeFileName(archivePath);
        std::string lowerSafe = detail::toLowerCopy(safeName);
        if (usedLowerNames.count(lowerSafe)) {
            const size_t dot = safeName.find_last_of('.');
            const std::string stem = (dot == std::string::npos) ? safeName : safeName.substr(0, dot);
            const std::string dotExt = (dot == std::string::npos) ? "" : safeName.substr(dot);
            int suffix = 2;
            do {
                safeName = stem + "_" + std::to_string(suffix++) + dotExt;
                lowerSafe = detail::toLowerCopy(safeName);
            } while (usedLowerNames.count(lowerSafe));
        }
        usedLowerNames.insert(lowerSafe);

        ZipTarget tgt;
        tgt.archivePath = std::move(archivePath);
        tgt.safeName = std::move(safeName);
        tgt.kind = kind;
        tgt.flags = flags;
        tgt.method = method;
        tgt.crc32 = crc32;
        tgt.compSize = compSize;
        tgt.uncompSize = uncompSize;
        tgt.localHeaderOffset = localOff;
        targets.push_back(std::move(tgt));
    }

    for (const auto& t : targets) {
        const std::string destPath = outDir + "/" + t.safeName;

        // Reuse cached extraction if already present with exact size
        if (t.uncompSize > 0 && detail::fileExistsWithSize(destPath, t.uncompSize)) {
            NordBackupEntry entry;
            entry.name = t.safeName;
            entry.path = destPath;
            entry.size = t.uncompSize;
            entry.kind = t.kind;
            entry.archivePath = t.archivePath;
            res.entries.push_back(std::move(entry));
            continue;
        }

        if (t.localHeaderOffset + 30 > fileSize) {
            res.skippedCount++;
            continue;
        }

        uint8_t lfh[30]{};
        ifs.seekg(static_cast<std::streamoff>(t.localHeaderOffset), std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(lfh), 30) ||
            lfh[0] != 0x50 || lfh[1] != 0x4B || lfh[2] != 0x03 || lfh[3] != 0x04) {
            res.skippedCount++;
            continue;
        }
        const uint16_t lNameLen = detail::readU16LE(lfh + 26);
        const uint16_t lExtraLen = detail::readU16LE(lfh + 28);
        const uint64_t dataOffset = t.localHeaderOffset + 30ULL + lNameLen + lExtraLen;
        if (dataOffset + t.compSize > fileSize) {
            res.skippedCount++;
            continue;
        }

        const std::string tmpPath = destPath + ".part";
        std::ofstream ofs = detail::openOutputBinary(tmpPath);
        if (!ofs.is_open()) {
            res.skippedCount++;
            continue;
        }

        ifs.seekg(static_cast<std::streamoff>(dataOffset), std::ios::beg);
        uint64_t written = 0;
        uint32_t crc = 0;
        std::string entryErr;
        bool okEntry = false;
        if (t.method == 0) {
            okEntry = detail::copyStoredStreamToFile(ifs, t.compSize, ofs, written, crc, entryErr);
        } else if (t.method == 8) {
            okEntry = detail::inflateDeflateStreamToFile(ifs, t.compSize, ofs, written, crc, entryErr);
        }
        ofs.close();

        if (!okEntry ||
            (t.uncompSize > 0 && written != t.uncompSize) ||
            (t.crc32 != 0 && crc != t.crc32)) {
            detail::removeFileQuiet(tmpPath);
            res.skippedCount++;
            continue;
        }

        if (!detail::renameReplaceFile(tmpPath, destPath)) {
            detail::removeFileQuiet(tmpPath);
            res.skippedCount++;
            continue;
        }

        NordBackupEntry entry;
        entry.name = t.safeName;
        entry.path = destPath;
        entry.size = written;
        entry.kind = t.kind;
        entry.archivePath = t.archivePath;
        res.entries.push_back(std::move(entry));
    }

    res.ok = true;
    return res;
}

} // namespace nord
