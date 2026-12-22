// Minimal dependency-free PNG / PBM writers (stored-deflate PNG, no zlib).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rs7000lcd {

// 8-bit RGB, row-major, 3 bytes per pixel.
std::vector<uint8_t> encode_png_rgb(int width, int height, const uint8_t* rgb);
bool write_png_rgb(const std::string& path, int width, int height, const uint8_t* rgb);

// 1 bit per pixel, 1 = black (PBM P4).
bool write_pbm(const std::string& path, int width, int height, const uint8_t* px_one_byte_each);

uint32_t crc32_ieee(const uint8_t* data, size_t n, uint32_t crc = 0);
uint32_t adler32(const uint8_t* data, size_t n);

}  // namespace rs7000lcd
