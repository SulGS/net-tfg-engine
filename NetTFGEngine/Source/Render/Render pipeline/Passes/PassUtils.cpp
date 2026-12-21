#include "PassUtils.hpp"

namespace
{
    const char* const kFullscreenVert = R"GLSL(
    #version 450
    layout(location = 0) in vec2 aPos;
    layout(location = 1) in vec2 aUV;
    layout(location = 0) out vec2 vUV;
    void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }
)GLSL";
}

namespace PassUtils
{
rhi::Pipeline BuildFullscreen(const char* name, const std::string& frag, rhi::Format target,
    const rhi::RenderState& state, rhi::Format depth)
{
    rhi::GraphicsPipelineDesc d;
    d.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, kFullscreenVert }, { rhi::ShaderStage::Fragment, frag } }, {}, name);
    if (!d.program) return {};
    d.ownsProgram = true;
    d.vertices = { { { 0, 0, rhi::VertexFormat::Float2, 0 }, { 1, 0, rhi::VertexFormat::Float2, 2 * sizeof(float) } },
                   { { 0, 4 * sizeof(float), false } } };
    d.state = state;
    d.targets = rhi::TargetFormats::Color(target, depth);
    d.debugName = name;
    return rhi::D().CreateGraphicsPipeline(d);
}

rhi::Pipeline BuildCompute(const char* name, const std::string& source)
{
    if (!rhi::D().Info().compute) return {};
    const rhi::Program p = rhi::D().CreateProgram({ { rhi::ShaderStage::Compute, source } }, {}, name);
    return p ? rhi::D().CreateComputePipeline(p, true, name) : rhi::Pipeline{};
}

std::string AsFragment(const std::string& body, const char* type)
{
    return "#version 450\nlayout(location = 0) out " + std::string(type) + " FragValue;\n" + body
        + "\nvoid main() { FragValue = Evaluate(ivec2(gl_FragCoord.xy)); }\n";
}

std::string AsCompute(const std::string& body, const char* format)
{
    return "#version 450\nlayout(local_size_x = 8, local_size_y = 8) in;\nlayout(set = 1, binding = 7, " + std::string(format)
        + ") writeonly uniform image2D uTarget;\n" + body + R"GLSL(
        vec4 ToVec4(float v) { return vec4(v); }
        vec4 ToVec4(vec2 v)  { return vec4(v, 0.0, 0.0); }
        void main()
        {
            ivec2 px = ivec2(gl_GlobalInvocationID.xy);
            if (all(lessThan(px, imageSize(uTarget)))) imageStore(uTarget, px, ToVec4(Evaluate(px)));
        }
    )GLSL";
}

rhi::Texture MakeTarget(rhi::Format format, int w, int h, rhi::Filter filter, const char* name, int mips, bool async)
{
    rhi::SamplerDesc s = rhi::SamplerDesc::LinearClamp();
    s.minFilter = s.magFilter = filter;
    if (mips > 1) s.mipFilter = rhi::MipFilter::Linear;
    rhi::TextureDesc d;
    d.format = format;
    d.width = w;
    d.height = h;
    d.mips = mips;
    d.sampler = s;
    d.asyncCompute = async;
    d.debugName = name;
    return rhi::D().CreateTexture(d);
}

rhi::TextureDesc AsyncTarget(rhi::Format format, const glm::ivec2& size, rhi::Filter filter, bool async, const char* name)
{
    rhi::TextureDesc d;
    d.format = format;
    d.width = size.x;
    d.height = size.y;
    d.storage = d.asyncCompute = async;
    d.sampler = rhi::SamplerDesc::LinearClamp();
    d.sampler.minFilter = d.sampler.magFilter = filter;
    d.debugName = name;
    return d;
}

void ComputeAsync(const char* name, rhi::Texture target, rhi::Pipeline pipe, std::vector<rhi::BindEntry> inputs,
    const void* constants, size_t size)
{
    rhi::Device& d = rhi::D();
    const glm::ivec2 px = SizeOf(target);
    rhi::ComputePassDesc pass;
    pass.name = name;
    pass.async = true;
    for (const rhi::BindEntry& e : inputs) if (e.texture) pass.reads.push_back(e.texture);
    pass.writes = { target };
    inputs.push_back(rhi::BindEntry::Image(7, target));
    d.BeginComputePass(pass);
    d.SetPipeline(pipe);
    d.SetResources(rhi::kSetResources, inputs);
    d.SetConstants(rhi::ConstantSlot::Draw, constants, size);
    d.Dispatch(static_cast<uint32_t>((px.x + 7) / 8), static_cast<uint32_t>((px.y + 7) / 8), 1);
    d.EndComputePass();
}

bool EnsureTarget(rhi::Texture& tex, rhi::Format format, int w, int h, rhi::Filter filter, const char* name, int mips)
{
    const rhi::TextureDesc* d = tex ? rhi::D().GetTextureDesc(tex) : nullptr;
    if (d && d->width == w && d->height == h && d->format == format && d->mips == mips) return false;
    rhi::Release(tex);
    tex = MakeTarget(format, w, h, filter, name, mips);
    return true;
}

bool EnsureTexture(rhi::Texture& tex, const rhi::TextureDesc& desc)
{
    const rhi::TextureDesc* d = tex ? rhi::D().GetTextureDesc(tex) : nullptr;
    if (d && d->type == desc.type && d->width == desc.width && d->height == desc.height && d->depth == desc.depth
        && d->format == desc.format && d->mips == desc.mips && d->storage == desc.storage && d->asyncCompute == desc.asyncCompute) return false;
    rhi::Release(tex);
    tex = rhi::D().CreateTexture(desc);
    return true;
}

glm::ivec2 SizeOf(rhi::Texture tex)
{
    const rhi::TextureDesc* d = tex ? rhi::D().GetTextureDesc(tex) : nullptr;
    return d ? glm::ivec2(d->width, d->height) : glm::ivec2(1);
}

void DrawFullscreen(rhi::Buffer quad, rhi::Pipeline pipe, const std::vector<rhi::BindEntry>& inputs,
    const void* constants, size_t size)
{
    rhi::Device& d = rhi::D();
    d.SetPipeline(pipe);
    if (!inputs.empty()) d.SetResources(rhi::kSetResources, inputs);
    d.SetConstants(rhi::ConstantSlot::Draw, constants, size);
    d.SetVertexBuffer(0, quad);
    d.Draw(0, 3);
}

void Clear(const char* name, rhi::Texture target, const glm::vec4& color)
{
    rhi::RenderPassDesc pass;
    pass.name = name;
    pass.colors = { { target, rhi::LoadOp::Clear, color } };
    rhi::D().BeginRenderPass(pass);
    rhi::D().EndRenderPass();
}
}
