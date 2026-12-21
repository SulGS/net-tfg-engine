#include "VelocityPass.hpp"

namespace
{
    struct Constants { glm::mat4 invViewProjection, viewProjection, prevViewProjection; };

    const char* const kFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec2 FragVelocity;

        layout(set = 1, binding = 0) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 1) uniform sampler2D uObjectVelocityTex;   // UV displacement from object motion only
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4 uInvViewProjection;    // of the projection the depth was drawn with (jitter included)
            mat4 uViewProjection;       // without jitter, this frame
            mat4 uPrevViewProjection;   // and last frame
        };

        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            vec2  uv = (vec2(px) + 0.5) / vec2(textureSize(uDepthTex, 0));

            vec4 world = uInvViewProjection * vec4(uv * 2.0 - 1.0, texelFetch(uDepthTex, px, 0).r, 1.0);
            world /= world.w;
            vec4 now  = uViewProjection * world;
            vec4 prev = uPrevViewProjection * world;
            // Behind last frame's camera: nowhere to look it up, so it counts as still.
            vec2 camera = prev.w > 0.0 ? (now.xy / now.w - prev.xy / prev.w) * 0.5 : vec2(0.0);
            FragVelocity = camera + texelFetch(uObjectVelocityTex, px, 0).xy;
        }
    )GLSL";
}

void VelocityPass::Init()
{
    m_pipe = PassUtils::BuildFullscreen("velocity", kFrag, rhi::Format::RG16F);
}

void VelocityPass::Release()
{
    ReleaseTargets();
    rhi::Release(m_pipe);
}

rhi::Texture VelocityPass::Execute(const FrameContext& ctx, rhi::Texture objectVelocity)
{
    if (!m_pipe) return {};
    rhi::TextureDesc target = PassUtils::AsyncTarget(rhi::Format::RG16F, { ctx.size.x, ctx.size.y }, rhi::Filter::Nearest, false, "Velocity");
    target.asyncCompute = ctx.asyncCompute;   // the accumulation over time reads it
    PassUtils::EnsureTexture(m_velocity, target);

    Constants c{};
    c.invViewProjection = glm::inverse(ctx.projection * ctx.view);
    c.viewProjection = ctx.viewProjectionNoJitter;
    c.prevViewProjection = ctx.historyValid ? ctx.prevViewProjectionNoJitter : ctx.viewProjectionNoJitter;
    PassUtils::Fullscreen(ctx.quad, "Velocity", m_velocity, m_pipe,
        { rhi::BindEntry::Tex(0, ctx.depth), rhi::BindEntry::Tex(1, objectVelocity) }, c);
    return m_velocity;
}
