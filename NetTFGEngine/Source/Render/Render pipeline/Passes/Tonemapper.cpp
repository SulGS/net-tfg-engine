#include "Tonemapper.hpp"
#include "../RenderSettings.hpp"
#include "Utils/AssetManager.hpp"
#include "stb_image.h"
#include <optional>

namespace
{
    struct Constants {
        float bloomStrength, exposure, gamma, A;
        float B, C, D, E;
        float F, W; int32_t filmic, autoExposure;
        glm::vec3 tint; float saturation;
        float contrast, vignette, vignetteRadius, grain;
        float aberration, lutStrength, lutSize, grainSeed;
        int32_t displayReferred; float pad[3];
    };

    const char* const kFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 0) out vec4 FragColor;

        layout(set = 1, binding = 0) uniform sampler2D uHDRBuffer;
        layout(set = 1, binding = 1) uniform sampler2D uBloomTex;      // black without bloom
        layout(set = 1, binding = 2) uniform sampler2D uExposureTex;
        layout(set = 1, binding = 3) uniform sampler3D uLutTex;
        layout(set = 2, binding = 0, std140) uniform Pass {
            float uBloomStrength, uExposure, uGamma, uA;
            float uB, uC, uD, uE;
            float uF, uW;
            bool  uFilmicEnabled, uAutoExposure;
            vec3  uTint;
            float uSaturation;
            float uContrast, uVignette, uVignetteRadius, uGrain;
            float uAberration, uLutStrength, uLutSize, uGrainSeed;
            int   uDisplayReferred;   // PostProcessComponent::displayReferred: no curve, exact sRGB
        };

        vec3 FilmicCurve(vec3 x)
        {
            return ((x * (uA * x + uC * uB) + uD * uE)
                  / (x * (uA * x + uB)       + uD * uF))
                 - uE / uF;
        }

        vec3 Scene(vec2 uv)
        {
            vec3 c = texture(uHDRBuffer, uv).rgb;
            if (uBloomStrength > 0.0) c += texture(uBloomTex, uv).rgb * uBloomStrength;
            return c;
        }

        float Hash(vec2 p)
        {
            vec3 q = fract(vec3(p.xyx) * 0.1031);
            q += dot(q, q.yzx + 33.33);
            return fract((q.x + q.y) * q.z);
        }

        void main()
        {
            vec2 centred = vUV - 0.5;
            vec3 hdrColor = Scene(vUV);
            if (uAberration > 0.0) {
                // A lens bends each colour differently, more towards the edges.
                vec2 shift = centred * dot(centred, centred) * uAberration * 0.04;
                hdrColor.r = Scene(vUV + shift).r;
                hdrColor.b = Scene(vUV - shift).b;
            }

            // inf (half-float overflow somewhere upstream) makes both curves inf/inf = NaN, i.e. a black pixel;
            // clamping keeps it white. A real NaN can't be recovered: made 0 explicitly rather than left to
            // clamp(NaN), which is undefined.
            hdrColor = any(isnan(hdrColor)) ? vec3(0.0) : min(hdrColor, vec3(60000.0));

            hdrColor *= uExposure;
            if (uAutoExposure) hdrColor *= texelFetch(uExposureTex, ivec2(0), 0).r;

            // Grading on the linear scene, where a tint acts like a filter on the lens. Contrast turns around middle grey.
            hdrColor *= uTint;
            if (uContrast != 1.0)
                hdrColor = 0.18 * pow(max(hdrColor, vec3(0.0)) / 0.18, vec3(uContrast));
            if (uSaturation != 1.0)
                hdrColor = max(mix(vec3(dot(hdrColor, vec3(0.2126, 0.7152, 0.0722))), hdrColor, uSaturation), vec3(0.0));

            if (uVignette > 0.0) {
                float edge = length(centred) * 1.41421356;   // 1 in the corners
                hdrColor *= 1.0 - uVignette * smoothstep(uVignetteRadius, 1.0, edge);
            }

            vec3 mapped;
            if (uDisplayReferred != 0) {
                // The scene's values are display colours already (2D): clipped, then the exact sRGB encoding, so an
                // image's pixels come out as they were. The gamma setting still shifts it away from 2.2 if changed.
                vec3 c = clamp(hdrColor, 0.0, 1.0);
                mapped = mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
                if (abs(uGamma - 2.2) > 0.001) mapped = pow(mapped, vec3(2.2 / uGamma));
            } else {
                if (uFilmicEnabled) {
                    vec3 whiteScale = vec3(1.0) / FilmicCurve(vec3(uW));
                    mapped = FilmicCurve(hdrColor) * whiteScale;
                } else {
                    mapped = hdrColor / (hdrColor + vec3(1.0));
                }
                mapped = pow(clamp(mapped, 0.0, 1.0), vec3(1.0 / uGamma));
            }

            // Display space, what image editors export. The lookup aims at texel centres.
            if (uLutStrength > 0.0)
                mapped = mix(mapped, texture(uLutTex, mapped * ((uLutSize - 1.0) / uLutSize) + 0.5 / uLutSize).rgb, uLutStrength);

            if (uGrain > 0.0) {
                // Least in the highlights, like film.
                float lum = dot(mapped, vec3(0.299, 0.587, 0.114));
                mapped += (Hash(gl_FragCoord.xy + uGrainSeed) - 0.5) * uGrain * 0.15 * (1.0 - 0.7 * lum);
            }
            FragColor = vec4(mapped, 1.0);
        }
    )GLSL";
}

void Tonemapper::Init()
{
    m_pipe = PassUtils::BuildFullscreen("tonemap", kFrag, rhi::Format::RGBA8);
}

void Tonemapper::Release()
{
    rhi::Release(m_pipe);
    rhi::Release(m_lut);
    m_lutName.clear();
}

rhi::Texture Tonemapper::Lut(const std::string& asset)
{
    if (asset == m_lutName) return m_lut;
    rhi::Release(m_lut);
    m_lutName = asset;   // also if it fails: not retried (and logged) every frame
    if (asset.empty()) return {};

    auto blob = AssetManager::instance().loadAsset<BlobData>(asset);
    if (!blob || !blob->bytes || blob->bytes->empty()) {
        Debug::Error("Tonemapper") << "LUT '" << asset << "' not found; is it listed in the scene's .ntfg?\n";
        if (blob) AssetManager::instance().unloadAsset<BlobData>(asset);
        return {};
    }
    int w = 0, h = 0, comp = 0;
    stbi_uc* px = stbi_load_from_memory(blob->bytes->data(), static_cast<int>(blob->bytes->size()), &w, &h, &comp, 4);
    AssetManager::instance().unloadAsset<BlobData>(asset);
    if (!px || w != h * h || h < 2 || h > 64) {
        Debug::Error("Tonemapper") << "LUT '" << asset << "' is " << w << "x" << h
            << "; it must be a strip of N slices of NxN (N*N x N, up to 64), blue growing to the right\n";
        if (px) stbi_image_free(px);
        return {};
    }

    rhi::TextureDesc d;
    d.type = rhi::TextureType::Tex3D;
    d.format = rhi::Format::RGBA8;
    d.width = d.height = d.depth = h;
    d.sampler = rhi::SamplerDesc::LinearClamp();
    d.debugName = "ColorLUT";
    m_lut = rhi::D().CreateTexture(d);
    std::vector<stbi_uc> slice(static_cast<size_t>(h) * h * 4);
    for (int b = 0; b < h; ++b) {
        for (int g = 0; g < h; ++g)   // red to the right, green downwards
            std::copy_n(px + (static_cast<size_t>(g) * w + b * h) * 4, h * 4, slice.data() + static_cast<size_t>(g) * h * 4);
        rhi::D().UploadTexture(m_lut, 0, b, 0, 0, h, h, rhi::PixelFormat::RGBA8, slice.data());
    }
    stbi_image_free(px);
    m_lutSize = h;
    return m_lut;
}

void Tonemapper::Execute(const FrameContext& ctx, const PostProcessComponent& post, rhi::Texture bloom, float bloomStrength,
    rhi::Texture exposure, rhi::Texture target)
{
    const auto& rs = RenderSettings::instance();
    const rhi::Texture lut = Lut(post.lut);

    Constants c{};
    c.bloomStrength = bloom ? bloomStrength : 0.0f;
    c.exposure = rs.getExposure() * std::exp2(post.exposureCompensation);
    c.gamma = rs.getGamma();
    c.A = rs.getFilmicShoulder();
    c.B = rs.getFilmicLinearStrength();
    c.C = rs.getFilmicLinearAngle();
    c.D = rs.getFilmicToeStrength();
    c.E = rs.getFilmicToeNumerator();
    c.F = rs.getFilmicToeDenominator();
    c.W = rs.getFilmicLinearWhite();
    c.filmic = rs.getFilmicEnabled() ? 1 : 0;
    c.autoExposure = exposure ? 1 : 0;
    c.tint = post.tint;
    c.saturation = post.saturation;
    c.contrast = post.contrast;
    c.vignette = post.vignette;
    c.vignetteRadius = glm::clamp(post.vignetteRadius, 0.0f, 0.99f);
    c.grain = post.grain;
    c.aberration = post.chromaticAberration;
    c.lutStrength = lut ? post.lutStrength : 0.0f;
    c.lutSize = static_cast<float>(std::max(m_lutSize, 1));
    c.grainSeed = static_cast<float>(ctx.frame % 256) * 17.0f;
    c.displayReferred = post.displayReferred ? 1 : 0;

    using E = rhi::BindEntry;
    PassUtils::Fullscreen(ctx.quad, "Tonemap", target, m_pipe,
        { E::Tex(0, ctx.color), E::Tex(1, bloom), E::Tex(2, exposure), E::Tex(3, lut) }, c);
}
