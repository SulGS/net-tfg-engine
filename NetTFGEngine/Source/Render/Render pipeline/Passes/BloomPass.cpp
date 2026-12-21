#include "BloomPass.hpp"
#include <algorithm>

namespace
{
    struct DownConstants { glm::vec2 texel; float threshold; int32_t first; };
    struct UpConstants { glm::vec2 texel; float scatter; float pad; };

    const char* const kDownFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uTex;
        layout(set = 2, binding = 0, std140) uniform Pass {
            vec2  uTexel;       // of the image read
            float uThreshold;
            int   uFirst;       // reading the scene: threshold, and fireflies held back
        };

        vec3 At(float x, float y) { return textureLod(uTex, vUV + vec2(x, y) * uTexel, 0.0).rgb; }

        // Average of a block of 4 reads. From the scene each block weighs 1 / (1 + brightness) (Karis 2013): one very hot
        // pixel would otherwise become a square of glow that blinks as it moves across the grid.
        vec4 Block(vec3 a, vec3 b, vec3 c, vec3 d, float share)
        {
            vec3  m = (a + b + c + d) * 0.25;
            float w = share * (uFirst != 0 ? 1.0 / (1.0 + max(m.r, max(m.g, m.b))) : 1.0);
            return vec4(m * w, w);
        }

        void main()
        {
            // 13 reads, 5 overlapping blocks: no shimmer as bright points cross from one texel to the next.
            vec3 a = At(-2, 2), b = At(0, 2), c = At(2, 2);
            vec3 d = At(-2, 0), e = At(0, 0), f = At(2, 0);
            vec3 g = At(-2, -2), h = At(0, -2), i = At(2, -2);
            vec3 j = At(-1, 1), k = At(1, 1), l = At(-1, -1), m = At(1, -1);
            vec4 sum = Block(j, k, l, m, 0.5) + Block(a, b, d, e, 0.125) + Block(b, c, e, f, 0.125)
                     + Block(d, e, g, h, 0.125) + Block(e, f, h, i, 0.125);
            vec3 col = sum.rgb / sum.a;

            if (uFirst != 0) {
                col = (any(isnan(col)) || any(isinf(col))) ? vec3(0.0) : clamp(col, vec3(0.0), vec3(60000.0));
                // Soft knee: a quadratic from half the threshold up to it and a half.
                float lum  = dot(col, vec3(0.2126, 0.7152, 0.0722));
                float knee = max(uThreshold * 0.5, 1e-4);
                float soft = clamp(lum - uThreshold + knee, 0.0, 2.0 * knee);
                // Everything past the knee passes whole, as bright as it is.
                float pass = lum >= uThreshold + knee ? 1.0 : soft * soft / (4.0 * knee * knee);
                col *= pass;
            }
            FragColor = vec4(col, 1.0);
        }
    )GLSL";

    const char* const kUpFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 0) uniform sampler2D uSharpTex;   // this level, from the way down
        layout(set = 1, binding = 1) uniform sampler2D uWideTex;    // the level below, already with the wider ones
        layout(set = 2, binding = 0, std140) uniform Pass {
            vec2  uTexel;       // of the wide one
            float uScatter;
        };

        vec3 At(float x, float y) { return textureLod(uWideTex, vUV + vec2(x, y) * uTexel, 0.0).rgb; }

        void main()
        {
            // 3x3 tent
            vec3 wide = At(0, 0) * 4.0 + (At(-1, 0) + At(1, 0) + At(0, -1) + At(0, 1)) * 2.0
                      + At(-1, -1) + At(1, -1) + At(-1, 1) + At(1, 1);
            FragColor = vec4(mix(textureLod(uSharpTex, vUV, 0.0).rgb, wide / 16.0, uScatter), 1.0);
        }
    )GLSL";
}

void BloomPass::Init()
{
    m_downPipe = PassUtils::BuildFullscreen("bloomDown", kDownFrag, rhi::Format::RGBA16F);
    m_upPipe = PassUtils::BuildFullscreen("bloomUp", kUpFrag, rhi::Format::RGBA16F);
}

void BloomPass::ReleaseTargets()
{
    for (rhi::Texture& t : m_down) rhi::Release(t);
    for (rhi::Texture& t : m_up) rhi::Release(t);
    m_down.clear();
    m_up.clear();
    m_size = glm::ivec2(0);
    m_levels = 0;
}

void BloomPass::Release()
{
    ReleaseTargets();
    rhi::Release(m_downPipe);
    rhi::Release(m_upPipe);
}

rhi::Texture BloomPass::Execute(const FrameContext& ctx, const Settings& s)
{
    if (!m_downPipe || !m_upPipe) return {};
    using E = rhi::BindEntry;
    const glm::ivec2 size = PassUtils::SizeOf(ctx.color);

    // Down to 8 pixels on the short side at most: below that a level is just a flat tint over the whole image.
    int levels = 2;
    while (levels < std::clamp(s.levels, 2, 8) && (std::min(size.x, size.y) >> (levels + 1)) >= 8) ++levels;
    if (m_size != size || m_levels != levels) {
        ReleaseTargets();
        m_size = size;
        m_levels = levels;
        for (int i = 0; i < levels; ++i) {
            const int w = std::max(1, size.x >> (i + 1)), h = std::max(1, size.y >> (i + 1));
            m_down.push_back(PassUtils::MakeTarget(rhi::Format::RGBA16F, w, h, rhi::Filter::Linear, "Bloom down"));
            if (i + 1 < levels) m_up.push_back(PassUtils::MakeTarget(rhi::Format::RGBA16F, w, h, rhi::Filter::Linear, "Bloom up"));
        }
    }

    rhi::Texture src = ctx.color;
    for (int i = 0; i < levels; ++i) {
        DownConstants c{};
        c.texel = 1.0f / glm::vec2(PassUtils::SizeOf(src));
        c.threshold = s.threshold;
        c.first = i == 0 ? 1 : 0;
        PassUtils::Fullscreen(ctx.quad, "Bloom down", m_down[i], m_downPipe, { E::Tex(0, src) }, c);
        src = m_down[i];
    }
    for (int i = levels - 2; i >= 0; --i) {
        UpConstants c{};
        c.texel = 1.0f / glm::vec2(PassUtils::SizeOf(src));
        c.scatter = s.scatter;
        PassUtils::Fullscreen(ctx.quad, "Bloom up", m_up[i], m_upPipe, { E::Tex(0, m_down[i]), E::Tex(1, src) }, c);
        src = m_up[i];
    }
    return m_up[0];
}
