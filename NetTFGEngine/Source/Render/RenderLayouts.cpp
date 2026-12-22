#include "RenderLayouts.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Utils/AssetManager.hpp"
#include <cstddef>
#include <unordered_map>

namespace
{
    struct Pass { rhi::RenderState state; rhi::TargetFormats targets; };
    struct State {
        rhi::BindGroupLayout frame, surface;
        std::vector<Pass> passes;
        std::unordered_map<uint64_t, rhi::Pipeline> pipelines;
    };
    State g;   // render thread only
}

namespace RenderLayouts
{
rhi::BindGroupLayout Frame()
{
    if (!g.frame) {
        using T = rhi::BindingType;
        using D = rhi::TextureType;
        g.frame = rhi::D().CreateBindGroupLayout({
            { T::Texture, kTexPointShadow, D::CubeArray, false },
            { T::Texture, kTexPointShadowCmp, D::CubeArray, true },
            { T::Texture, kTexDirShadow, D::Tex2DArray, false },
            { T::Texture, kTexDirShadowCmp, D::Tex2DArray, true },
            { T::Texture, kTexSSAO, D::Tex2D, false },
            { T::Texture, kTexEnvPrefiltered, D::CubeArray, false },
            { T::Texture, kTexEnvBrdfLut, D::Tex2D, false },
            { T::Texture, kTexFog, D::Tex3D, false },
            { T::Texture, kTexContactShadow, D::Tex2D, false },
            { T::Texture, kTexDecals, D::Tex2DArray, false },
            { T::StorageBuffer, kSsboLights }, { T::StorageBuffer, kSsboShadows },
            { T::StorageBuffer, kSsboEnvProbes }, { T::StorageBuffer, kSsboLightGrid },
            { T::UniformBuffer, kUboDirLight }, { T::UniformBuffer, kUboFrame },
            });
    }
    return g.frame;
}

rhi::BindGroupLayout Surface()
{
    if (!g.surface) {
        using T = rhi::BindingType;
        g.surface = rhi::D().CreateBindGroupLayout({
            { T::Texture, kTexAlbedo }, { T::Texture, kTexNormal }, { T::Texture, kTexMetalRough },
            { T::Texture, kTexOcclusion }, { T::Texture, kTexEmissive }, { T::UniformBuffer, kUboFactors },
            });
    }
    return g.surface;
}

rhi::ProgramLayout MeshProgram()
{
    return { Frame(), Surface() };
}

const rhi::VertexLayout& Mesh()
{
    static const rhi::VertexLayout layout = {
        {
            { 0, 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, position)) },
            { 1, 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, normal)) },
            { 2, 0, rhi::VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex, uv)) },
            { 3, 0, rhi::VertexFormat::Float4, static_cast<uint32_t>(offsetof(Vertex, tangent)) },   // w = bitangent handedness
            // Last frame's position (binding 1): the same buffer for a rigid mesh, the previous skinning result for a
            // deformed one (MeshDeform.hpp). Only the engine's GBuffer shader reads it, for the object's velocity.
            { 4, 1, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, position)) },
        },
        { { 0, static_cast<uint32_t>(sizeof(Vertex)), false }, { 1, static_cast<uint32_t>(sizeof(Vertex)), false } }
    };
    return layout;
}

const rhi::VertexLayout& MeshInstanced()
{
    static const rhi::VertexLayout layout = [] {
        rhi::VertexLayout l = Mesh();
        InstancedVariant::AppendInstanceLayout(l);
        return l;
    }();
    return layout;
}

int MeshPass(const rhi::RenderState& state, const rhi::TargetFormats& targets)
{
    for (size_t i = 0; i < g.passes.size(); ++i)
        if (g.passes[i].state == state && g.passes[i].targets == targets) return static_cast<int>(i);
    g.passes.push_back({ state, targets });
    return static_cast<int>(g.passes.size()) - 1;
}

rhi::Pipeline MeshPipeline(rhi::Program program, int pass, bool instanced)
{
    if (!program || pass < 0 || pass >= static_cast<int>(g.passes.size())) return {};
    const uint64_t key = (static_cast<uint64_t>(program.id) << 32) | (static_cast<uint64_t>(pass) << 1) | (instanced ? 1u : 0u);
    auto it = g.pipelines.find(key);
    if (it != g.pipelines.end()) return it->second;
    rhi::GraphicsPipelineDesc d;
    d.program = program;
    d.vertices = instanced ? MeshInstanced() : Mesh();
    d.state = g.passes[pass].state;
    d.targets = g.passes[pass].targets;
    const rhi::Pipeline p = rhi::D().CreateGraphicsPipeline(d);
    g.pipelines.emplace(key, p);   // a failed one too: not retried every frame
    return p;
}

void Release()
{
    for (auto& [key, p] : g.pipelines) rhi::Release(p);
    g.pipelines.clear();
    g.passes.clear();
    rhi::Release(g.frame);
    rhi::Release(g.surface);
}
}
