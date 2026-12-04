// SPDX-License-Identifier: MIT
#include "frontend/png.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace bitforge::frontend {

namespace {

auto crc32(const uint8_t* data, size_t size) -> uint32_t {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

auto adler32(const uint8_t* data, size_t size) -> uint32_t {
    uint32_t a = 1;
    uint32_t b = 0;
    for (size_t i = 0; i < size; i++) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

auto put_be32(std::vector<uint8_t>& out, uint32_t value) -> void {
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

auto chunk(std::vector<uint8_t>& out, const char type[5], const uint8_t* data, size_t size) -> void {
    put_be32(out, static_cast<uint32_t>(size));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + size);
    put_be32(out, crc32(out.data() + start, 4 + size));
}

// zlib wrapper around raw stored blocks (no compression). Each block is at most 65535 bytes.
auto zlib_store(const uint8_t* raw, size_t size) -> std::vector<uint8_t> {
    std::vector<uint8_t> out;
    out.push_back(0x78);  // CM = deflate, CINFO = 32K window
    out.push_back(0x01);  // FLEVEL = fastest, FCHECK so the header is a multiple of 31
    size_t at = 0;
    do {
        const size_t n = std::min<size_t>(size - at, 65535);
        const bool last = at + n >= size;
        out.push_back(last ? 0x01 : 0x00);
        out.push_back(static_cast<uint8_t>(n));
        out.push_back(static_cast<uint8_t>(n >> 8));
        const uint16_t neg = static_cast<uint16_t>(~static_cast<uint16_t>(n));
        out.push_back(static_cast<uint8_t>(neg));
        out.push_back(static_cast<uint8_t>(neg >> 8));
        out.insert(out.end(), raw + at, raw + at + n);
        at += n;
    } while (at < size);
    put_be32(out, adler32(raw, size));
    return out;
}

auto path_from_utf8(std::string_view utf8) -> std::filesystem::path {
#ifdef _WIN32
    if (utf8.empty()) return {};
    const int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (chars <= 0) return {};
    std::wstring wide(static_cast<size_t>(chars), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(), chars) != chars) {
        return {};
    }
    return std::filesystem::path(wide);
#else
    return std::filesystem::path(utf8);
#endif
}

auto remove_file(const std::filesystem::path& path) -> void {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// Same directory as the destination, so the replace stays on one filesystem.
auto replace_file(const std::filesystem::path& from, const std::filesystem::path& to) -> bool {
#ifdef _WIN32
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) == 0) {
        remove_file(from);
        return false;
    }
    return true;
#else
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    if (ec) {
        remove_file(from);
        return false;
    }
    return true;
#endif
}

}  // namespace

auto write_png(const std::string& path, const uint32_t* pixels, int width, int height) -> bool {
    if (!pixels || width < 1 || height < 1 || width > 4096 || height > 4096) return false;
    const size_t stride = static_cast<size_t>(width) * 3u + 1u;  // filter byte, then RGB
    std::vector<uint8_t> raw(stride * static_cast<size_t>(height));
    for (int y = 0; y < height; y++) {
        uint8_t* row = raw.data() + stride * static_cast<size_t>(y);
        row[0] = 0;  // filter None
        const uint32_t* src = pixels + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = 0; x < width; x++) {
            const uint32_t px = src[x];
            uint8_t* dst = row + 1 + static_cast<size_t>(x) * 3u;
            dst[0] = static_cast<uint8_t>(px >> 16);
            dst[1] = static_cast<uint8_t>(px >> 8);
            dst[2] = static_cast<uint8_t>(px);
        }
    }
    const std::vector<uint8_t> z = zlib_store(raw.data(), raw.size());

    std::vector<uint8_t> file;
    const uint8_t sig[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    file.insert(file.end(), sig, sig + sizeof(sig));
    uint8_t ihdr[13] = {};
    auto be = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v >> 24);
        p[1] = static_cast<uint8_t>(v >> 16);
        p[2] = static_cast<uint8_t>(v >> 8);
        p[3] = static_cast<uint8_t>(v);
    };
    be(ihdr, static_cast<uint32_t>(width));
    be(ihdr + 4, static_cast<uint32_t>(height));
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 2;  // truecolor
    chunk(file, "IHDR", ihdr, sizeof(ihdr));
    chunk(file, "IDAT", z.data(), z.size());
    chunk(file, "IEND", ihdr, 0);

    const std::filesystem::path dest = path_from_utf8(path);
    if (dest.empty()) return false;
    std::filesystem::path tmp = dest;
    tmp += ".tmp";
    {
        // The destination is not opened until the temp file is complete, so a failed
        // write cannot truncate a picture that is already there.
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
        out.flush();
        if (!out) {
            out.close();
            remove_file(tmp);
            return false;
        }
        out.close();
        if (!out) {
            remove_file(tmp);
            return false;
        }
    }
    return replace_file(tmp, dest);
}

}  // namespace bitforge::frontend
