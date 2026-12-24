#pragma once

#include "core/Types.h"

#include <vector>

// An image file held in memory, as pixels (BGRA, top row first).
//
// DDS (BC1-BC5, BC7 and the uncompressed kinds) and TGA are read here; PNG,
// JPEG and BMP go through the imaging component Windows has -- the calling
// thread needs COM started. False when the bytes are none of these.
bool DecodeImage(const std::vector<u8>& bytes, u32& width, u32& height, std::vector<u32>& bgra);

// Brings a picture to a power of two on both sides, neither above `limit`
// (nor below 8), by averaging -- a texture that shrinks to a quarter does not
// skip three pixels of four.
void FitTexture(std::vector<u32>& bgra, u32& width, u32& height, u32 limit);
