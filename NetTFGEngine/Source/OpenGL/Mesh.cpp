#include "Mesh.hpp"
#include "Render pipeline/DefaultShader.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Render pipeline/MaterialFactors.hpp"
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

// The 1x1 fallback textures, shared by every Mesh (they used to be 4 GL textures per Mesh: ~1.600 identical objects
// with the arena loaded, plus 4 glTexImage2D/glDeleteTextures per bullet), and a factors UBO with the engine's default
// surface for a submesh without one. Created on first use (render thread), deleted in ReleaseDefaultMaterial while the
// context is still alive.
struct MeshFallbacks { GLuint white = 0, black = 0, normal = 0, mr = 0, factors = 0; };
static MeshFallbacks g_meshFallbacks;

static const MeshFallbacks& meshFallbacks()
{
    MeshFallbacks& f = g_meshFallbacks;
    if (!f.white) {
        f.white  = CreateFallback1x1(255, 255, 255, 255); // albedo, occlusion
        f.black  = CreateFallback1x1(0, 0, 0, 255);       // emissive
        f.normal = CreateFallback1x1(128, 128, 255, 255); // flat normal
        // White like any missing glTF map: metallic and roughness are then the material's factors alone (a primitive
        // with no material gets metallic 0 there, see MeshBufferLoader).
        f.mr     = CreateFallback1x1(0, 255, 255, 255);

        MaterialFactors::Block def;
        def.metallic = 0.0f;
        glGenBuffers(1, &f.factors);
        glBindBuffer(GL_UNIFORM_BUFFER, f.factors);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(def), &def, GL_STATIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }
    return f;
}

static void releaseMeshFallbacks()
{
    MeshFallbacks& f = g_meshFallbacks;
    if (!f.white) return;
    const GLuint tex[4] = { f.white, f.black, f.normal, f.mr };
    glDeleteTextures(4, tex);
    glDeleteBuffers(1, &f.factors);
    f = MeshFallbacks{};
}

// Whether a submesh belongs to a draw with this filter.
static bool SubMeshIn(const SubMeshRange& sm, Mesh::SubMeshFilter filter)
{
    switch (filter) {
    case Mesh::SubMeshFilter::Opaque: return sm.alphaMode != MaterialFactors::Blend;
    case Mesh::SubMeshFilter::Blend:  return sm.alphaMode == MaterialFactors::Blend;
    default:                          return true;
    }
}

static void BindSubMeshFactors(const SubMeshRange& sm, const MeshFallbacks& fb)
{
    glBindBufferBase(GL_UNIFORM_BUFFER, MaterialFactors::kBinding, sm.factorsUBO ? sm.factorsUBO : fb.factors);
}

// The default material lives here rather than in a Mesh member so that all default meshes share one, and it is released explicitly (ReleaseDefaultMaterial) while the GL context is still alive: destroying it at static-destruction time would call glDeleteProgram with no context.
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
    meshFallbacks();
    Debug::Info("Mesh") << "Default shader ready\n";
}

void Mesh::ReleaseDefaultMaterial()
{
    defaultMaterialSlot().reset();
    defaultMaskedMaterialSlot().reset();
    releaseMeshFallbacks();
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

    if (!buffer || buffer->VAO == 0) {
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

void Mesh::bindMaterial(const glm::mat4& model,
    const glm::mat4& view,
    const glm::mat4& projection) const
{
    if (!material) return;
    material->bind(model, view, projection);
}

// Binds the material's texture slots of one submesh (slot n = unit n; fallbacks where the mesh has no map) and its
// factors UBO.
static void BindSubMeshTextures(const Material& material, const SubMeshRange& sm)
{
    const MeshFallbacks& fb = meshFallbacks();
    // Fallbacks: albedo white, flat normal, MR white (the factors decide), no occlusion, no emission.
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
    BindSubMeshFactors(sm, fb);
}

void Mesh::draw(SubMeshFilter filter) const
{
    // No program (shader failed to compile): drawing would reuse whatever program is bound.
    if (!buffer || !material || !material->getProgram()) return;

    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes)
    {
        if (!SubMeshIn(sm, filter)) continue;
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
        if (!SubMeshIn(sm, SubMeshFilter::Opaque)) continue;
        BindSubMeshTextures(*material, sm);
        glDrawElementsInstanced(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)), count);
    }
    // Back to the dummy: the VAO must never point at a buffer RenderSystem may delete before it.
    glBindVertexBuffer(InstancedVariant::kBindingIndex, InstancedVariant::DummyInstanceBuffer(), 0,
        sizeof(InstancedVariant::Instance));
    glBindVertexArray(0);
}

// Geometry-only draws: the factors UBO always (cheap), and for alphaTest the albedo of the MASK submeshes, which the
// shadow shaders discard by.
static void BindGeometrySubMesh(const SubMeshRange& sm, const MeshFallbacks& fb, bool alphaTest)
{
    BindSubMeshFactors(sm, fb);
    if (alphaTest && sm.alphaMode == MaterialFactors::Mask) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sm.diffuseTex ? sm.diffuseTex : fb.white);
    }
}

void Mesh::drawGeometryInstanced(GLuint instanceVBO, GLintptr offset, GLsizei count,
    SubMeshFilter filter, bool alphaTest) const
{
    if (!canDrawInstanced() || count <= 0) return;
    const MeshFallbacks& fb = meshFallbacks();

    glBindVertexArray(buffer->VAO);
    glBindVertexBuffer(InstancedVariant::kBindingIndex, instanceVBO, offset, sizeof(InstancedVariant::Instance));
    for (const auto& sm : buffer->subMeshes) {
        if (!SubMeshIn(sm, filter)) continue;
        BindGeometrySubMesh(sm, fb, alphaTest);
        glDrawElementsInstanced(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)), count);
    }
    glBindVertexBuffer(InstancedVariant::kBindingIndex, InstancedVariant::DummyInstanceBuffer(), 0,
        sizeof(InstancedVariant::Instance));
    glBindVertexArray(0);
}

void Mesh::drawGeometryOnly(SubMeshFilter filter, bool alphaTest) const
{
    if (!buffer) return;
    const MeshFallbacks& fb = meshFallbacks();
    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes) {
        if (!SubMeshIn(sm, filter)) continue;
        BindGeometrySubMesh(sm, fb, alphaTest);
        glDrawElements(GL_TRIANGLES, sm.indexCount, GL_UNSIGNED_INT,
            (void*)(size_t)(sm.indexOffset * sizeof(uint32_t)));
    }
    glBindVertexArray(0);
}

void Mesh::drawGBuffer(GLuint gbufferShader) const
{
    if (!buffer) return;
    const MeshFallbacks& fb = meshFallbacks();
    glBindVertexArray(buffer->VAO);
    for (const auto& sm : buffer->subMeshes)
    {
        // BLEND submeshes aren't in the GBuffer (TransparentPass draws them after the opaque scene).
        if (!SubMeshIn(sm, SubMeshFilter::Opaque)) continue;

        // Unit 0 — albedo (fallback: white); SSR reads it as the metals' reflectance
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sm.diffuseTex ? sm.diffuseTex : fb.white);

        // Unit 1 — normal map (fallback: flat normal 0.5, 0.5, 1.0)
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, sm.normalTex ? sm.normalTex : fb.normal);

        // Unit 2 — metallic/roughness (fallback: white, the factors decide)
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, sm.mrTex ? sm.mrTex : fb.mr);

        BindSubMeshFactors(sm, fb);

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
        if (!SubMeshIn(sm, SubMeshFilter::Opaque)) continue;

        // Units 0-2: albedo, normal map, metallic/roughness, and the factors UBO, as in drawGBuffer.
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sm.diffuseTex ? sm.diffuseTex : fb.white);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, sm.normalTex ? sm.normalTex : fb.normal);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, sm.mrTex ? sm.mrTex : fb.mr);
        BindSubMeshFactors(sm, fb);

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
    draw(SubMeshFilter::All);
}
