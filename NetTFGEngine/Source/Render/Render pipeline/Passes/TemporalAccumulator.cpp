#include "TemporalAccumulator.hpp"

namespace
{
    struct Constants { int32_t scale, historyValid; float pad[2]; };

    const char* const kCommon = R"GLSL(
        layout(set = 1, binding = 0) uniform sampler2D uInputTex;
        layout(set = 1, binding = 1) uniform sampler2D uHistoryTex;       // linear filtering
        layout(set = 1, binding = 2) uniform sampler2D uVelocityTex;      // full resolution
        layout(set = 1, binding = 3) uniform sampler2D uLinearDepthTex;   // view-space Z at the input's resolution
        layout(set = 2, binding = 0, std140) uniform Pass { int uScale; int uHistoryValid; };

        // Where this pixel was. False: outside the image, or there is no previous one.
        bool Previous(ivec2 px, ivec2 size, out vec2 uv)
        {
            ivec2 full = textureSize(uVelocityTex, 0);
            vec2 velocity = texelFetch(uVelocityTex, min(px * uScale, full - 1), 0).xy;
            uv = (vec2(px) + 0.5) / vec2(size) - velocity;
            return uHistoryValid != 0 && all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
        }
    )GLSL";

    const char* const kScalar = R"GLSL(
        vec2 Evaluate(ivec2 px)   // value, view depth
        {
            float now  = texelFetch(uInputTex, px, 0).r;
            float z    = -texelFetch(uLinearDepthTex, px, 0).r;
            vec2 result = vec2(now, min(z, 60000.0));
            vec2 uv;
            if (z > 1e5 || !Previous(px, textureSize(uInputTex, 0), uv)) return result;

            // How much the depth changes from one texel to the next here: a surface at a grazing angle changes a lot,
            // so the history texels around the point differ from it by that much while still being the same surface.
            ivec2 last = textureSize(uInputTex, 0) - 1;
            float slope = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                ivec2 q  = clamp(px + ivec2(i == 0 ? 1 : i == 1 ? -1 : 0, i == 2 ? 1 : i == 3 ? -1 : 0), ivec2(0), last);
                float zq = -texelFetch(uLinearDepthTex, q, 0).r;
                if (zq < 1e5) slope = max(slope, abs(zq - z));
            }
            // Same surface: within 1.5% + 2 cm (the camera or the thing moving towards the view in a frame), plus that slope
            // over the up to 1.5 texels between the point and a tap. Not the 5% + 2 cm it was (16 cm at 3 m): a limb
            // passes a few cm in front of the body, and in what it uncovers the history had the limb's occlusion.
            float tolerance = 0.015 * z + 0.02 + 1.5 * slope;

            // The 4 texels around, each only if it was the same surface: bilinear by hand, so an edge doesn't bleed.
            vec2  size = vec2(textureSize(uHistoryTex, 0));
            vec2  pos  = uv * size - 0.5;
            ivec2 p0   = ivec2(floor(pos));
            vec2  f    = pos - vec2(p0);
            float sum = 0.0, wsum = 0.0;
            for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
            {
                vec2  h = texelFetch(uHistoryTex, clamp(p0 + ivec2(x, y), ivec2(0), ivec2(size) - 1), 0).rg;
                float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
                w *= step(abs(h.g - z), tolerance);   // the camera and things hardly move in a frame
                sum += h.r * w; wsum += w;
            }
            // And only within what is around here now (as the colour one): the occlusion on a surface changes when what
            // occludes it moves (the gap between the legs sliding along a thigh), and what still gets past the depth test
            // (a limb touching the body) too; the old value would trail behind as dark streaks for the next ~10 frames.
            // No margin: the input is already blurred over the noise tile, any slack shows as faint streaks.
            float lo = now, hi = now;
            for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                float c = texelFetch(uInputTex, clamp(px + ivec2(x, y), ivec2(0), last), 0).r;
                lo = min(lo, c); hi = max(hi, c);
            }
            if (wsum > 0.05) result.r = mix(clamp(sum / wsum, lo, hi), now, 0.1);
            return result;
        }
    )GLSL";

    const char* const kColor = R"GLSL(
        layout(location = 0) out vec4 FragColor;
        void main()
        {
            ivec2 px   = ivec2(gl_FragCoord.xy);
            ivec2 size = textureSize(uInputTex, 0);
            vec4 now = texelFetch(uInputTex, px, 0);
            vec4 lo = now, hi = now, mean = vec4(0.0);
            for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                vec4 c = texelFetch(uInputTex, clamp(px + ivec2(x, y), ivec2(0), size - 1), 0);
                lo = min(lo, c); hi = max(hi, c); mean += c / 9.0;
            }
            FragColor = now;
            vec2 uv;
            if (!Previous(px, size, uv)) return;
            vec4 history = clamp(textureLod(uHistoryTex, uv, 0.0), lo, hi);
            if (any(isnan(history))) return;
            FragColor = mix(history, now, 0.12);
        }
    )GLSL";
}

void TemporalAccumulator::Init(Kind kind)
{
    m_kind = kind;
    const bool scalar = kind == Kind::Scalar;
    if (scalar) {
        const std::string body = std::string(kCommon) + kScalar;
        m_pipe = PassUtils::BuildFullscreen("accumulateScalar", PassUtils::AsFragment(body, "vec2"), rhi::Format::RG16F);
        if (rhi::D().Info().asyncCompute)
            m_computePipe = PassUtils::BuildCompute("accumulateScalarCompute", PassUtils::AsCompute(body, "rg16f"));
    } else {
        m_pipe = PassUtils::BuildFullscreen("accumulateColor", std::string("#version 450\n") + kCommon + kColor, rhi::Format::RGBA16F);
    }
}

void TemporalAccumulator::Release()
{
    ReleaseTargets();
    rhi::Release(m_pipe);
    rhi::Release(m_computePipe);
}

rhi::Texture TemporalAccumulator::Execute(const FrameContext& ctx, rhi::Texture input, rhi::Texture linearDepth, int scale)
{
    if (!m_pipe || !ctx.velocity || !input) return input;
    const glm::ivec2 size = PassUtils::SizeOf(input);
    const bool async = ctx.asyncCompute && m_computePipe;
    m_history.Ensure(PassUtils::AsyncTarget(m_kind == Kind::Scalar ? rhi::Format::RG16F : rhi::Format::RGBA16F, size,
        rhi::Filter::Linear, async, "Accumulated"));

    Constants c{};
    c.scale = scale;
    c.historyValid = m_history.CanReuse(ctx) ? 1 : 0;
    using E = rhi::BindEntry;
    PassUtils::FullscreenOrAsync(async, ctx.quad, "Accumulate", m_history.Current(), m_pipe, m_computePipe,
        { E::Tex(0, input), E::Tex(1, c.historyValid ? m_history.Previous() : ctx.white), E::Tex(2, ctx.velocity),
          E::Tex(3, linearDepth) }, c);
    return m_history.Advance(ctx);
}
