#include "Mesh.hpp"
#include "MeshSurfaces.hpp"
#include "RenderLayouts.hpp"
#include "Render pipeline/DefaultShader.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Render pipeline/MaterialFactors.hpp"
#include "Utils/Debug/Debug.hpp"

// Whether a submesh belongs to a draw with this filter.
static bool SubMeshIn(const SubMeshRange& sm, Mesh::SubMeshFilter filter)
{
    switch (filter) {
    case Mesh::SubMeshFilter::Opaque: return sm.alphaMode != MaterialFactors::Blend;
    case Mesh::SubMeshFilter::Blend:  return sm.alphaMode == MaterialFactors::Blend;
    default:                          return true;
    }
}

// The default material lives here rather than in a Mesh member so that all default meshes share one, and it is released explicitly (ReleaseDefaultMaterial) while the RHI device is still alive: destroying it at static-destruction time would delete a program with no device.
static std::shared_ptr<Material>& defaultMaterialSlot()
{
    static std::shared_ptr<Material> slot;
    return slot;
}

// The alpha-tested build of the default shader (DefaultShader::MaskedFragmentKey), for meshes with a MASK submesh.
// Built on first use: no mesh of the game needs it so far.
static std::shared_ptr<Material>& defaultMaskedMaterialSlot()
{
    static std::shared_ptr<Material> slot;
    return slot;
}

void Mesh::InitDefaultMaterial()
{
    auto& slot = defaultMaterialSlot();
    if (slot) return;

    DefaultShader::Register();
    slot = std::make_shared<Material>(DefaultShader::VertexKey, DefaultShader::FragmentKey);
    MeshSurfaces::Init();
    Debug::Info("Mesh") << "Default shader ready\n";
}

void Mesh::ReleaseDefaultMaterial()
{
    defaultMaterialSlot().reset();
    defaultMaskedMaterialSlot().reset();
    MeshSurfaces::Release();
    RenderLayouts::Release();
}

std::shared_ptr<Material> Mesh::DefaultMaterial()
{
    // Normally built at engine startup; this covers a mesh created before that.
    if (!defaultMaterialSlot()) InitDefaultMaterial();
    return defaultMaterialSlot();
}

static std::shared_ptr<Material> DefaultMaskedMaterial()
{
    auto& slot = defaultMaskedMaterialSlot();
    if (!slot) {
        Mesh::InitDefaultMaterial();   // registers the shader sources
        slot = std::make_shared<Material>(DefaultShader::VertexKey, DefaultShader::MaskedFragmentKey);
    }
    return slot;
}

Mesh::Mesh(const std::string& meshName,
    std::shared_ptr<Material> mat)
    : material(mat ? std::move(mat) : DefaultMaterial())
{
	this->meshName = meshName;
    const bool defaultMaterial = (material == defaultMaterialSlot());

    buffer = AssetManager::instance().loadAsset<MeshBuffer>(meshName);

    if (!buffer || !buffer->VBO) {
        Debug::Error("Mesh") << "Failed to load MeshBuffer: "
            << meshName << "\n";
        buffer.reset();
        return;
    }

    // Alpha-tested submeshes need the default shader's discard, kept out of the build every other mesh uses.
    if (defaultMaterial && buffer->hasMaskedSubMesh)
        material = DefaultMaskedMaterial();
}

Mesh::~Mesh()
{
	AssetManager::instance().unloadAsset<MeshBuffer>(this->meshName);
}

static void BindGeometry(const MeshBuffer& buffer)
{
    rhi::Device& d = rhi::D();
    d.SetVertexBuffer(0, buffer.VBO);
    d.SetIndexBuffer(buffer.EBO, rhi::IndexType::UInt32);
}

static void DrawSubMeshes(const MeshBuffer& buffer, Mesh::SubMeshFilter filter, int instances)
{
    rhi::Device& d = rhi::D();
    for (const auto& sm : buffer.subMeshes) {
        if (!SubMeshIn(sm, filter)) continue;
        d.SetBindGroup(rhi::kSetResources, sm.surface);
        d.DrawIndexed(static_cast<int>(sm.indexCount), static_cast<int>(sm.indexOffset), instances);
    }
}

void Mesh::draw(SubMeshFilter filter) const
{
    if (!buffer) return;
    BindGeometry(*buffer);
    DrawSubMeshes(*buffer, filter, 1);
}

void Mesh::drawInstanced(const rhi::BufferSlice& instances, int count, SubMeshFilter filter) const
{
    if (!buffer || count <= 0) return;
    BindGeometry(*buffer);
    rhi::D().SetVertexBuffer(InstancedVariant::kBindingIndex, instances);
    DrawSubMeshes(*buffer, filter, count);
}
