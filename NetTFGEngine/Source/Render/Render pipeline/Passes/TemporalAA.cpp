#include "TemporalAA.hpp"

namespace
{
    struct ResolveConstants { glm::vec2 jitter; int32_t historyValid, hasReactive; };
    struct SharpenConstants { float sharpness; float pad[3]; };
    struct NoConstants { glm::vec4 unused; };

    // Range-compressed so one very bright pixel doesn't dominate an average (Karis 2014): x / (1 + max).
    const char* const kCommon = R"GLSL(
        #version 450
        float Max3(vec3 c) { return max(c.r, max(c.g, c.b)); }
        vec3 Compress(vec3 c) { return c / (1.0 + Max3(c)); }
        vec3 Expand(vec3 c)   { return c / max(1.0 - Max3(c), 1e-4); }
        // Half-float overflow or a NaN upstream would stay in the history for ever.
        vec3 Safe(vec3 c) { return (any(isnan(c)) || any(isinf(c))) ? vec3(0.0) : clamp(c, vec3(0.0), vec3(60000.0)); }
    )GLSL";

    const char* const kReactiveFrag = R"GLSL(
        layout(location = 0) out float FragReactive;
        layout(set = 1, binding = 0) uniform sampler2D uBeforeTex;
        layout(set = 1, binding = 1) uniform sampler2D uAfterTex;

        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            vec3  d  = abs(Compress(Safe(texelFetch(uAfterTex, px, 0).rgb)) - Compress(Safe(texelFetch(uBeforeTex, px, 0).rgb)));
            float m  = Max3(d);
            if (m < 0.01) discard;
            FragReactive = clamp(m * 2.0, 0.0, 0.9);
        }
    )GLSL";

    const char* const kResolveFrag = R"GLSL(
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uColorTex;
        layout(set = 1, binding = 1) uniform sampler2D uHistoryTex;    // linear filtering
        layout(set = 1, binding = 2) uniform sampler2D uVelocityTex;
        layout(set = 1, binding = 3) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 4) uniform sampler2D uReactiveTex;
        layout(set = 2, binding = 0, std140) uniform Pass {
            vec2 uJitter;         // pixels
            int  uHistoryValid;
            int  uHasReactive;
        };

        vec3 ToYCoCg(vec3 c)   { return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * (c.r - c.b), 0.5 * c.g - 0.25 * (c.r + c.b)); }
        vec3 FromYCoCg(vec3 c) { float t = c.x - c.z; return vec3(t + c.y, c.x + c.z, t - c.y); }

        // Catmull-Rom in 5 bilinear taps (the corners of the 9-tap version, which weigh almost nothing, left out). A
        // plain bilinear read would blur the image a little more every frame it moves.
        vec3 HistoryAt(vec2 uv, vec2 size)
        {
            vec2 pos = uv * size;
            vec2 c   = floor(pos - 0.5) + 0.5;
            vec2 f   = pos - c;
            vec2 w0  = f * (-0.5 + f * (1.0 - 0.5 * f));
            vec2 w1  = 1.0 + f * f * (-2.5 + 1.5 * f);
            vec2 w2  = f * (0.5 + f * (2.0 - 1.5 * f));
            vec2 w3  = f * f * (-0.5 + 0.5 * f);
            vec2 w12 = w1 + w2;
            vec2 t0  = (c - 1.0) / size, t3 = (c + 2.0) / size, t12 = (c + w2 / w12) / size;

            vec4 sum = vec4(textureLod(uHistoryTex, vec2(t12.x, t0.y),  0.0).rgb, 1.0) * (w12.x * w0.y)
                     + vec4(textureLod(uHistoryTex, vec2(t0.x,  t12.y), 0.0).rgb, 1.0) * (w0.x  * w12.y)
                     + vec4(textureLod(uHistoryTex, vec2(t12.x, t12.y), 0.0).rgb, 1.0) * (w12.x * w12.y)
                     + vec4(textureLod(uHistoryTex, vec2(t3.x,  t12.y), 0.0).rgb, 1.0) * (w3.x  * w12.y)
                     + vec4(textureLod(uHistoryTex, vec2(t12.x, t3.y),  0.0).rgb, 1.0) * (w12.x * w3.y);
            return max(sum.rgb / sum.a, vec3(0.0));
        }

        void main()
        {
            ivec2 px   = ivec2(gl_FragCoord.xy);
            ivec2 size = textureSize(uColorTex, 0);

            // The 3x3 around the pixel: its colour range, the frame's own colour (each sample weighted by how near the
            // jitter left it to the pixel centre) and the nearest surface, whose velocity is used: an edge moves with
            // the object in front, so its smoothed pixels have to follow that one.
            vec3  mean = vec3(0.0), sq = vec3(0.0), lo = vec3(1e9), hi = vec3(-1e9);
            vec4  current = vec4(0.0);
            float nearest = 2.0;
            ivec2 nearestPx = px;
            float reactive = 0.0;
            for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                ivec2 o = ivec2(x, y);
                ivec2 q = clamp(px + o, ivec2(0), size - 1);
                vec3  c = ToYCoCg(Compress(Safe(texelFetch(uColorTex, q, 0).rgb)));
                mean += c; sq += c * c;
                lo = min(lo, c); hi = max(hi, c);
                vec2  d = vec2(o) - uJitter;
                current += vec4(c, 1.0) * exp(-2.29 * dot(d, d));   // gaussian fit of Blackman-Harris 3.3
                float z = texelFetch(uDepthTex, q, 0).r;
                if (z < nearest) { nearest = z; nearestPx = q; }
                if (uHasReactive != 0) reactive = max(reactive, texelFetch(uReactiveTex, q, 0).r);
            }
            vec3 cur = current.rgb / current.a;

            vec2 velocity = texelFetch(uVelocityTex, nearestPx, 0).xy;
            vec2 uv       = (vec2(px) + 0.5) / vec2(size);
            vec2 prevUV   = uv - velocity;
            bool inside   = all(greaterThanEqual(prevUV, vec2(0.0))) && all(lessThanEqual(prevUV, vec2(1.0)));
            if (uHistoryValid == 0 || !inside) { FragColor = vec4(Expand(FromYCoCg(cur)), 1.0); return; }

            vec3 history = ToYCoCg(Compress(Safe(HistoryAt(prevUV, vec2(size)))));

            // Limited to the mean +- a few deviations of the neighbourhood (Salvi 2016), tighter than its min/max, which
            // a single outlier opens wide. A still pixel gets more room: there the history is surely the same surface,
            // and cutting it makes thin details flicker as the jitter finds and loses them.
            mean /= 9.0;
            vec3  sigma  = sqrt(max(sq / 9.0 - mean * mean, vec3(0.0)));
            float speed  = length(velocity * vec2(size));
            float gamma  = mix(1.75, 1.0, clamp(speed * 0.5, 0.0, 1.0));
            vec3  boxLo  = max(lo, mean - gamma * sigma), boxHi = min(hi, mean + gamma * sigma);
            vec3  centre = 0.5 * (boxLo + boxHi), extent = 0.5 * (boxHi - boxLo) + 1e-4;
            vec3  offset = history - centre;
            float m      = Max3(abs(offset) / extent);
            if (m > 1.0) history = centre + offset / m;

            // New frame's share. Moving pixels take more: their history has been resampled and is softer.
            float alpha = mix(0.06, 0.12, clamp(speed * 0.25, 0.0, 1.0));
            alpha = max(alpha, reactive * 0.6);

            FragColor = vec4(Expand(FromYCoCg(mix(history, cur, alpha))), 1.0);
        }
    )GLSL";

    // Into the scene, sharpened: the difference with the 4 neighbours, limited to their range so it can't ring. The
    // history itself stays unsharpened, or the effect would build up frame after frame.
    const char* const kSharpenFrag = R"GLSL(
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uResolvedTex;
        layout(set = 2, binding = 0, std140) uniform Pass { float uSharpness; };

        void main()
        {
            ivec2 px   = ivec2(gl_FragCoord.xy);
            ivec2 last = textureSize(uResolvedTex, 0) - 1;
            vec3  c = texelFetch(uResolvedTex, px, 0).rgb;
            if (uSharpness <= 0.0) { FragColor = vec4(c, 1.0); return; }
            vec3 e = Compress(c);
            vec3 a = Compress(texelFetch(uResolvedTex, min(px + ivec2(1, 0), last), 0).rgb);
            vec3 b = Compress(texelFetch(uResolvedTex, max(px - ivec2(1, 0), ivec2(0)), 0).rgb);
            vec3 f = Compress(texelFetch(uResolvedTex, min(px + ivec2(0, 1), last), 0).rgb);
            vec3 g = Compress(texelFetch(uResolvedTex, max(px - ivec2(0, 1), ivec2(0)), 0).rgb);
            vec3 lo = min(e, min(min(a, b), min(f, g))), hi = max(e, max(max(a, b), max(f, g)));
            FragColor = vec4(Expand(clamp(e + (e - 0.25 * (a + b + f + g)) * uSharpness, lo, hi)), 1.0);
        }
    )GLSL";
}

void TemporalAA::Init()
{
    rhi::RenderState keepMax;   // a pixel touched by two steps keeps the stronger mark
    keepMax.blend = true;
    keepMax.srcRGB = keepMax.dstRGB = keepMax.srcAlpha = keepMax.dstAlpha = rhi::BlendFactor::One;
    keepMax.blendOp = rhi::BlendOp::Max;
    m_reactivePipe = PassUtils::BuildFullscreen("taaReactive", std::string(kCommon) + kReactiveFrag, rhi::Format::R8, keepMax);
    m_resolvePipe = PassUtils::BuildFullscreen("taaResolve", std::string(kCommon) + kResolveFrag, rhi::Format::RGBA16F);
    m_sharpenPipe = PassUtils::BuildFullscreen("taaSharpen", std::string(kCommon) + kSharpenFrag, rhi::Format::RGBA16F);
}

void TemporalAA::ReleaseTargets()
{
    m_history.Release();
    rhi::Release(m_before);
    rhi::Release(m_reactive);
    m_anyReactive = false;
}

void TemporalAA::Release()
{
    ReleaseTargets();
    rhi::Release(m_reactivePipe);
    rhi::Release(m_resolvePipe);
    rhi::Release(m_sharpenPipe);
}

glm::vec2 TemporalAA::JitterFor(uint64_t frame)
{
    auto halton = [](uint32_t i, uint32_t base) {
        float f = 1.0f, r = 0.0f;
        for (; i > 0; i /= base) { f /= float(base); r += f * float(i % base); }
        return r;
    };
    const uint32_t i = static_cast<uint32_t>(frame % 8) + 1;
    return glm::vec2(halton(i, 2), halton(i, 3)) - 0.5f;
}

void TemporalAA::BeginReactive(const FrameContext& ctx)
{
    if (m_reactiveFrame != ctx.frame) {
        m_reactiveFrame = ctx.frame;
        m_anyReactive = false;
    }
    PassUtils::EnsureTarget(m_before, rhi::Format::RGBA16F, ctx.size.x, ctx.size.y, rhi::Filter::Nearest, "TAA before");
    rhi::D().CopyTexture(ctx.color, 0, 0, 0, 0, m_before, 0, 0, 0, 0, ctx.size.x, ctx.size.y);
}

void TemporalAA::EndReactive(const FrameContext& ctx, bool drew)
{
    if (!drew || !m_reactivePipe) return;
    PassUtils::EnsureTarget(m_reactive, rhi::Format::R8, ctx.size.x, ctx.size.y, rhi::Filter::Nearest, "TAA reactive");
    PassUtils::Fullscreen(ctx.quad, "TAA reactive", m_reactive, m_reactivePipe,
        { rhi::BindEntry::Tex(0, m_before), rhi::BindEntry::Tex(1, ctx.color) }, NoConstants{},
        m_anyReactive ? rhi::LoadOp::Load : rhi::LoadOp::Clear);
    m_anyReactive = true;
}

void TemporalAA::Execute(const FrameContext& ctx, float sharpness)
{
    if (!m_resolvePipe || !m_sharpenPipe || !ctx.velocity) return;
    using E = rhi::BindEntry;
    m_history.Ensure(rhi::Format::RGBA16F, ctx.size.x, ctx.size.y, rhi::Filter::Linear, "TAA history");

    const bool reactive = m_anyReactive && m_reactiveFrame == ctx.frame;
    ResolveConstants c{};
    c.jitter = ctx.jitter;
    c.historyValid = m_history.CanReuse(ctx) ? 1 : 0;
    c.hasReactive = reactive ? 1 : 0;
    PassUtils::Fullscreen(ctx.quad, "TAA resolve", m_history.Current(), m_resolvePipe,
        { E::Tex(0, ctx.color), E::Tex(1, c.historyValid ? m_history.Previous() : ctx.white), E::Tex(2, ctx.velocity),
          E::Tex(3, ctx.depth), E::Tex(4, reactive ? m_reactive : ctx.white) }, c);
    const rhi::Texture resolved = m_history.Advance(ctx);

    SharpenConstants s{};
    s.sharpness = sharpness;
    PassUtils::Fullscreen(ctx.quad, "TAA sharpen", ctx.color, m_sharpenPipe, { E::Tex(0, resolved) }, s);
}
