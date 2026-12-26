#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nord {

struct EmbeddedWebUIAsset {
    std::string mimeType;
    std::vector<uint8_t> bytes;
};

// Looks up a URL path (e.g. "/index.html", "/js/app.js?v=32") inside the
// encrypted in-binary WebUI archive and decrypts it directly into RAM.
bool lookupEmbeddedWebUI(const std::string& rawUrlPath, EmbeddedWebUIAsset& outAsset);

// Returns the number of embedded assets compiled into the binary.
std::size_t embeddedWebUIAssetCount();

} // namespace nord
