#include "AmbientOcclusion.hpp"
#include <algorithm>

namespace
{
    struct AOConstants {
        glm::mat4 projection;
        int32_t   scale, slices, steps; float radius;
        float     noise; float pad[3];
    };
    struct BlurConstants { float radius, intensity; float pad[2]; };

    const char* const kAO = R"GLSL(
        // At half scale: one direction alone can see more than 1 (they average 1 on an open surface), and the target is
        // 8-bit. The blur undoes it.
        layout(set = 1, binding = 0) uniform sampler2D uLinearDepthTex;  // view-space Z at this resolution, background -1e6
        layout(set = 1, binding = 1) uniform sampler2D uNormalTex;       // full-res, xyz = view-space normal
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uProjection;
            int   uScale, uSlices, uSteps;
            float uRadius;
            float uNoise;
        };

        const float PI = 3.14159265;

        // View position of a pixel from its Z, for any projection without shear.
        vec3 ViewPos(vec2 px, float z, vec2 size)
        {
            vec2  ndc = px / size * 2.0 - 1.0;
            float w   = uProjection[2][3] * z + uProjection[3][3];
            return vec3((ndc * w - uProjection[2].xy * z - uProjection[3].xy) / vec2(uProjection[0][0], uProjection[1][1]), z);
        }

        float FastAcos(float x)
        {
            float a = abs(x);
            float r = (-0.156583 * a + PI * 0.5) * sqrt(1.0 - a);
            return x >= 0.0 ? r : PI - r;
        }

        // 4x4 Bayer order: neighbouring pixels get well-spread directions, and the blur averages exactly one tile.
        const float kBayer[16] = float[](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0,
                                         3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);

        float Evaluate(ivec2 px)
        {
            ivec2 last = textureSize(uLinearDepthTex, 0) - 1;
            vec2  size = vec2(last + 1);
            float z    = texelFetch(uLinearDepthTex, px, 0).r;
            if (z < -1e5) return 0.5;

            vec3 P = ViewPos(vec2(px) + 0.5, z, size);
            vec3 N = normalize(texelFetch(uNormalTex, min(px * uScale, textureSize(uNormalTex, 0) - 1), 0).xyz);
            vec3 V = uProjection[2][3] != 0.0 ? normalize(-P) : vec3(0.0, 0.0, 1.0);   // orthographic: straight back

            // The radius in pixels here. Past 1/8 of the screen the steps would be so far apart they miss everything.
            float w        = uProjection[2][3] * z + uProjection[3][3];
            float radiusPx = min(uRadius * uProjection[1][1] * 0.5 * size.y / max(w, 1e-4), size.y * 0.125);
            if (radiusPx < 1.5) return 0.5;   // too far to tell

            float turn = fract((kBayer[(px.y & 3) * 4 + (px.x & 3)] + 0.5) / 16.0 + uNoise * 0.61803399);
            float dist0 = fract(52.9829189 * fract(dot(vec2(px) + 0.5 + uNoise * 5.588238, vec2(0.06711056, 0.00583715))));

            float visibility = 0.0;
            for (int s = 0; s < uSlices; ++s)
            {
                float phi = (float(s) + turn) / float(uSlices) * PI;
                vec2  dir = vec2(cos(phi), sin(phi));

                // The slice: the plane through the view ray and this direction, and the normal projected on it.
                vec3  D     = vec3(dir, 0.0);
                vec3  T     = D - dot(D, V) * V;
                vec3  axis  = normalize(cross(T, V));
                vec3  Np    = N - axis * dot(N, axis);
                float len   = max(length(Np), 1e-4);
                float cosN  = clamp(dot(Np, V) / len, 0.0, 1.0);
                float n     = (dot(T, Np) >= 0.0 ? 1.0 : -1.0) * FastAcos(cosN);

                // Highest horizon on each side, as the cosine of its angle to the view ray; at the least the surface's own.
                float low[2] = float[2](cos(n - PI * 0.5), cos(n + PI * 0.5));
                float hor[2] = low;
                for (int i = 0; i < uSteps; ++i)
                {
                    float t = (float(i) + dist0) / float(uSteps);
                    vec2  o = dir * max(t * t * radiusPx, 1.0 + float(i));   // closer together near the pixel
                    for (int side = 0; side < 2; ++side)
                    {
                        vec2  q  = vec2(px) + 0.5 + (side == 0 ? -o : o);
                        ivec2 qi = ivec2(q);
                        if (any(lessThan(qi, ivec2(0))) || any(greaterThan(qi, last))) continue;
                        float qz = texelFetch(uLinearDepthTex, qi, 0).r;
                        vec3  d  = ViewPos(vec2(qi) + 0.5, qz, size) - P;
                        float l  = length(d);
                        // Something further than the radius fades back to the open horizon instead of casting a halo.
                        float k  = clamp((uRadius - l) / (0.6 * uRadius), 0.0, 1.0);
                        hor[side] = max(hor[side], mix(low[side], dot(d, V) / max(l, 1e-5), k));
                    }
                }

                float h0 = n + max(-FastAcos(clamp(hor[0], -1.0, 1.0)) - n, -PI * 0.5);
                float h1 = n + min( FastAcos(clamp(hor[1], -1.0, 1.0)) - n,  PI * 0.5);
                float sinN = sin(n);
                visibility += len * 0.25 * ((cosN + 2.0 * h0 * sinN - cos(2.0 * h0 - n))
                                          + (cosN + 2.0 * h1 * sinN - cos(2.0 * h1 - n)));
            }
            return max(visibility, 0.0) / float(uSlices) * 0.5;
        }
    )GLSL";

    const char* const kBlur = R"GLSL(
        layout(set = 1, binding = 0) uniform sampler2D uAOTex;
        layout(set = 1, binding = 1) uniform sampler2D uLinearDepthTex;
        layout(set = 2, binding = 0, std140) uniform Pass { float uRadius, uIntensity; };

        float Evaluate(ivec2 centre)
        {
            ivec2 size   = textureSize(uAOTex, 0);
            float zc     = texelFetch(uLinearDepthTex, centre, 0).r;
            // 4x4 window = one full noise tile. Samples across a depth step are dropped so the floor's occlusion doesn't
            // bleed onto the object standing on it (the centre always has weight 1).
            float sum = 0.0, wsum = 0.0;
            for (int y = -2; y < 2; ++y)
            for (int x = -2; x < 2; ++x)
            {
                ivec2 px = clamp(centre + ivec2(x, y), ivec2(0), size - 1);
                float w  = max(0.0, 1.0 - abs(texelFetch(uLinearDepthTex, px, 0).r - zc) / uRadius);
                sum  += texelFetch(uAOTex, px, 0).r * w;
                wsum += w;
            }
            // The exponent on the average, not on each noisy sample: that would come out brighter the fewer there are.
            return pow(clamp(2.0 * sum / max(wsum, 1e-4), 0.0, 1.0), uIntensity);
        }
    )GLSL";
}

void AmbientOcclusion::Init()
{
    using namespace PassUtils;
    m_aoPipe = BuildFullscreen("gtao", AsFragment(kAO, "float"), rhi::Format::R8);
    m_blurPipe = BuildFullscreen("aoBlur", AsFragment(kBlur, "float"), rhi::Format::R8);
    if (rhi::D().Info().asyncCompute) {
        m_aoComputePipe = BuildCompute("gtaoCompute", AsCompute(kAO, "r8"));
        m_blurComputePipe = BuildCompute("aoBlurCompute", AsCompute(kBlur, "r8"));
    }
    m_accumulator.Init(TemporalAccumulator::Kind::Scalar);
}

void AmbientOcclusion::ReleaseTargets()
{
    rhi::Release(m_raw);
    rhi::Release(m_blurred);
    m_result = {};   // one of the others'
    m_accumulator.ReleaseTargets();
}

void AmbientOcclusion::Release()
{
    ReleaseTargets();
    rhi::Release(m_aoPipe);
    rhi::Release(m_blurPipe);
    rhi::Release(m_aoComputePipe);
    rhi::Release(m_blurComputePipe);
    m_accumulator.Release();
}

rhi::Texture AmbientOcclusion::Execute(const FrameContext& ctx, rhi::Texture linearDepth, int scale, const Settings& s)
{
    if (!m_aoPipe || !m_blurPipe || !linearDepth) return {};
    using E = rhi::BindEntry;
    const glm::ivec2 size = PassUtils::SizeOf(linearDepth);
    const bool async = ctx.asyncCompute && m_aoComputePipe && m_blurComputePipe;
    PassUtils::EnsureTexture(m_raw, PassUtils::AsyncTarget(rhi::Format::R8, size, rhi::Filter::Nearest, async, "AO raw"));
    PassUtils::EnsureTexture(m_blurred, PassUtils::AsyncTarget(rhi::Format::R8, size, rhi::Filter::Linear, async, "AO blurred"));

    AOConstants c{};
    c.projection = ctx.projection;
    c.scale = scale;
    // Directions x steps x both sides: 20, 12 and 8 depth reads, times 16 pixels in the blur and ~10 frames.
    c.slices = s.samples >= 24 ? 2 : 1;
    c.steps = s.samples >= 48 ? 5 : s.samples >= 24 ? 3 : 4;
    c.radius = s.radius;
    c.noise = ctx.velocity ? float(ctx.frame % 8) : 0.0f;
    PassUtils::FullscreenOrAsync(async, ctx.quad, "GTAO", m_raw, m_aoPipe, m_aoComputePipe, { E::Tex(0, linearDepth), E::Tex(1, ctx.normal) }, c);

    BlurConstants b{};
    b.radius = s.radius;
    b.intensity = s.intensity;
    PassUtils::FullscreenOrAsync(async, ctx.quad, "AO blur", m_blurred, m_blurPipe, m_blurComputePipe, { E::Tex(0, m_raw), E::Tex(1, linearDepth) }, b);

    m_result = m_accumulator.Execute(ctx, m_blurred, linearDepth, scale);
    return m_result;
}
