// SPDX-License-Identifier: MIT
#pragma once
// An XRGB8888 picture written as an RGB PNG. No third-party encoder: the file uses
// stored deflate blocks, which a PNG reader accepts without a compressor.
#include <cstdint>
#include <string>

namespace bitforge::frontend {

// False when `pixels` is null, the size is empty, or the file could not be written.
// `pixels` is row-major XRGB8888, `width` * `height` entries. The file is that picture
// only: no border and no scaling.
auto write_png(const std::string& path, const uint32_t* pixels, int width, int height) -> bool;

}  // namespace bitforge::frontend
