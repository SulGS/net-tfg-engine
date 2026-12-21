#include "ContactShadows.hpp"
#include "TemporalAccumulator.hpp"

namespace
{
    struct Constants {
        glm::mat4 projection;
        glm::vec3 toLight; float length;   // view space
        int32_t   steps; float noise; float pad[2];
    };

    const char* const kFrag = R"GLSL(
        #version 450
        layout(location = 0) out float FragLit;
        layout(set = 1, binding = 0) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 1) uniform sampler2D uNormalTex;
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uProjection;
            vec3  uToLight; float uLength;
            int   uSteps;   float uNoise;
        };

        float ViewZ(float d) { return (uProjection[3][2] - d * uProjection[3][3]) / (d * uProjection[2][3] - uProjection[2][2]); }

        void main()
        {
            FragLit = 1.0;
            ivec2 px   = ivec2(gl_FragCoord.xy);
            vec2  size = vec2(textureSize(uDepthTex, 0));
            float d    = texelFetch(uDepthTex, px, 0).r;
            if (d >= 1.0) return;
            vec3 N = normalize(texelFetch(uNormalTex, px, 0).xyz);
            if (dot(N, uToLight) <= 0.0) return;   // unlit anyway

            float z = ViewZ(d);
            float w = uProjection[2][3] * z + uProjection[3][3];
            vec2  ndc = gl_FragCoord.xy / size * 2.0 - 1.0;
            vec3  P = vec3((ndc * w - uProjection[2].xy * z - uProjection[3].xy) / vec2(uProjection[0][0], uProjection[1][1]), z);

            // Off the surface by about a pixel, or the first steps would hit the pixel's own slope.
            float pixel = 2.0 * w / (uProjection[1][1] * size.y);
            P += N * pixel * 1.5;

            float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy + uNoise, vec2(0.06711056, 0.00583715))));
            float stride = uLength / float(uSteps);
            for (int i = 0; i < uSteps; ++i)
            {
                float t = (float(i) + jitter) * stride;
                vec4  c = uProjection * vec4(P + uToLight * t, 1.0);
                vec2  q = c.xy / c.w * 0.5 + 0.5;
                if (c.w <= 0.0 || any(lessThan(q, vec2(0.0))) || any(greaterThanEqual(q, vec2(1.0)))) return;
                float gap = ViewZ(texelFetch(uDepthTex, ivec2(q * size), 0).r) - (P.z + uToLight.z * t);
                // In front of the ray, but not by more than something this thick: else it is another object, further
                // towards the camera.
                if (gap > 0.0 && gap < stride * 2.0 + pixel)
                {
                    // Weaker the further the blocker is, so the reach doesn't end in a line.
                    FragLit = smoothstep(0.5, 1.0, t / uLength);
                    return;
                }
            }
        }
    )GLSL";
}

void ContactShadows::Init()
{
    m_pipe = PassUtils::BuildFullscreen("contactShadows", kFrag, rhi::Format::R8);
}

void ContactShadows::Release()
{
    ReleaseTargets();
    rhi::Release(m_pipe);
}

rhi::Texture ContactShadows::Execute(const FrameContext& ctx, const glm::vec3& lightDirection, float length, int steps)
{
    if (!m_pipe || length <= 0.0f) { ReleaseTargets(); return {}; }
    PassUtils::EnsureTarget(m_mask, rhi::Format::R8, ctx.size.x, ctx.size.y, rhi::Filter::Nearest, "Contact shadows");
    Constants c{};
    c.projection = ctx.projection;
    c.toLight = glm::normalize(glm::mat3(ctx.view) * -lightDirection);
    c.length = length;
    c.steps = steps;
    c.noise = ctx.jitter != glm::vec2(0.0f) ? TemporalAccumulator::NoiseOffset(ctx) : 0.0f;   // only TAA averages it
    PassUtils::Fullscreen(ctx.quad, "ContactShadows", m_mask, m_pipe,
        { rhi::BindEntry::Tex(0, ctx.depth), rhi::BindEntry::Tex(1, ctx.normal) }, c);
    return m_mask;
}
