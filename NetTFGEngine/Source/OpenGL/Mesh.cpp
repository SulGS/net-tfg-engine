#include "Mesh.hpp"
#include "Render pipeline/DefaultShader.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Utils/Debug/Debug.hpp"

GLuint CreateFallback1x1(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    uint8_t px[4] = { r, g, b, a };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return tex;
}

// The 4 1x1 fallback textures, shared by every Mesh (they used to be 4 GL textures per Mesh: ~1.600 identical objects
// with the arena loaded, plus 4 glTexImage2D/glDeleteTextures per bullet). Created on first use (render thread),
// deleted in ReleaseDefaultMaterial while the context is still alive.
struct MeshFallbacks { GLuint white = 0, black = 0, normal = 0, mr = 0; };
static MeshFallbacks g_meshFallbacks;

static const MeshFallbacks& meshFallbacks()
{
    MeshFallbacks& f = g_meshFallbacks;
    if (!f.white) {
        f.white  = CreateFallback1x1(255, 255, 255, 255); // albedo, occlusion
        f.black  = CreateFallback1x1(0, 0, 0, 255);       // emissive
        f.normal = CreateFallback1x1(128, 128, 255, 255); // flat normal
        f.mr     = CreateFallback1x1(0, 255, 0, 255);     // metallic=0, roughness=1
    }
    return f;
}

static void releaseMeshFallbacks()
{
    MeshFallbacks& f = g_meshFallbacks;
    if (!f.white) return;
    const GLuint tex[4] = { f.white, f.black, f.normal, f.mr };
    glDeleteTextures(4, tex);
    f = MeshFallbacks{};
}

// The default material lives here rather than in a Mesh member so that all default meshes share one, and it is released explicitly (ReleaseDefaultMaterial) while the GL context is still alive: destroying it at static-destruction time would call glDeleteProgram with no context.
static std::shared_ptr<Material>& defaultMaterialSlot()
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
    meshFallbacks();
    Debug::Info("Mesh") << "Default shader ready\n";
}

void Mesh::ReleaseDefaultMaterial()
{
    defaultMaterialSlot().reset();
    releaseMeshFallbacks();
}

std::shared_ptr<Material> Mesh::DefaultMaterial()
{
    // Normally built at engine startup; this covers a mesh created before that.
    if (!defaultMaterialSlot()) InitDefaultMaterial();
    return defaultMaterialSlot();
}

Mesh::Mesh(const std::string& meshName,
    std::shared_ptr<Material> mat)
    : material(mat ? std::move(mat) : DefaultMaterial())
{
	this->meshName = meshName;

    buffer = AssetManager::instance().loadAsset<MeshBuffer>(meshName);

    if (!buffer || buffer->VAO == 0) {
        Debug::Error("Mesh") << "Failed to load MeshBuffer: "
            << meshName << "\n";
        buffer.reset();
    }
}

Mesh::~Mesh()
{
	AssetManager::instance().unloadAsset<MeshBuffer>(this->meshName);
}

void Mesh::bindMaterial(const glm::mat4& model,
    const glm::mat4& view,
    const glm::mat4& projection) const
{
    if (!material) return;
    material->bind(model, view, projection);
}

// Binds the material's texture slots of one submesh (slot n = unit n; fallbacks where the mesh has no map).
static void BindSubMeshTextures(const Material& material, const SubMeshRange& sm)
{
    const MeshFallbacks& fb = meshFallbacks();
    // Fallbacks: albedo white, flat normal, non-metal full rough, no occlusion, no emission.
    const GLuint tex[Material::kTextureSlots] = {
        sm.diffuseTex ? sm.diffuseTex : fb.white,
        sm.normalTex ? sm.normalTex : fb.normal,
        sm.mrTex ? sm.mrTex : fb.mr,
        sm.occlusionTex ? sm.occlusionTex : fb.white,
        sm.emissiveTex ? sm.emissiveTex : fb.black };
    // Only the slots this shader samples (resolved once by the Material). Unread samplers are stripped by the compiler
    // (e.g. lava/water have none).
    for (int slot = 0; slot < Material::kTextureSlots; ++slot) {
        if (!material.usesTextureSlot(slot)) continue;
        glActiveTexture(GL_TEXTURE0 + slot);
        glBindTexture(GL_TEXTURE_2D, tex[slot]);
    }
}

void Mesh::draw() const
{
    // No program (shader failed to compile): drawing would reuse whatever program is bound.
    if (!buffer || !material || !material->getProgram()) return;

    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes)
    {
        BindSubMeshTextures(*material, sm);
        glDrawElements(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)));
    }
    glBindVertexArray(0);
}

void Mesh::drawInstanced(GLuint instanceVBO, GLintptr offset, GLsizei count) const
{
    if (!canDrawInstanced() || !material || count <= 0) return;

    glBindVertexArray(buffer->VAO);
    glBindVertexBuffer(InstancedVariant::kBindingIndex, instanceVBO, offset, sizeof(InstancedVariant::Instance));
    for (const auto& sm : buffer->subMeshes)
    {
        BindSubMeshTextures(*material, sm);
        glDrawElementsInstanced(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)), count);
    }
    // Back to the dummy: the VAO must never point at a buffer RenderSystem may delete before it.
    glBindVertexBuffer(InstancedVariant::kBindingIndex, InstancedVariant::DummyInstanceBuffer(), 0,
        sizeof(InstancedVariant::Instance));
    glBindVertexArray(0);
}

void Mesh::drawGeometryInstanced(GLuint instanceVBO, GLintptr offset, GLsizei count) const
{
    if (!canDrawInstanced() || count <= 0) return;

    glBindVertexArray(buffer->VAO);
    glBindVertexBuffer(InstancedVariant::kBindingIndex, instanceVBO, offset, sizeof(InstancedVariant::Instance));
    for (const auto& sm : buffer->subMeshes)
        glDrawElementsInstanced(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)), count);
    glBindVertexBuffer(InstancedVariant::kBindingIndex, InstancedVariant::DummyInstanceBuffer(), 0,
        sizeof(InstancedVariant::Instance));
    glBindVertexArray(0);
}

void Mesh::drawGeometryOnly() const
{
    if (!buffer) return;
    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes)
        glDrawElements(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)));
    glBindVertexArray(0);
}

void Mesh::drawGBuffer(GLuint gbufferShader) const
{
    if (!buffer) return;
    const MeshFallbacks& fb = meshFallbacks();
    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes)
    {
        // Unit 0 — albedo (fallback: white); SSR reads it as the metals' reflectance
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sm.diffuseTex ? sm.diffuseTex : fb.white);

        // Unit 1 — normal map (fallback: flat normal 0.5, 0.5, 1.0)
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, sm.normalTex ? sm.normalTex : fb.normal);

        // Unit 2 — metallic/roughness (fallback: non-metal, full rough)
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, sm.mrTex ? sm.mrTex : fb.mr);

        glDrawElements(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)));
    }
    glBindVertexArray(0);
}

void Mesh::drawGBufferInstanced(GLuint instanceVBO, GLintptr offset, GLsizei count) const
{
    if (!canDrawInstanced() || count <= 0) return;
    const MeshFallbacks& fb = meshFallbacks();
    glBindVertexArray(buffer->VAO);
    glBindVertexBuffer(InstancedVariant::kBindingIndex, instanceVBO, offset, sizeof(InstancedVariant::Instance));
    for (const auto& sm : buffer->subMeshes)
    {
        // Units 0-2: albedo, normal map, metallic/roughness, as in drawGBuffer.
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sm.diffuseTex ? sm.diffuseTex : fb.white);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, sm.normalTex ? sm.normalTex : fb.normal);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, sm.mrTex ? sm.mrTex : fb.mr);

        glDrawElementsInstanced(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)), count);
    }
    glBindVertexBuffer(InstancedVariant::kBindingIndex, InstancedVariant::DummyInstanceBuffer(), 0,
        sizeof(InstancedVariant::Instance));
    glBindVertexArray(0);
}

void Mesh::render(const glm::mat4& model,
    const glm::mat4& view,
    const glm::mat4& projection) const
{
    if (!buffer || !material) return;
    bindMaterial(model, view, projection);
    draw();
}
