#include "ScreenSpaceGI.hpp"
#include "HiZPyramid.hpp"
#include <algorithm>

namespace
{
    struct CopyConstants { float maxLuminance; float pad[3]; };
    struct TraceConstants {
        glm::mat4 projection, invProjection;
        int32_t rays, iterations; float maxDistance, thickness;
        uint32_t frame; float pad[3];
    };
    struct AccumulateConstants { int32_t historyValid; float pad[3]; };
    struct BlurConstants { int32_t spread; float pixelAngle; float pad[2]; };
    struct CompositeConstants { glm::vec4 zRow; float intensity; float pad[3]; };

    // The scene at a quarter: a ray brings the light of a patch, not of a pixel, and bright spots stop being lottery prizes.
    const char* const kCopyFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uSceneTex;
        layout(set = 2, binding = 0, std140) uniform Pass { float uMaxLuminance; };
        void main()
        {
            vec2 texel = 1.0 / vec2(textureSize(uSceneTex, 0));
            vec3 sum = vec3(0.0);
            for (int i = 0; i < 4; ++i)
            {
                vec3 c = textureLod(uSceneTex, vUV + texel * (vec2(i & 1, i >> 1) * 2.0 - 1.0), 0.0).rgb;
                if (any(isnan(c)) || any(isinf(c))) c = vec3(0.0);
                c = max(c, vec3(0.0));
                float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
                sum += c * min(1.0, uMaxLuminance / max(lum, 1e-4));
            }
            FragColor = vec4(sum * 0.25, 1.0);
        }
    )GLSL";

    const char* const kTraceHead = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;   // light, distance of the surface
        layout(set = 1, binding = 0) uniform sampler2D uSceneTex;
        layout(set = 1, binding = 1) uniform sampler2D uDepthTex;    // GBuffer
        layout(set = 1, binding = 2) uniform sampler2D uNormalTex;   // GBuffer, view space
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uProjection, uInvProjection;
            int   uRays, uIterations;
            float uMaxDistance, uThickness;
            uint  uFrame;
        };
        #define HIZ_BINDING 3
        #define HIZ_CELL 2
        float HiZFine(ivec2 cell);
    )GLSL";
    const char* const kTraceBody = R"GLSL(
        float HiZFine(ivec2 cell) { return texelFetch(uHiZTex, cell, 0).r; }

        uint Hash(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ (x >> 16); }

        void main()
        {
            ivec2 full = textureSize(uDepthTex, 0);
            ivec2 px   = min(ivec2(gl_FragCoord.xy) * 2, full - 1);
            float d    = texelFetch(uDepthTex, px, 0).r;
            if (d >= 1.0) { FragColor = vec4(0.0, 0.0, 0.0, 60000.0); return; }
            vec4 p = uInvProjection * vec4((vec2(px) + 0.5) / vec2(full) * 2.0 - 1.0, d, 1.0);
            vec3 P = p.xyz / p.w;
            vec3 N = normalize(texelFetch(uNormalTex, px, 0).xyz);
            vec3 T = normalize(cross(abs(N.z) < 0.99 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0), N));
            vec3 B = cross(N, T);
            vec3 origin = P + N * max(0.02, 0.004 * -P.z);

            // A random start per pixel, then a low-discrepancy sequence over rays and frames.
            uint seed = Hash(uint(gl_FragCoord.x) + (uint(gl_FragCoord.y) << 16));
            vec2 start = vec2(seed & 0xffffu, seed >> 16) / 65536.0;

            vec3 sum = vec3(0.0);
            for (int i = 0; i < uRays; ++i)
            {
                uint n = uFrame * uint(uRays) + uint(i);
                vec2 u = fract(start + vec2(0.75487766, 0.56984029) * float(n & 1023u));
                float r = sqrt(u.x), phi = u.y * 6.28318531;   // cosine-weighted: the diffuse reflection's own weight
                vec3 dir = T * (r * cos(phi)) + B * (r * sin(phi)) + N * sqrt(max(0.0, 1.0 - u.x));
                float t;
                if (!HiZTrace(origin, dir, uMaxDistance, uThickness, uIterations, vec2(full), t)) continue;
                vec4 c  = uProjection * vec4(origin + dir * t, 1.0);
                vec2 uv = c.xy / c.w * 0.5 + 0.5;
                // The side of it that we see must be the one the ray meets.
                if (dot(textureLod(uNormalTex, uv, 0.0).xyz, dir) > 0.0) continue;
                vec2 edge = smoothstep(0.0, 0.05, uv) * (1.0 - smoothstep(0.95, 1.0, uv));
                sum += textureLod(uSceneTex, uv, 0.0).rgb * edge.x * edge.y * (1.0 - smoothstep(0.7, 1.0, t / uMaxDistance));
            }
            sum /= float(uRays);
            FragColor = vec4(any(isnan(sum)) ? vec3(0.0) : sum, min(-P.z, 60000.0));
        }
    )GLSL";

    const char* const kAccumulateFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uTraceTex;
        layout(set = 1, binding = 1) uniform sampler2D uHistoryTex;
        layout(set = 1, binding = 2) uniform sampler2D uVelocityTex;   // full resolution
        layout(set = 2, binding = 0, std140) uniform Pass { int uHistoryValid; };
        void main()
        {
            ivec2 px   = ivec2(gl_FragCoord.xy);
            ivec2 size = textureSize(uTraceTex, 0);
            vec4  now  = texelFetch(uTraceTex, px, 0);

            // What the pixels around say now: the start where there is no history, and the limit of what it can say.
            vec3 mean = vec3(0.0), square = vec3(0.0);
            float count = 0.0;
            for (int y = -2; y <= 2; ++y)
            for (int x = -2; x <= 2; ++x)
            {
                vec4 c = texelFetch(uTraceTex, clamp(px + ivec2(x, y), ivec2(0), size - 1), 0);
                if (abs(c.a - now.a) > 0.05 * now.a + 0.05) continue;
                mean += c.rgb; square += c.rgb * c.rgb; count += 1.0;
            }
            mean /= count;
            vec3 deviation = sqrt(max(square / count - mean * mean, vec3(0.0)));
            FragColor = vec4(mean, now.a);

            vec2 uv = (vec2(px) + 0.5) / vec2(size) - texelFetch(uVelocityTex, min(px * 2, textureSize(uVelocityTex, 0) - 1), 0).xy;
            if (uHistoryValid == 0 || now.a > 5e4 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return;
            vec2  pos = uv * vec2(size) - 0.5;
            ivec2 p0  = ivec2(floor(pos));
            vec2  f   = pos - vec2(p0);
            vec3  sum = vec3(0.0);
            float wsum = 0.0;
            for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
            {
                vec4  h = texelFetch(uHistoryTex, clamp(p0 + ivec2(x, y), ivec2(0), size - 1), 0);
                float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
                w *= step(abs(h.a - now.a), 0.05 * now.a + 0.05);
                sum += h.rgb * w; wsum += w;
            }
            if (wsum < 0.05) return;
            vec3 history = clamp(sum / wsum, mean - 1.5 * deviation, mean + 1.5 * deviation);
            FragColor.rgb = mix(history, now.rgb, 0.06);
        }
    )GLSL";

    const char* const kBlurFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uLightTex;
        layout(set = 1, binding = 1) uniform sampler2D uNormalTex;   // full resolution
        layout(set = 2, binding = 0, std140) uniform Pass { int uSpread; float uPixelAngle; };
        void main()
        {
            ivec2 px   = ivec2(gl_FragCoord.xy);
            ivec2 size = textureSize(uLightTex, 0), last = textureSize(uNormalTex, 0) - 1;
            vec4  c    = texelFetch(uLightTex, px, 0);
            if (c.a > 5e4) { FragColor = c; return; }
            vec3  n    = normalize(texelFetch(uNormalTex, min(px * 2, last), 0).xyz);
            float tilt = max(abs(n.z), 0.1);
            const float kW[3] = float[](0.375, 0.25, 0.0625);
            vec3  sum  = c.rgb * kW[0] * kW[0];
            float wsum = kW[0] * kW[0];
            for (int y = -2; y <= 2; ++y)
            for (int x = -2; x <= 2; ++x)
            {
                ivec2 q = px + ivec2(x, y) * uSpread;
                if ((x == 0 && y == 0) || any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, size))) continue;
                vec4  s = texelFetch(uLightTex, q, 0);
                // As much depth as the tilted surface itself would change over those pixels, and some more.
                float room = (length(vec2(x, y)) * float(uSpread) * uPixelAngle * 2.0 / tilt + 0.01) * c.a;
                float w = kW[abs(x)] * kW[abs(y)] * exp(-abs(s.a - c.a) / room);
                w *= pow(max(dot(n, normalize(texelFetch(uNormalTex, min(q * 2, last), 0).xyz)), 1e-3), 16.0);
                if (s.a > 5e4) continue;
                sum += s.rgb * w; wsum += w;
            }
            FragColor = vec4(sum / wsum, c.a);
        }
    )GLSL";

    const char* const kCompositeFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uLightTex;
        layout(set = 1, binding = 1) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 2) uniform sampler2D uAlbedoTex;
        layout(set = 1, binding = 3) uniform sampler2D uMaterialTex;
        layout(set = 2, binding = 0, std140) uniform Pass { vec4 uZRow; float uIntensity; };
        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            float d  = texelFetch(uDepthTex, px, 0).r;
            if (d >= 1.0) discard;
            float z = -(uZRow.x * d + uZRow.y) / (uZRow.z * d + uZRow.w);

            // Half pixel h stands for full pixel 2h: bilinear between the four around, each if it is the same surface.
            ivec2 size = textureSize(uLightTex, 0);
            vec2  pos = vec2(px) * 0.5;
            ivec2 p0  = ivec2(pos);
            vec2  f   = pos - vec2(p0);
            vec3  sum = vec3(0.0);
            float wsum = 0.0;
            for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
            {
                vec4  s = texelFetch(uLightTex, min(p0 + ivec2(x, y), size - 1), 0);
                float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
                w *= max(0.0, 1.0 - abs(s.a - z) / (0.02 * z + 0.1)) + 1e-4;
                sum += s.rgb * w; wsum += w;
            }
            // Only the diffuse part: metals have none.
            vec3 albedo = texelFetch(uAlbedoTex, px, 0).rgb * (1.0 - texelFetch(uMaterialTex, px, 0).r);
            FragColor = vec4(sum / wsum * albedo * uIntensity, 0.0);
        }
    )GLSL";
}

void ScreenSpaceGI::Init()
{
    if (!rhi::D().Info().storageFormats) return;   // no pyramid to trace
    m_copyPipe = PassUtils::BuildFullscreen("ssgiCopy", kCopyFrag, rhi::Format::RGBA16F);
    m_tracePipe = PassUtils::BuildFullscreen("ssgi", std::string(kTraceHead) + HiZPyramid::TraceSource + kTraceBody, rhi::Format::RGBA16F);
    m_accumulatePipe = PassUtils::BuildFullscreen("ssgiAccumulate", kAccumulateFrag, rhi::Format::RGBA16F);
    m_blurPipe = PassUtils::BuildFullscreen("ssgiBlur", kBlurFrag, rhi::Format::RGBA16F);
    rhi::RenderState add;
    add.blend = true;
    add.srcRGB = add.dstRGB = add.srcAlpha = add.dstAlpha = rhi::BlendFactor::One;
    m_compositePipe = PassUtils::BuildFullscreen("ssgiComposite", kCompositeFrag, rhi::Format::RGBA16F, add);
}

void ScreenSpaceGI::ReleaseTargets()
{
    for (rhi::Texture* t : { &m_scene, &m_trace, &m_blur[0], &m_blur[1] }) rhi::Release(*t);
    m_history.Release();
    m_result = {};   // one of those
}

void ScreenSpaceGI::Release()
{
    ReleaseTargets();
    for (rhi::Pipeline* p : { &m_copyPipe, &m_tracePipe, &m_accumulatePipe, &m_blurPipe, &m_compositePipe }) rhi::Release(*p);
}

void ScreenSpaceGI::Execute(const FrameContext& ctx, rhi::Texture hiZ, rhi::Texture albedo, rhi::Texture material, const Settings& s)
{
    if (!m_copyPipe || !m_tracePipe || !m_accumulatePipe || !m_blurPipe || !m_compositePipe) return;
    if (!hiZ || !ctx.depth || !ctx.normal || !ctx.velocity) return;
    using E = rhi::BindEntry;
    const glm::ivec2 half = (ctx.size + 1) / 2, quarter = glm::max(ctx.size / 4, glm::ivec2(1));
    constexpr rhi::Format kFormat = rhi::Format::RGBA16F;
    PassUtils::EnsureTarget(m_scene, kFormat, quarter.x, quarter.y, rhi::Filter::Linear, "SSGI scene");
    PassUtils::EnsureTarget(m_trace, kFormat, half.x, half.y, rhi::Filter::Nearest, "SSGI trace");
    PassUtils::EnsureTarget(m_blur[0], kFormat, half.x, half.y, rhi::Filter::Nearest, "SSGI blur");
    PassUtils::EnsureTarget(m_blur[1], kFormat, half.x, half.y, rhi::Filter::Nearest, "SSGI blur");
    m_history.Ensure(kFormat, half.x, half.y, rhi::Filter::Nearest, "SSGI accumulated");

    CopyConstants k{};
    k.maxLuminance = 16.0f;
    PassUtils::Fullscreen(ctx.quad, "SSGI scene", m_scene, m_copyPipe, { E::Tex(0, ctx.color) }, k);

    const glm::mat4 inv = glm::inverse(ctx.projection);
    TraceConstants t{};
    t.projection = ctx.projection;
    t.invProjection = inv;
    t.rays = std::clamp(s.rays, 1, 8);
    t.iterations = s.iterations;
    t.maxDistance = s.maxDistance;
    t.thickness = s.thickness;
    t.frame = static_cast<uint32_t>(ctx.frame);
    PassUtils::Fullscreen(ctx.quad, "SSGI trace", m_trace, m_tracePipe,
        { E::Tex(0, m_scene), E::Tex(1, ctx.depth), E::Tex(2, ctx.normal), E::Tex(3, hiZ) }, t);

    AccumulateConstants a{};
    a.historyValid = m_history.CanReuse(ctx) ? 1 : 0;
    PassUtils::Fullscreen(ctx.quad, "SSGI accumulate", m_history.Current(), m_accumulatePipe,
        { E::Tex(0, m_trace), E::Tex(1, a.historyValid ? m_history.Previous() : ctx.white), E::Tex(2, ctx.velocity) }, a);
    m_result = m_history.Advance(ctx);

    BlurConstants b{};
    b.pixelAngle = 2.0f / (ctx.projection[1][1] * static_cast<float>(half.y));
    for (int i = 0; i < 3; ++i) {
        b.spread = 1 << i;
        PassUtils::Fullscreen(ctx.quad, "SSGI blur", m_blur[i & 1], m_blurPipe, { E::Tex(0, m_result), E::Tex(1, ctx.normal) }, b);
        m_result = m_blur[i & 1];
    }

    CompositeConstants c{};
    c.zRow = glm::vec4(inv[2][2], inv[3][2], inv[2][3], inv[3][3]);
    c.intensity = s.intensity;
    PassUtils::Fullscreen(ctx.quad, "SSGI composite", ctx.color, m_compositePipe,
        { E::Tex(0, m_result), E::Tex(1, ctx.depth), E::Tex(2, albedo), E::Tex(3, material) }, c, rhi::LoadOp::Load);
}
