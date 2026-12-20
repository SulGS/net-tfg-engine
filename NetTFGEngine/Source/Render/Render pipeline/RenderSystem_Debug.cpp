#include "RenderSystem.hpp"

#include "stb_image_write.h"

#include <filesystem>
#include <vector>
#include <string>
#include <ctime>
#include <cstdio>
#include <cmath>
#include <algorithm>

// Internal helpers (file-scope only)
namespace {

    static constexpr const char* kDumpDir = "Render";

    static void WritePNG(const std::string& path,
        int w, int h,
        const std::vector<uint8_t>& rgb)
    {
        const uint8_t* lastRow = rgb.data() + static_cast<ptrdiff_t>(w * 3) * (h - 1);
        if (!stbi_write_png(path.c_str(), w, h, 3, lastRow, -w * 3))
            Debug::Error("RenderSystem::DumpBuffers") << "stbi_write_png failed: " << path << "\n";
    }

    // Reinhard tonemap + gamma
    static uint8_t TonemapChannel(float v, float exposure, float invGamma)
    {
        v *= exposure;
        v = v / (v + 1.0f);
        if (v < 0.0f) v = 0.0f;
        v = glm::pow(v, invGamma);
        if (v > 1.0f) v = 1.0f;
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    }

    static void DumpTexture2D_RGBA16F(rhi::Texture tex,
        int w, int h,
        float exposure, float gamma,
        const std::string& path)
    {
        const int   nPix = w * h;
        std::vector<float> pixels(nPix * 4);

        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA32F, pixels.data());

        const float invGamma = 1.0f / gamma;
        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            rgb[i * 3 + 0] = TonemapChannel(pixels[i * 4 + 0], exposure, invGamma);
            rgb[i * 3 + 1] = TonemapChannel(pixels[i * 4 + 1], exposure, invGamma);
            rgb[i * 3 + 2] = TonemapChannel(pixels[i * 4 + 2], exposure, invGamma);
        }

        WritePNG(path, w, h, rgb);
    }

    // Auto-ranges min/max for readability; pixels at depth == 1.0 (cleared background) render black.
    static void DumpTexture2D_Depth32F(rhi::Texture tex,
        int w, int h,
        const std::string& path)
    {
        const int nPix = w * h;
        std::vector<float> depth(nPix);

        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::Depth32F, depth.data());

        float dMin = 1.0f, dMax = 0.0f;
        for (int i = 0; i < nPix; ++i) {
            float z = depth[i];
            if (z < 1.0f) {
                if (z < dMin) dMin = z;
                if (z > dMax) dMax = z;
            }
        }
        const float range = (dMax > dMin) ? (dMax - dMin) : 1.0f;
        if (dMax <= dMin) { dMin = 0.0f; }

        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            float z = depth[i];
            float norm = (z >= 1.0f) ? 0.0f : (z - dMin) / range;
            if (norm < 0.0f) norm = 0.0f;
            if (norm > 1.0f) norm = 1.0f;
            auto  byte = static_cast<uint8_t>(norm * 255.0f + 0.5f);
            rgb[i * 3 + 0] = byte;
            rgb[i * 3 + 1] = byte;
            rgb[i * 3 + 2] = byte;
        }

        WritePNG(path, w, h, rgb);
    }

    // One cascade (layer) of the directional shadow array, raw depth visualised with auto-ranging.
    static void DumpTexture2D_DirShadow(rhi::Texture tex,
        int res, int layers, int layer,
        const std::string& path)
    {
        const int nPix = res * res;
        (void)layers;
        std::vector<float> depth(static_cast<size_t>(nPix));
        rhi::D().ReadTexture(tex, 0, layer, 0, 0, res, res, rhi::PixelFormat::Depth32F, depth.data());

        // Auto-range (same logic as DumpTexture2D_Depth32F).
        float dMin = 1.0f, dMax = 0.0f;
        for (int i = 0; i < nPix; ++i) {
            float z = depth[i];
            if (z < 1.0f) {
                if (z < dMin) dMin = z;
                if (z > dMax) dMax = z;
            }
        }
        const float range = (dMax > dMin) ? (dMax - dMin) : 1.0f;
        if (dMax <= dMin) { dMin = 0.0f; }

        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            float z = depth[i];
            float norm = (z >= 1.0f) ? 0.0f : (z - dMin) / range;
            if (norm < 0.0f) norm = 0.0f;
            if (norm > 1.0f) norm = 1.0f;
            auto  byte = static_cast<uint8_t>(norm * 255.0f + 0.5f);
            rgb[i * 3 + 0] = byte;
            rgb[i * 3 + 1] = byte;
            rgb[i * 3 + 2] = byte;
        }

        WritePNG(path, res, res, rgb);
    }

    static void DumpCubeArrayFace(rhi::Texture tex,
        int res,
        int layer,
        const std::string& path)
    {
        const int nPix = res * res;
        std::vector<float> depth(nPix);

        rhi::D().ReadTexture(tex, 0, layer, 0, 0, res, res, rhi::PixelFormat::Depth32F, depth.data());

        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            float v = depth[i];
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            auto byte = static_cast<uint8_t>(v * 255.0f + 0.5f);
            rgb[i * 3 + 0] = byte;
            rgb[i * 3 + 1] = byte;
            rgb[i * 3 + 2] = byte;
        }

        WritePNG(path, res, res, rgb);
    }

    // Prefiltered environment array (RGBA16F cube map array, `layerFaces` = layers * 6), mip `mip`: one tonemapped PNG
    // per layer as a horizontal strip of its 6 faces (+X -X +Y -Y +Z -Z).
    static void DumpEnvCubeArrayMip(rhi::Texture tex, int size, int mip, int layerFaces,
        float exposure, float gamma, const std::string& pathPrefix)
    {
        const int n = std::max(1, size >> mip);
        std::vector<float> pixels((size_t)n * n * layerFaces * 4);
        for (int lf = 0; lf < layerFaces; ++lf)
            rhi::D().ReadTexture(tex, mip, lf, 0, 0, n, n, rhi::PixelFormat::RGBA32F, pixels.data() + (size_t)lf * n * n * 4);

        const float invGamma = 1.0f / gamma;
        for (int layer = 0; layer < layerFaces / 6; ++layer) {
            const int w = n * 6;
            std::vector<uint8_t> rgb((size_t)w * n * 3);
            for (int face = 0; face < 6; ++face) {
                const float* src = pixels.data() + (size_t)(layer * 6 + face) * n * n * 4;
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) {
                        // Row 0 is the bottom of the capture camera's view, as in any framebuffer: WritePNG's
                        // vertical flip shows each face as that camera saw it.
                        const float* t = src + ((size_t)y * n + x) * 4;
                        uint8_t* d = &rgb[((size_t)y * w + face * n + x) * 3];
                        for (int c = 0; c < 3; ++c) d[c] = TonemapChannel(t[c], exposure, invGamma);
                    }
            }
            const std::string path = pathPrefix + "_L" + std::to_string(layer) + "_mip" + std::to_string(mip) + ".png";
            WritePNG(path, w, n, rgb);
        }
    }

    // RGBA16F LUT as R = split-sum scale, G = bias, B = integrated Burley diffuse / 2 (it runs past 1 on rough
    // surfaces at grazing angles; Lambert = 1 shows as mid grey-blue 128), linear (x = NdotV, y = roughness, origin
    // bottom-left).
    static void DumpBrdfLUT(rhi::Texture tex, int size, const std::string& path)
    {
        std::vector<float> pixels((size_t)size * size * 4);
        rhi::D().ReadTexture(tex, 0, 0, 0, 0, size, size, rhi::PixelFormat::RGBA32F, pixels.data());

        std::vector<uint8_t> rgb((size_t)size * size * 3);
        for (size_t i = 0; i < (size_t)size * size; ++i) {
            rgb[i * 3 + 0] = static_cast<uint8_t>(std::clamp(pixels[i * 4 + 0], 0.0f, 1.0f) * 255.0f + 0.5f);
            rgb[i * 3 + 1] = static_cast<uint8_t>(std::clamp(pixels[i * 4 + 1], 0.0f, 1.0f) * 255.0f + 0.5f);
            rgb[i * 3 + 2] = static_cast<uint8_t>(std::clamp(pixels[i * 4 + 2] * 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        WritePNG(path, size, size, rgb);
    }

    static void DumpTexture2D_RGBA8(rhi::Texture tex,
        int w, int h,
        const std::string& path)
    {
        const int nPix = w * h;
        std::vector<uint8_t> pixels(nPix * 4);

        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA8, pixels.data());

        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            rgb[i * 3 + 0] = pixels[i * 4 + 0];
            rgb[i * 3 + 1] = pixels[i * 4 + 1];
            rgb[i * 3 + 2] = pixels[i * 4 + 2];
        }
        WritePNG(path, w, h, rgb);
    }

    static void DumpDefaultFramebuffer(int w, int h, const std::string& path)
    {
        const int nPix = w * h;
        std::vector<uint8_t> pixels(nPix * 3);

        // The window's back buffer (tightly packed RGB rows, row 0 = bottom).
        rhi::D().ReadTexture(rhi::D().BackBuffer(), 0, 0, 0, 0, w, h, rhi::PixelFormat::RGB8, pixels.data());

        WritePNG(path, w, h, pixels);
    }

    static void DumpTexture2D_ViewNormals(rhi::Texture tex, int w, int h,
        const std::string& path)
    {
        const int nPix = w * h;
        std::vector<float> pixels(nPix * 4);
        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA32F, pixels.data());
        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            auto remap = [](float v) -> uint8_t {
                v = v * 0.5f + 0.5f;
                v = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
                return static_cast<uint8_t>(v * 255.f + 0.5f);
                };
            rgb[i * 3 + 0] = remap(pixels[i * 4 + 0]);
            rgb[i * 3 + 1] = remap(pixels[i * 4 + 1]);
            rgb[i * 3 + 2] = remap(pixels[i * 4 + 2]);
        }
        WritePNG(path, w, h, rgb);
    }

    static std::vector<float> ReadRGBA32F(rhi::Texture tex, int w, int h)
    {
        std::vector<float> pixels(static_cast<size_t>(w) * h * 4);
        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA32F, pixels.data());
        return pixels;
    }

    // The scene as the tonemap shader sees it: hdr + bloom * strength, bloom (bw x bh) sampled like texture() with
    // GL_LINEAR + CLAMP_TO_EDGE at the full-res pixel centre, inf clamped / NaN zeroed as the shader does. Then
    // tonemapped like the other HDR dumps.
    static void DumpTexture2D_HDRWithBloom(rhi::Texture hdrTex, int w, int h,
        rhi::Texture bloomTex, int bw, int bh, float strength,
        float exposure, float gamma, const std::string& path)
    {
        const std::vector<float> hdr = ReadRGBA32F(hdrTex, w, h);
        const std::vector<float> bloom = ReadRGBA32F(bloomTex, bw, bh);

        auto bloomAt = [&](int x, int y, int c) {
            return bloom[(static_cast<size_t>(std::clamp(y, 0, bh - 1)) * bw + std::clamp(x, 0, bw - 1)) * 4 + c];
            };

        const float invGamma = 1.0f / gamma;
        std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            const float by = (y + 0.5f) / h * bh - 0.5f;
            const int   y0 = static_cast<int>(std::floor(by));
            const float fy = by - y0;
            for (int x = 0; x < w; ++x) {
                const float bx = (x + 0.5f) / w * bw - 0.5f;
                const int   x0 = static_cast<int>(std::floor(bx));
                const float fx = bx - x0;

                const size_t i = static_cast<size_t>(y) * w + x;
                float v[3];
                bool  nan = false;
                for (int c = 0; c < 3; ++c) {
                    const float top = bloomAt(x0, y0, c) * (1.0f - fx) + bloomAt(x0 + 1, y0, c) * fx;
                    const float bot = bloomAt(x0, y0 + 1, c) * (1.0f - fx) + bloomAt(x0 + 1, y0 + 1, c) * fx;
                    v[c] = hdr[i * 4 + c] + (top * (1.0f - fy) + bot * fy) * strength;
                    nan |= std::isnan(v[c]);
                }
                for (int c = 0; c < 3; ++c)
                    rgb[i * 3 + c] = TonemapChannel(nan ? 0.0f : std::min(v[c], 60000.0f), exposure, invGamma);
            }
        }
        WritePNG(path, w, h, rgb);
    }

    // One channel (0 = R ... 3 = A) as greyscale. w/h must be the texture's own size.
    static void DumpTexture2D_GreyscaleR(rhi::Texture tex, int w, int h,
        const std::string& path, int channel = 0)
    {
        const int nPix = w * h;
        std::vector<float> pixels(nPix * 4);
        rhi::D().ReadTexture(tex, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA32F, pixels.data());
        std::vector<uint8_t> rgb(nPix * 3);
        for (int i = 0; i < nPix; ++i) {
            float v = pixels[i * 4 + channel];
            v = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
            auto b = static_cast<uint8_t>(v * 255.f + 0.5f);
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = b;
        }
        WritePNG(path, w, h, rgb);
    }

} // anonymous namespace

std::string RenderSystem::DumpTimestamp()
{
    std::time_t now = std::time(nullptr);
    std::tm     tm = {};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char tsBuf[32];
    std::strftime(tsBuf, sizeof(tsBuf), "%Y-%m-%d_%H-%M-%S", &tm);
    return tsBuf;
}

// Creates Render/<timestamp>/ and returns it, or an empty string on failure.
std::string RenderSystem::MakeDumpDir()
{
    std::string dumpDir = std::string(kDumpDir) + "/" + DumpTimestamp();

    std::error_code ec;
    std::filesystem::create_directories(dumpDir, ec);
    if (ec) {
        Debug::Error("RenderSystem::DumpBuffers")
            << "Failed to create directory '" << dumpDir
            << "': " << ec.message() << "\n";
        return {};
    }
    return dumpDir;
}

void RenderSystem::DumpStage(const char* name, StageImage kind, rhi::Texture tex, int w, int h)
{
    if (m_stageDumpDir.empty()) return;
    if (kind != StageImage::Window && !tex) return;

    char prefix[16];
    std::snprintf(prefix, sizeof(prefix), "stage_%02d_", m_stageDumpIndex++);
    const std::string path = m_stageDumpDir + "/" + prefix + name + ".png";

    const auto& rs = RenderSettings::instance();
    switch (kind) {
    case StageImage::HDR:     DumpTexture2D_RGBA16F(tex, w, h, rs.getExposure(), rs.getGamma(), path); break;
    case StageImage::HDRBloom:
        DumpTexture2D_HDRWithBloom(tex, w, h, m_bloomPingTex, std::max(1, m_screenW / 2), std::max(1, m_screenH / 2),
            rs.getBloomStrength(), rs.getExposure(), rs.getGamma(), path);
        break;
    case StageImage::LDR:     DumpTexture2D_RGBA8(tex, w, h, path); break;
    case StageImage::Window:  DumpDefaultFramebuffer(m_outputW, m_outputH, path); break;
    case StageImage::Grey:    DumpTexture2D_GreyscaleR(tex, w, h, path); break;
    case StageImage::Normals: DumpTexture2D_ViewNormals(tex, w, h, path); break;
    case StageImage::Depth:   DumpTexture2D_Depth32F(tex, w, h, path); break;
    }

    Debug::Info("RenderSystem::DumpBuffers") << "Saved " << prefix << name << ".png\n";
}

// The window's back buffer as Render/<timestamp>.png, or Render/<name>.png if RequestFinalFrameDump got one (_2, _3...
// when the file already exists).
void RenderSystem::DumpFinalFrame() const
{
    std::error_code ec;
    std::filesystem::create_directories(kDumpDir, ec);
    if (ec) {
        Debug::Error("RenderSystem::DumpFinalFrame")
            << "Failed to create directory '" << kDumpDir << "': " << ec.message() << "\n";
        return;
    }

    const std::string base = std::string(kDumpDir) + "/" + (m_finalDumpName.empty() ? DumpTimestamp() : m_finalDumpName);
    std::string path = base + ".png";
    for (int n = 2; std::filesystem::exists(path); ++n)
        path = base + "_" + std::to_string(n) + ".png";

    DumpDefaultFramebuffer(m_outputW, m_outputH, path);

    Debug::Info("RenderSystem::DumpFinalFrame") << "Saved " << path << "\n";
}

// Dumps every render target (HDR/depth/GBuffer/bloom/LDR/final/shadows) as 8-bit PNGs into dumpDir (a new timestamped
// subfolder when empty).
void RenderSystem::DumpBuffers(std::string dumpDir) const
{
    if (dumpDir.empty()) dumpDir = MakeDumpDir();
    if (dumpDir.empty()) return;

    const auto& rs = RenderSettings::instance();
    const float exposure = rs.getExposure();
    const float gamma = rs.getGamma();

    auto path = [&](const std::string& name) -> std::string {
        return dumpDir + "/" + name;
        };

    // 1. HDR colour
    if (m_hdrColorTex) {
        DumpTexture2D_RGBA16F(m_hdrColorTex, m_screenW, m_screenH,
            exposure, gamma, path("hdr_color.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved hdr_color.png\n";
    }

    // 2. Scene depth
    if (m_hdrDepthTex) {
        DumpTexture2D_Depth32F(m_hdrDepthTex, m_screenW, m_screenH,
            path("depth.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved depth.png\n";
    }

    // 3. GBuffer normals
    if (m_gbufferNormalTex) {
        DumpTexture2D_ViewNormals(m_gbufferNormalTex, m_screenW, m_screenH,
            path("gbuffer_normal.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved gbuffer_normal.png\n";
    }

    // 3b. GBuffer roughness (alpha of the normal target)
    if (m_gbufferNormalTex) {
        DumpTexture2D_GreyscaleR(m_gbufferNormalTex, m_screenW, m_screenH,
            path("gbuffer_roughness.png"), 3);
        Debug::Info("RenderSystem::DumpBuffers") << "Saved gbuffer_roughness.png\n";
    }

    // 3c. GBuffer metalness
    if (m_gbufferMaterialTex) {
        DumpTexture2D_GreyscaleR(m_gbufferMaterialTex, m_screenW, m_screenH,
            path("gbuffer_metalness.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved gbuffer_metalness.png\n";
    }

    // 3d. SSAO (blurred, what the shading pass sampled; at the SSAO resolution scale)
    if (m_ssaoBlurTex) {
        DumpTexture2D_GreyscaleR(m_ssaoBlurTex, m_ssaoW, m_ssaoH, path("ssao.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved ssao.png\n";
    }

    // 4. Bloom threshold
    if (m_bloomThreshTex) {
        DumpTexture2D_RGBA16F(m_bloomThreshTex, m_screenW, m_screenH,
            exposure, gamma, path("bloom_thresh.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved bloom_thresh.png\n";
    }

    // 5. Bloom result
    if (m_bloomPingTex) {
        const int bW = std::max(1, m_screenW / 2);
        const int bH = std::max(1, m_screenH / 2);
        DumpTexture2D_RGBA16F(m_bloomPingTex, bW, bH,
            1.0f, 1.0f, path("bloom_result.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved bloom_result.png\n";
    }

    // 6. LDR colour (post-tonemap, pre-FXAA)
    if (m_ldrTex) {
        DumpTexture2D_RGBA8(m_ldrTex, m_screenW, m_screenH, path("ldr_color.png"));
        Debug::Info("RenderSystem::DumpBuffers") << "Saved ldr_color.png\n";
    }

    // 7. Final output
    DumpDefaultFramebuffer(m_outputW, m_outputH, path("final_output.png"));
    Debug::Info("RenderSystem::DumpBuffers") << "Saved final_output.png\n";

    // 8. Point light shadow cubemap faces
    if (m_shadowCubeArray && m_shadowCount > 0) {
        static constexpr const char* kFaceNames[6] = {
            "pX", "nX", "pY", "nY", "pZ", "nZ"
        };
        for (int light = 0; light < m_shadowCount; ++light) {
            for (int face = 0; face < 6; ++face) {
                int         layer = light * 6 + face;
                std::string name = "shadow_L" + std::to_string(light)
                    + "_F" + std::to_string(face)
                    + "_" + kFaceNames[face] + ".png";
                DumpCubeArrayFace(m_shadowCubeArray, m_shadowRes, layer, path(name));
                Debug::Info("RenderSystem::DumpBuffers") << "Saved " << name << "\n";
            }
        }
    }

    // 9. Directional light shadow cascades (m_dirShadowTex non-zero implies Init() created it and DirShadowPass() filled it, if enabled)
    if (m_dirShadowTex) {
        for (int c = 0; c < m_dirCascadeCount; c++) {
            const std::string name = "dir_shadow_c" + std::to_string(c) + ".png";
            DumpTexture2D_DirShadow(m_dirShadowTex, m_dirShadowRes, m_dirCascadeCount, c, path(name));
            Debug::Info("RenderSystem::DumpBuffers") << "Saved " << name << "\n";
        }
    }

    // 10. Environment lighting: split-sum LUT, and each layer of the prefiltered array (0 = sky, i = probe i) at mip 0
    // (the mirror reflection), a middle mip and the last one (fully rough).
    if (m_envBrdfLUT) {
        const rhi::TextureDesc* lutDesc = rhi::D().GetTextureDesc(m_envBrdfLUT);
        const int lutSize = lutDesc ? lutDesc->width : 0;
        if (lutSize > 0) {
            DumpBrdfLUT(m_envBrdfLUT, lutSize, path("env_brdf_lut.png"));
            Debug::Info("RenderSystem::DumpBuffers") << "Saved env_brdf_lut.png\n";
        }
    }
    if (m_envPrefiltered && m_envSkyReady) {
        const int mips[3] = { 0, m_envMips / 2, m_envMips - 1 };
        for (int i = 0; i < 3; ++i) {
            if (i > 0 && mips[i] == mips[i - 1]) continue;
            DumpEnvCubeArrayMip(m_envPrefiltered, m_envRes, mips[i], m_envLayers * 6, exposure, gamma, path("env"));
        }
        Debug::Info("RenderSystem::DumpBuffers") << "Saved env_L*_mip*.png (" << m_envLayers << " layer(s))\n";
    }

    Debug::Info("RenderSystem::DumpBuffers")
        << "Buffer dump complete -> '" << dumpDir << "/'\n";
}