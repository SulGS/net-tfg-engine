#include "TextureLoader.hpp"
#include "Utils/Debug/Debug.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

// stb_image's implementation comes from tinygltf (NetTFG_Engine.hpp defines TINYGLTF_IMPLEMENTATION); stb_dxt's lives here.
#include <stb_image.h>
#define STB_DXT_IMPLEMENTATION
#include <stb_dxt.h>

namespace TextureLoader
{
namespace
{
    // One level's DXT blocks. Edge blocks of a size that isn't a multiple of 4 repeat the last row/column.
    std::vector<uint8_t> CompressLevel(const std::vector<uint8_t>& rgba, int w, int h, bool alpha)
    {
        const int bw = (w + 3) / 4, bh = (h + 3) / 4;
        const size_t blockBytes = alpha ? 16 : 8;
        std::vector<uint8_t> out(static_cast<size_t>(bw) * bh * blockBytes);
        uint8_t block[64];
        for (int by = 0; by < bh; ++by)
            for (int bx = 0; bx < bw; ++bx) {
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 4; ++x) {
                        const int sx = std::min(bx * 4 + x, w - 1), sy = std::min(by * 4 + y, h - 1);
                        std::memcpy(block + (y * 4 + x) * 4, rgba.data() + (static_cast<size_t>(sy) * w + sx) * 4, 4);
                    }
                stb_compress_dxt_block(out.data() + (static_cast<size_t>(by) * bw + bx) * blockBytes, block,
                    alpha ? 1 : 0, STB_DXT_HIGHQUAL);
            }
        return out;
    }

    // 2x2 box filter (odd edges clamp), like SOIL's mipmap_image.
    std::vector<uint8_t> Downsample(const std::vector<uint8_t>& src, int w, int h, int& nw, int& nh)
    {
        nw = std::max(1, w / 2);
        nh = std::max(1, h / 2);
        std::vector<uint8_t> dst(static_cast<size_t>(nw) * nh * 4);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                const int x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1);
                const int y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
                for (int c = 0; c < 4; ++c) {
                    const int s = src[(static_cast<size_t>(y0) * w + x0) * 4 + c] + src[(static_cast<size_t>(y0) * w + x1) * 4 + c]
                                + src[(static_cast<size_t>(y1) * w + x0) * 4 + c] + src[(static_cast<size_t>(y1) * w + x1) * 4 + c];
                    dst[(static_cast<size_t>(y) * nw + x) * 4 + c] = static_cast<uint8_t>((s + 2) / 4);
                }
            }
        return dst;
    }
}

rhi::Texture LoadCompressed2D(const uint8_t* data, size_t size)
{
    int w = 0, h = 0, comp = 0;
    stbi_uc* px = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &comp, 4);
    if (!px) {
        Debug::Error("TextureLoader") << "Failed to decode texture: " << stbi_failure_reason() << "\n";
        return {};
    }
    const bool alpha = comp == 2 || comp == 4;

    // Flipped: row 0 = the image's bottom (texture coordinate v 0), as the UI and sprite shaders expect.
    std::vector<uint8_t> level(static_cast<size_t>(w) * h * 4);
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    for (int y = 0; y < h; ++y)
        std::memcpy(level.data() + static_cast<size_t>(y) * rowBytes, px + static_cast<size_t>(h - 1 - y) * rowBytes, rowBytes);
    stbi_image_free(px);

    int mips = 1;
    for (int cw = w, ch = h; cw > 1 || ch > 1; cw = std::max(1, cw / 2), ch = std::max(1, ch / 2)) ++mips;

    rhi::TextureDesc desc;
    desc.format = alpha ? rhi::Format::BC3 : rhi::Format::BC1;
    desc.width = w;
    desc.height = h;
    desc.mips = mips;
    desc.sampler.wrapS = desc.sampler.wrapT = rhi::Wrap::ClampToEdge;
    desc.sampler.minFilter = rhi::Filter::Linear;
    desc.sampler.mipFilter = rhi::MipFilter::Linear;
    desc.sampler.magFilter = rhi::Filter::Linear;
    desc.debugName = "ImageTexture";
    rhi::Texture tex = rhi::D().CreateTexture(desc);
    if (!tex) return {};

    int lw = w, lh = h;
    for (int m = 0; m < mips; ++m) {
        const std::vector<uint8_t> blocks = CompressLevel(level, lw, lh, alpha);
        rhi::D().UploadCompressedTexture(tex, m, 0, lw, lh, blocks.data(), blocks.size());
        if (m + 1 < mips) {
            int nw = 0, nh = 0;
            level = Downsample(level, lw, lh, nw, nh);
            lw = nw;
            lh = nh;
        }
    }

    Debug::Info("TextureLoader") << "Loaded texture " << w << "x" << h << " (" << (alpha ? "DXT5" : "DXT1") << ", "
        << mips << " mips)\n";
    return tex;
}
}
