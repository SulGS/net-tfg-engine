#include "MotionBlur.hpp"
#include <algorithm>

namespace
{
    struct RadiusConstants { float exposureScale, maxRadius; glm::ivec2 size; };
    struct TileConstants { int32_t tile; float pad[3]; };
    struct GatherConstants { int32_t depthScale, tile, samples, pad; glm::ivec2 renderSize; glm::ivec2 pad2; };

    // VelocityPass's result, scaled from "per frame" to the configured shutter time so the blur length doesn't depend on
    // the FPS.
    const char* const kRadiusFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec2 FragRadius;

        layout(set = 1, binding = 0) uniform sampler2D uVelocityTex;   // UV displacement since the last frame, at the render resolution
        layout(set = 2, binding = 0, std140) uniform Pass {
            float uExposureScale;   // shutter time / this frame's duration
            float uMaxRadius;       // pixels (= tile size)
            ivec2 uSize;            // of the image being blurred
        };

        void main()
        {
            vec2  motion = texelFetch(uVelocityTex, ivec2(gl_FragCoord.xy) * textureSize(uVelocityTex, 0) / uSize, 0).xy;
            vec2  radius = motion * vec2(uSize) * (0.5 * uExposureScale);
            float len    = length(radius);
            if (len > uMaxRadius) radius *= uMaxRadius / len;
            FragRadius = radius;
        }
    )GLSL";

    const char* const kTileMaxFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec2 FragMax;
        layout(set = 1, binding = 0) uniform sampler2D uVelocityTex;
        layout(set = 2, binding = 0, std140) uniform Pass {
            int uTile;
        };

        void main()
        {
            ivec2 size = textureSize(uVelocityTex, 0);
            ivec2 base = ivec2(gl_FragCoord.xy) * uTile;
            ivec2 end  = min(base + ivec2(uTile), size);

            vec2  best = vec2(0.0);
            float bestLen2 = 0.0;
            for (int y = base.y; y < end.y; ++y)
            for (int x = base.x; x < end.x; ++x)
            {
                vec2  v = texelFetch(uVelocityTex, ivec2(x, y), 0).xy;
                float l = dot(v, v);
                if (l > bestLen2) { bestLen2 = l; best = v; }
            }
            FragMax = best;
        }
    )GLSL";

    const char* const kNeighborMaxFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec2 FragMax;
        layout(set = 1, binding = 0) uniform sampler2D uTileMaxTex;

        void main()
        {
            ivec2 size = textureSize(uTileMaxTex, 0);
            ivec2 t    = ivec2(gl_FragCoord.xy);

            vec2  best = vec2(0.0);
            float bestLen2 = 0.0;
            for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                vec2  v = texelFetch(uTileMaxTex, clamp(t + ivec2(x, y), ivec2(0), size - 1), 0).xy;
                float l = dot(v, v);
                if (l > bestLen2) { bestLen2 = l; best = v; }
            }
            FragMax = best;
        }
    )GLSL";

    const char* const kGatherFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;

        layout(set = 1, binding = 0) uniform sampler2D uSourceTex;       // copy of the HDR scene
        layout(set = 1, binding = 1) uniform sampler2D uVelocityTex;     // full-res blur radius (px)
        layout(set = 1, binding = 2) uniform sampler2D uNeighborMaxTex;  // per tile: largest radius that can reach it
        layout(set = 1, binding = 3) uniform sampler2D uLinearDepthTex;  // view-space Z, background = -1e6, at the render resolution / uDepthScale
        layout(set = 2, binding = 0, std140) uniform Pass {
            int uDepthScale;   // its resolution divisor
            int uTile;
            int uSamples;
            int uUnused;
            ivec2 uRenderSize;   // the scene's; the image may already be larger
        };

        // Depth range (world units) over which "in front" / "behind" blend instead of switching hard.
        const float kSoftZ = 1.0;

        float Dist(ivec2 p)
        {
            ivec2 depthSize = textureSize(uLinearDepthTex, 0);
            return -texelFetch(uLinearDepthTex, min(p * uRenderSize / textureSize(uSourceTex, 0) / uDepthScale, depthSize - 1), 0).r;
        }

        // 1 when a is closer to the camera than (or level with) b.
        float Closer(float a, float b) { return clamp(1.0 - (a - b) / kSoftZ, 0.0, 1.0); }
        // Does a blur of radius r starting at one point reach a point dist pixels away?
        float Cone(float dist, float r)     { return clamp(1.0 - dist / r, 0.0, 1.0); }
        float Cylinder(float dist, float r) { return 1.0 - smoothstep(0.95 * r, 1.05 * r, dist); }

        void main()
        {
            ivec2 X    = ivec2(gl_FragCoord.xy);
            ivec2 size = textureSize(uSourceTex, 0);

            vec2 vn = texelFetch(uNeighborMaxTex, X / uTile, 0).xy;
            if (dot(vn, vn) < 0.25) discard; // nothing moves near here: the scene is already right

            vec2  vX    = texelFetch(uVelocityTex, X, 0).xy;
            float rX    = max(length(vX), 0.5);
            float zX    = Dist(X);
            vec2  pX    = vec2(X) + 0.5;
            vec2  invSz = 1.0 / vec2(size);

            // The pixel itself, weighted so a sharp (slow) pixel keeps most of its own colour.
            float wsum = 1.0 / rX;
            vec4  sum  = texture(uSourceTex, pX * invSz) * wsum;

            // Per-pixel jitter of the sample positions: banding becomes fine noise.
            float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;

            for (int i = 0; i < uSamples; ++i)
            {
                float t    = mix(-1.0, 1.0, (float(i) + 1.0 + jitter) / (float(uSamples) + 1.0));
                vec2  pY   = pX + vn * t;
                ivec2 Y    = clamp(ivec2(pY), ivec2(0), size - 1);
                float dist = length(vn * t);

                float rY = max(length(texelFetch(uVelocityTex, Y, 0).xy), 0.5);
                float zY = Dist(Y);

                // Y in front and blurred over X | Y behind, seen through X's own blur | both blurred together.
                float a = Closer(zY, zX) * Cone(dist, rY)
                        + Closer(zX, zY) * Cone(dist, rX)
                        + Cylinder(dist, rY) * Cylinder(dist, rX) * 2.0;

                sum  += texture(uSourceTex, pY * invSz) * a;
                wsum += a;
            }

            FragColor = vec4((sum / wsum).rgb, 1.0);
        }
    )GLSL";
}

void MotionBlur::Init()
{
    m_radiusPipe = PassUtils::BuildFullscreen("mbRadius", kRadiusFrag, rhi::Format::RG16F);
    m_tileMaxPipe = PassUtils::BuildFullscreen("mbTileMax", kTileMaxFrag, rhi::Format::RG16F);
    m_neighborMaxPipe = PassUtils::BuildFullscreen("mbNeighborMax", kNeighborMaxFrag, rhi::Format::RG16F);
    m_gatherPipe = PassUtils::BuildFullscreen("mbGather", kGatherFrag, rhi::Format::RGBA16F);
}

void MotionBlur::ReleaseTargets()
{
    for (rhi::Texture* t : { &m_radius, &m_tileMax, &m_neighborMax, &m_source }) rhi::Release(*t);
}

void MotionBlur::Release()
{
    ReleaseTargets();
    for (rhi::Pipeline* p : { &m_radiusPipe, &m_tileMaxPipe, &m_neighborMaxPipe, &m_gatherPipe }) rhi::Release(*p);
}

void MotionBlur::Execute(const FrameContext& ctx, rhi::Texture linearDepth, int depthScale, float strength, int samples)
{
    // First frame or a cut: no previous camera to compare with. Strength 0: nothing to blur.
    if (!m_radiusPipe || !m_tileMaxPipe || !m_neighborMaxPipe || !m_gatherPipe) return;
    if (!ctx.historyValid || !ctx.velocity || !linearDepth || strength <= 0.0f) return;
    using E = rhi::BindEntry;

    // The tile is also the longest blur, so it follows the resolution (~same look at 1080p and 4K).
    const glm::ivec2 size = PassUtils::SizeOf(ctx.color);
    const int tile = std::clamp(size.y / 64, 8, 40);
    const glm::ivec2 tiles = glm::max((size + tile - 1) / tile, glm::ivec2(1));
    PassUtils::EnsureTarget(m_radius, rhi::Format::RG16F, size.x, size.y, rhi::Filter::Nearest, "Motion blur radius");
    PassUtils::EnsureTarget(m_tileMax, rhi::Format::RG16F, tiles.x, tiles.y, rhi::Filter::Nearest, "Motion blur tile max");
    PassUtils::EnsureTarget(m_neighborMax, rhi::Format::RG16F, tiles.x, tiles.y, rhi::Filter::Nearest, "Motion blur neighbour max");
    // Bilinear: the gather samples it at fractional positions along the blur.
    PassUtils::EnsureTarget(m_source, rhi::Format::RGBA16F, size.x, size.y, rhi::Filter::Linear, "Motion blur source");

    // Shutter open for strength x a 60 FPS frame; expressed relative to this frame so the blur length is the same at any
    // frame rate.
    RadiusConstants r{};
    r.exposureScale = strength / 60.0f / std::max(ctx.deltaTime, 1e-4f);
    r.maxRadius = static_cast<float>(tile);
    r.size = size;
    PassUtils::Fullscreen(ctx.quad, "BlurRadius", m_radius, m_radiusPipe, { E::Tex(0, ctx.velocity) }, r);

    // Largest radius per tile, then over each tile's 3x3 neighbourhood: any blur that can reach a pixel starts at most one
    // tile away. (The second has no parameters of its own.)
    TileConstants t{};
    t.tile = tile;
    PassUtils::Fullscreen(ctx.quad, "BlurTileMax", m_tileMax, m_tileMaxPipe, { E::Tex(0, m_radius) }, t);
    PassUtils::Fullscreen(ctx.quad, "BlurNeighborMax", m_neighborMax, m_neighborMaxPipe, { E::Tex(0, m_tileMax) }, t);

    // The gather reads a copy of the scene while writing into it, only where something near moves.
    rhi::D().CopyTexture(ctx.color, 0, 0, 0, 0, m_source, 0, 0, 0, 0, size.x, size.y);
    GatherConstants g{};
    g.depthScale = depthScale;
    g.tile = tile;
    g.samples = samples;
    g.renderSize = ctx.size;
    PassUtils::Fullscreen(ctx.quad, "BlurGather", ctx.color, m_gatherPipe,
        { E::Tex(0, m_source), E::Tex(1, m_radius), E::Tex(2, m_neighborMax), E::Tex(3, linearDepth) }, g, rhi::LoadOp::Load);
}
