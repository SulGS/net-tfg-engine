#ifndef MESH_HPP
#define MESH_HPP

#include <string>
#include <cmath>
#include <algorithm>
#include <glm/glm.hpp>
#include "Material.hpp"
#include "Utils/AssetManager.hpp"
#include "Render/MeshDeform.hpp"

class Mesh {
public:
    // With no material the mesh uses the engine's default surface shader (DefaultShader.hpp, GGX PBR), through the ONE Material every such mesh shares: see DefaultMaterial(). Pass your own Material to customise or replace it.
    Mesh(const std::string& meshName,
        std::shared_ptr<Material> material = nullptr);

    ~Mesh();

    // The engine's default Material. Shared by every mesh built without one, so it holds no per-mesh state: to give a mesh its own uniform values, build it a Material of its own instead of setting them on this one.
    static std::shared_ptr<Material> DefaultMaterial();

    // Engine startup / shutdown of the default shader. InitDefaultMaterial() registers the shader with ShaderLoader and compiles it now, so the first mesh doesn't pay for it (and a bad shader shows up at launch, not mid-game); ReleaseDefaultMaterial() frees it. Both need the RHI device (they run on the render thread, see ClientWindow::startRenderThread); release before the device is destroyed.
    static void InitDefaultMaterial();
    static void ReleaseDefaultMaterial();

    // Which submeshes a draw covers, by their glTF alpha mode (SubMeshRange::alphaMode): the opaque passes (shading,
    // GBuffer, shadows) take OPAQUE and MASK, RenderSystem::TransparentPass takes BLEND.
    enum class SubMeshFilter { All, Opaque, Blend };

    // Inside a render pass, with the pipeline already set (Material::bind, or an engine pipeline built on
    // RenderLayouts::MeshProgram). Every draw binds each submesh's surface group (textures and factors,
    // MeshSurfaces.hpp); a shader reads what it needs of it.
    void draw(SubMeshFilter filter = SubMeshFilter::Opaque) const;
    // `count` instances (InstancedVariant::Instance) with an instanced pipeline.
    void drawInstanced(const rhi::BufferSlice& instances, int count, SubMeshFilter filter = SubMeshFilter::Opaque) const;

    bool hasMaskedSubMesh() const { return buffer && buffer->hasMaskedSubMesh; }
    bool hasBlendSubMesh() const { return buffer && buffer->hasBlendSubMesh; }

    // Identity of the vertices drawn (null without any): meshes with the same one can be batched together. A deformed
    // mesh has vertices of its own this frame.
    rhi::Buffer geometry() const { return isDeformed() ? m_deform[m_deformCurrent] : buffer ? buffer->VBO : rhi::Buffer{}; }

    // The shared vertices as loaded (the rest pose of a deformable mesh).
    rhi::Buffer baseVertices() const { return buffer ? buffer->VBO : rhi::Buffer{}; }

    // ---- Deformation (skinning / morph targets, MeshDeform.hpp) ----
    // The deformable data of its glb, or null.
    const MeshDeformData* deformData() const { return buffer ? buffer->deform.get() : nullptr; }
    // Drawn deformed this frame: RenderSystem::SkinningPass wrote its vertices (else it draws its rest pose).
    bool isDeformed() const { return m_deformFrame == s_frame && m_deformFrame != 0 && m_deform[m_deformCurrent]; }
    // RenderSystem, once per frame before anything is drawn.
    static void SetFrame(uint64_t frame) { s_frame = frame; }
    // SkinningPass: the buffer to write this frame's vertices into (created on first use; `cpu` = written by the CPU), and
    // then the result: bounds in model space. The previous frame's vertices feed the velocity (see RenderLayouts::Mesh).
    rhi::Buffer beginDeform(bool cpu);
    void endDeform(const glm::vec3& center, float radius);
    // Skeleton binding cache of SkinningPass: joint -> bone and morph -> skeleton morph, for the skeleton they were made for.
    std::vector<int> jointBones, morphSlots;
    const void* jointBonesFor = nullptr;
    const void* morphSlotsFor = nullptr;
    std::vector<float> cpuDeformed;   // CPU skinning: this frame's vertices (12 floats each)

    Material* getMaterial() const { return material.get(); }

    // World-space bounding sphere under `model` (radius scaled by its largest axis scale). False when the bounds are
    // unknown (no buffer, or one built without them): treat the mesh as visible from everywhere.
    bool worldBoundingSphere(const glm::mat4& model, glm::vec3& center, float& radius) const
    {
        if (!buffer || buffer->boundsRadius < 0.0f) return false;
        const bool deformed = isDeformed();
        center = glm::vec3(model * glm::vec4(deformed ? m_deformCenter : buffer->boundsCenter, 1.0f));
        const float sx = glm::dot(glm::vec3(model[0]), glm::vec3(model[0]));
        const float sy = glm::dot(glm::vec3(model[1]), glm::vec3(model[1]));
        const float sz = glm::dot(glm::vec3(model[2]), glm::vec3(model[2]));
        radius = (deformed ? m_deformRadius : buffer->boundsRadius) * std::sqrt(std::max(sx, std::max(sy, sz)));
        return true;
    }

    Mesh(const Mesh&) = delete;
    Mesh& operator=(const Mesh&) = delete;

private:

	std::string meshName;

    std::optional<MeshBuffer> buffer;
    std::shared_ptr<Material> material;

    // Deformed vertices: two buffers, this frame's and last frame's, swapped each frame.
    inline static uint64_t s_frame = 0;
    rhi::Buffer m_deform[2];
    int         m_deformCurrent = 0;
    uint64_t    m_deformFrame = 0;       // frame the current one was written in
    uint64_t    m_prevDeformFrame = 0;   // and the other one
    bool        m_deformCpu = false;
    glm::vec3   m_deformCenter{ 0.0f };
    float       m_deformRadius = 0.0f;
    // Last frame's vertices for the velocity: the other buffer if it holds the previous frame, else the current one.
    rhi::Buffer previousVertices() const;
};

#endif // MESH_HPP