#!/usr/bin/env python3
"""
Packs only the production WorkestraPiano WebUI files (HTML, CSS, JS, manifest,
icons, and referenced theme assets) into Source/EmbeddedWebUI.cpp with per-file
SplitMix64 XOR obfuscation and optional esbuild minification/mangling.

Original source files in the repository are never modified.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
OUT_CPP = os.path.join(ROOT, "Source", "EmbeddedWebUI.cpp")

MIME_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".htm": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".wasm": "application/wasm",
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".gif": "image/gif",
    ".webp": "image/webp",
    ".ico": "image/x-icon",
    ".svg": "image/svg+xml",
    ".wav": "audio/wav",
    ".woff2": "font/woff2",
    ".woff": "font/woff",
    ".ttf": "font/ttf",
}

TEXT_EXTS = {".html", ".htm", ".css", ".js", ".mjs", ".json", ".svg"}
SKIP_ASSET_EXTS = {".cpp", ".cc", ".cxx", ".h", ".hpp", ".mm", ".m", ".swift", ".txt", ".md"}

MASK64 = (1 << 64) - 1


def fnv1a64(text: str, seed: int) -> int:
    h = (0xCBF29CE484222325 ^ (seed & MASK64)) & MASK64
    for b in text.encode("utf-8"):
        h ^= b
        h = (h * 0x100000001B3) & MASK64
    return h


def splitmix64_next(state: int):
    state = (state + 0x9E3779B97F4A7C15) & MASK64
    z = state
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
    z = (z ^ (z >> 31)) & MASK64
    return state, z


def xor_transform(data: bytes, path_key: str, seed: int) -> bytes:
    state = fnv1a64("workestra-v1:" + path_key, seed)
    out = bytearray(len(data))
    key_word = 0
    for i, b in enumerate(data):
        if (i & 7) == 0:
            state, key_word = splitmix64_next(state)
        out[i] = b ^ ((key_word >> ((i & 7) * 8)) & 0xFF)
    return bytes(out)


def find_esbuild(explicit_path: str | None) -> str | None:
    if explicit_path:
        return explicit_path if os.path.isfile(explicit_path) else None
    found = shutil.which("esbuild")
    if found:
        return found
    local_bin = os.path.join(
        ROOT, "node_modules", ".bin", "esbuild.cmd" if os.name == "nt" else "esbuild"
    )
    if os.path.isfile(local_bin):
        return local_bin
    return None


def minify_with_esbuild(esbuild_bin: str, data: bytes, loader: str, is_module: bool) -> bytes:
    cmd = [
        esbuild_bin,
        f"--loader={loader}",
        "--minify",
        "--target=es2020",
        "--legal-comments=none",
    ]
    if is_module:
        cmd.append("--format=esm")
    if os.name == "nt" and esbuild_bin.lower().endswith((".cmd", ".bat")):
        cmd = ["cmd.exe", "/c", *cmd]
    proc = subprocess.run(cmd, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"esbuild failed ({loader}): {err}")
    return proc.stdout


def minify_html_safe(data: bytes) -> bytes:
    # Strip HTML comments (outside script/style) and collapse blank lines safely.
    text = data.decode("utf-8")
    parts = re.split(r"(<script\b[^>]*>.*?</script>|<style\b[^>]*>.*?</style>)", text, flags=re.I | re.S)
    out_parts = []
    for i, part in enumerate(parts):
        if i % 2 == 1:
            out_parts.append(part)
        else:
            part = re.sub(r"<!--(?!\[if).*?-->", "", part, flags=re.S)
            part = re.sub(r"[ \t]*\n[ \t]*", "\n", part)
            part = re.sub(r"\n{2,}", "\n", part)
            out_parts.append(part)
    return "".join(out_parts).encode("utf-8")


def collect_referenced_assets(text_sources: list[str]) -> set[str]:
    refs: set[str] = set()
    pattern = re.compile(r"assets/[A-Za-z0-9._/\-]+")
    for src in text_sources:
        for m in pattern.findall(src):
            clean = m.strip("/\\")
            if ".." in clean.split("/"):
                continue
            ext = os.path.splitext(clean)[1].lower()
            if ext in SKIP_ASSET_EXTS:
                continue
            refs.add(clean)
    return refs


def collect_files() -> list[tuple[str, str]]:
    """Returns sorted list of (url_path, filesystem_path)."""
    entries: dict[str, str] = {}

    for single in ("index.html", "manifest.json"):
        fp = os.path.join(ROOT, single)
        if os.path.isfile(fp):
            entries["/" + single] = fp

    for public_single in ("favicon.ico", "apple-touch-icon.png"):
        fp = os.path.join(ROOT, "public", public_single)
        if os.path.isfile(fp):
            entries["/" + public_single] = fp

    text_sources: list[str] = []
    for _, fp in list(entries.items()):
        if os.path.splitext(fp)[1].lower() in TEXT_EXTS:
            text_sources.append(open(fp, "r", encoding="utf-8", errors="ignore").read())

    for folder, allowed_exts in (("css", {".css"}), ("js", {".js", ".mjs"})):
        base = os.path.join(ROOT, folder)
        if not os.path.isdir(base):
            continue
        for dirpath, _, filenames in os.walk(base):
            for fn in sorted(filenames):
                ext = os.path.splitext(fn)[1].lower()
                if ext not in allowed_exts:
                    continue
                fp = os.path.join(dirpath, fn)
                rel = os.path.relpath(fp, ROOT).replace("\\", "/")
                entries["/" + rel] = fp
                text_sources.append(open(fp, "r", encoding="utf-8", errors="ignore").read())

    # Only include assets actually referenced by HTML/CSS/JS/manifest (no stray screenshots or source dumps).
    for asset_rel in sorted(collect_referenced_assets(text_sources)):
        for candidate in (
            os.path.join(ROOT, "public", *asset_rel.split("/")),
            os.path.join(ROOT, *asset_rel.split("/")),
        ):
            if os.path.isfile(candidate):
                entries["/" + asset_rel] = candidate
                break

    return sorted(entries.items(), key=lambda kv: kv[0])


def format_byte_array(data: bytes) -> str:
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack WebUI assets into Source/EmbeddedWebUI.cpp")
    parser.add_argument("--minify", action="store_true", help="Minify JS/CSS using esbuild and strip HTML comments")
    parser.add_argument("--require-minify", action="store_true", help="Fail if esbuild is not available")
    parser.add_argument("--esbuild", default=None, help="Explicit path to esbuild binary")
    parser.add_argument("--seed", default="0x574B455354524131", help="64-bit XOR seed (decimal or 0x hex)")
    parser.add_argument("--out", default=OUT_CPP, help="Output C++ source path")
    args = parser.parse_args()

    seed = int(args.seed, 0) & MASK64
    esbuild_bin = find_esbuild(args.esbuild) if (args.minify or args.require_minify) else None
    if args.require_minify and not esbuild_bin:
        print("ERROR: --require-minify set, but esbuild was not found.", file=sys.stderr)
        return 2

    files = collect_files()
    if not files:
        print("ERROR: No WebUI files found to embed.", file=sys.stderr)
        return 1

    array_defs = []
    table_rows = []
    total_raw = 0
    total_packed = 0
    minified_count = 0

    for idx, (url_path, fs_path) in enumerate(files):
        ext = os.path.splitext(url_path)[1].lower()
        mime = MIME_TYPES.get(ext, "application/octet-stream")
        raw = open(fs_path, "rb").read()
        total_raw += len(raw)

        packed = raw
        if args.minify:
            if ext in (".js", ".mjs") and esbuild_bin:
                packed = minify_with_esbuild(esbuild_bin, raw, "js", is_module=True)
                minified_count += 1
            elif ext == ".css" and esbuild_bin:
                packed = minify_with_esbuild(esbuild_bin, raw, "css", is_module=False)
                minified_count += 1
            elif ext in (".html", ".htm"):
                packed = minify_html_safe(raw)
                minified_count += 1
        total_packed += len(packed)

        obf = xor_transform(packed, url_path, seed)
        sym = f"kAssetData_{idx}"
        array_defs.append(f"static const uint8_t {sym}[{len(obf)}] = {{\n{format_byte_array(obf)}\n}};")
        table_rows.append(
            f'    {{ "{url_path}", "{mime}", {sym}, {len(obf)} }},'
        )

    cpp = f"""// AUTO-GENERATED by scripts/pack_webui.py — DO NOT EDIT BY HAND.
// All WebUI resources are embedded and XOR-obfuscated inside the native binary.
#include "EmbeddedWebUI.h"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace nord {{
namespace {{

constexpr uint64_t kPackSeed = 0x{seed:016x}ULL;

struct PackedEntry {{
    const char* path;
    const char* mime;
    const uint8_t* data;
    std::size_t size;
}};

uint64_t fnv1a64(const std::string& text, uint64_t seed) noexcept {{
    uint64_t h = 0xcbf29ce484222325ULL ^ seed;
    for (unsigned char c : text) {{
        h ^= static_cast<uint64_t>(c);
        h *= 0x100000001b3ULL;
    }}
    return h;
}}

uint64_t splitmix64Next(uint64_t& state) noexcept {{
    state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}}

std::string normalizePath(const std::string& raw) {{
    std::string p = raw;
    // Strip scheme + host if a full URL was passed
    const std::size_t schemePos = p.find("://");
    if (schemePos != std::string::npos) {{
        const std::size_t slashPos = p.find('/', schemePos + 3);
        p = (slashPos == std::string::npos) ? "/" : p.substr(slashPos);
    }}
    // Strip query string and fragment
    const std::size_t qPos = p.find_first_of("?#");
    if (qPos != std::string::npos) {{
        p.resize(qPos);
    }}
    if (p.empty() || p == "/") {{
        return "/index.html";
    }}
    if (p.front() != '/') {{
        p.insert(p.begin(), '/');
    }}
    // Convert backslashes & collapse redundant slashes
    std::string norm;
    norm.reserve(p.size());
    bool prevSlash = false;
    for (char ch : p) {{
        if (ch == '\\\\') ch = '/';
        if (ch == '/') {{
            if (prevSlash) continue;
            prevSlash = true;
        }} else {{
            prevSlash = false;
        }}
        norm.push_back(ch);
    }}
    return norm;
}}

{chr(10).join(array_defs)}

static const PackedEntry kEntries[] = {{
{chr(10).join(table_rows)}
}};

}} // namespace

bool lookupEmbeddedWebUI(const std::string& rawUrlPath, EmbeddedWebUIAsset& outAsset) {{
    const std::string path = normalizePath(rawUrlPath);
    for (const auto& entry : kEntries) {{
        if (path == entry.path) {{
            outAsset.mimeType = entry.mime;
            outAsset.bytes.resize(entry.size);
            uint64_t state = fnv1a64(std::string("workestra-v1:") + entry.path, kPackSeed);
            uint64_t keyWord = 0;
            for (std::size_t i = 0; i < entry.size; ++i) {{
                if ((i & 7U) == 0U) {{
                    keyWord = splitmix64Next(state);
                }}
                const uint8_t keyByte = static_cast<uint8_t>((keyWord >> ((i & 7U) * 8U)) & 0xffU);
                outAsset.bytes[i] = static_cast<uint8_t>(entry.data[i] ^ keyByte);
            }}
            return true;
        }}
    }}
    return false;
}}

std::size_t embeddedWebUIAssetCount() {{
    return sizeof(kEntries) / sizeof(kEntries[0]);
}}

}} // namespace nord
"""

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(cpp)

    mode = f"minified ({minified_count} text files via esbuild)" if esbuild_bin else (
        f"html-trimmed ({minified_count} files; esbuild not installed)" if args.minify else "xor-packed"
    )
    print(
        f"EmbeddedWebUI: {len(files)} files, {total_raw/1024:.1f} KB raw -> {total_packed/1024:.1f} KB packed [{mode}] -> {os.path.relpath(args.out, ROOT)}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
