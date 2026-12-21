#include "SceneScaler.hpp"

namespace
{
    struct NoConstants { glm::vec4 unused; };

    const char* const kFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uSceneTex;

        float Max3(vec3 c) { return max(c.r, max(c.g, c.b)); }
        vec4 Weights(float f)
        {
            return vec4(f * (-0.5 + f * (1.0 - 0.5 * f)), 1.0 + f * f * (-2.5 + 1.5 * f),
                        f * (0.5 + f * (2.0 - 1.5 * f)), f * f * (-0.5 + 0.5 * f));
        }

        void main()
        {
            ivec2 size = textureSize(uSceneTex, 0);
            vec2  pos  = vUV * vec2(size) - 0.5;
            ivec2 p    = ivec2(floor(pos));
            vec4  wx = Weights(fract(pos.x)), wy = Weights(fract(pos.y));
            vec3  sum = vec3(0.0), lo = vec3(1.0), hi = vec3(0.0);
            for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
            {
                vec3 c = texelFetch(uSceneTex, clamp(p + ivec2(x, y) - 1, ivec2(0), size - 1), 0).rgb;
                c = any(isnan(c)) ? vec3(0.0) : clamp(c, vec3(0.0), vec3(60000.0));
                c /= 1.0 + Max3(c);
                sum += c * wx[x] * wy[y];
                if (x == 1 || x == 2) if (y == 1 || y == 2) { lo = min(lo, c); hi = max(hi, c); }
            }
            // Between the 4 nearest: the negative lobes sharpen edges but may not overshoot them.
            sum = clamp(sum, lo, hi);
            FragColor = vec4(sum / max(1.0 - Max3(sum), 1e-4), 1.0);
        }
    )GLSL";
}

void SceneScaler::Init()
{
    m_pipe = PassUtils::BuildFullscreen("sceneScale", kFrag, rhi::Format::RGBA16F);
}

void SceneScaler::Release()
{
    ReleaseTargets();
    rhi::Release(m_pipe);
}

rhi::Texture SceneScaler::Execute(const FrameContext& ctx, const glm::ivec2& size)
{
    if (!m_pipe) return ctx.color;
    PassUtils::EnsureTarget(m_scaled, rhi::Format::RGBA16F, size.x, size.y, rhi::Filter::Linear, "Scaled scene");
    PassUtils::Fullscreen(ctx.quad, "SceneScale", m_scaled, m_pipe, { rhi::BindEntry::Tex(0, ctx.color) }, NoConstants{});
    return m_scaled;
}
