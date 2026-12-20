#pragma once
// Image files (PNG/JPG/TGA/BMP...) to RHI textures, for the TextureID asset type (UI images, particle sprite sheets).
// Same result as the SOIL2 path it replaces (SOIL_FLAG_MIPMAPS | SOIL_FLAG_INVERT_Y | SOIL_FLAG_COMPRESS_TO_DXT): rows
// flipped so row 0 is the image's bottom, a box-filtered mip chain built on the CPU, every level DXT-compressed (DXT5
// when the image has alpha, DXT1 otherwise: the 4000^2 explosion sheet is ~21 MB that way instead of ~85 MB), clamp to
// edge, trilinear. No graphics API here: the upload goes through the RHI, so it works on every backend.

#include <cstddef>
#include <cstdint>
#include "RHI/RHI.hpp"

namespace TextureLoader
{
    // Null (reason logged) when the bytes don't decode. Render thread only (creates the texture).
    rhi::Texture LoadCompressed2D(const uint8_t* data, size_t size);
}
