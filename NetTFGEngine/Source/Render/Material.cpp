#include "Material.hpp"
#include "RenderLayouts.hpp"
#include "Render pipeline/GBufferVariant.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Utils/Debug/Debug.hpp"

#include <algorithm>
#include <cstring>

Material::Material(const std::string& vertexShaderAsset,
    const std::string& fragmentShaderAsset)
    : vertexAssetKey(vertexShaderAsset)
    , fragmentAssetKey(fragmentShaderAsset)
{
    // ShaderLoader handles cache lookup, AssetManager loading, and compilation
    programs[Main] = ShaderLoader::createProgram(vertexAssetKey, fragmentAssetKey);
    if (!programs[Main]) {
        Debug::Error("Material") << "Failed to create shader program.\n";
        return;
    }
    // Null when the shader doesn't handle GBUFFER_PASS; GBufferPass then uses the engine's generic GBuffer shader.
    programs[GBuffer] = ShaderLoader::createVariantProgram(vertexAssetKey, fragmentAssetKey,
        GBufferVariant::Define, GBufferVariant::Preamble);
    // Null when the vertex shader doesn't include engine/instancing.glsl: its meshes are then drawn one by one.
    programs[Instanced] = ShaderLoader::createVariantProgram(vertexAssetKey, fragmentAssetKey,
        InstancedVariant::Define, InstancedVariant::VertexPreamble, true);

    // The variants are the same sources, and std140 lays a block out the same in each.
    for (const rhi::UniformBlock& b : rhi::D().GetUniformBlocks(programs[Main])) {
        const rhi::ConstantSlot slot = static_cast<rhi::ConstantSlot>(b.slot);
        if (slot == rhi::ConstantSlot::Draw || blocks.size() >= 2) continue;
        const size_t index = blocks.size();
        blocks.push_back({ slot, std::vector<uint8_t>((b.size + 15u) & ~15u, 0) });
        for (const rhi::UniformMember& m : b.members) {
            auto [it, added] = paramIndex.emplace(m.name, static_cast<int>(params.size()));
            if (added) params.emplace_back();
            params[it->second].in[index].offset = m.offset;
            params[it->second].in[index].size = m.size;
        }
    }
}

Material::~Material() {
    ShaderLoader::destroyProgram(vertexAssetKey, fragmentAssetKey);
    if (programs[GBuffer])
        ShaderLoader::destroyVariantProgram(vertexAssetKey, fragmentAssetKey, GBufferVariant::Define);
    if (programs[Instanced])
        ShaderLoader::destroyVariantProgram(vertexAssetKey, fragmentAssetKey, InstancedVariant::Define);
}

int Material::lookup(const std::string& name) const
{
    auto it = paramIndex.find(name);
    return it == paramIndex.end() ? -1 : it->second;
}

int Material::uniformHandle(const std::string& name)
{
    const int handle = lookup(name);
    if (handle == -1 && programs[Main] && warnedMissing.insert(name).second)
        Debug::Warning("Material") << "Uniform '" << name << "' not found in shader '" << fragmentAssetKey << "'.\n";
    return handle;
}

void Material::write(int handle, const void* value, size_t size)
{
    if (handle < 0 || handle >= static_cast<int>(params.size())) return;
    for (size_t b = 0; b < blocks.size(); ++b) {
        const auto& at = params[handle].in[b];
        const size_t n = std::min<size_t>(at.size, size);
        if (n > 0 && at.offset + n <= blocks[b].data.size()) std::memcpy(blocks[b].data.data() + at.offset, value, n);
    }
}

bool Material::bindVariant(Variant v, int pass, const DrawUniforms::Block& draw) const
{
    const rhi::Pipeline pipeline = RenderLayouts::MeshPipeline(programs[v], pass, v == Instanced);
    if (!pipeline) return false;
    rhi::Device& d = rhi::D();
    d.SetPipeline(pipeline);
    d.SetConstants(rhi::ConstantSlot::Draw, draw);
    for (const ParamBlock& b : blocks) d.SetConstants(b.slot, b.data.data(), b.data.size());
    return true;
}
