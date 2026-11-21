#include "Material.hpp"
#include "Render pipeline/GBufferVariant.hpp"
#include "Render pipeline/EnvLighting.hpp"
#include "Render pipeline/InstancedVariant.hpp"
#include "Utils/Debug/Debug.hpp"

namespace {
// Names of the engine's per-mesh texture slots, indexed by slot (= texture unit). See Mesh::draw.
const char* const kTextureSlotNames[Material::kTextureSlots] = {
    "uAlbedoTex", "uNormalTex", "uMRTex", "uOcclusionTex", "uEmissiveTex"
};
}

std::unordered_map<GLuint, const Material*>& Material::programOwners()
{
    static std::unordered_map<GLuint, const Material*> owners;   // render thread only
    return owners;
}

void Material::ApplyEngineSamplerUnits(GLuint program)
{
    if (!program) return;
    struct Unit { const char* name; int unit; };
    static const Unit kUnits[] = {
        { "uAlbedoTex", 0 }, { "uNormalTex", 1 }, { "uMRTex", 2 }, { "uOcclusionTex", 3 }, { "uEmissiveTex", 4 },
        { "uShadowCubeArray", 5 }, { "uDirShadowMap", 6 }, { "uSSAOTex", 7 }, { "uShadowCubeArrayCmp", 8 },
        { "uDirShadowDepth", 9 },
        { "uEnvPrefiltered", EnvLighting::kPrefilteredUnit }, { "uEnvBrdfLUT", EnvLighting::kBrdfLutUnit },
    };
    for (const Unit& u : kUnits) {
        const GLint loc = glGetUniformLocation(program, u.name);
        if (loc != -1) glProgramUniform1i(program, loc, u.unit);
    }
}

Material::EngineLocs Material::ResolveEngineLocs(GLuint program)
{
    EngineLocs l;
    if (!program) return l;
    l.model = glGetUniformLocation(program, "uModel");
    l.view = glGetUniformLocation(program, "uView");
    l.projection = glGetUniformLocation(program, "uProjection");
    l.gbufferView = glGetUniformLocation(program, "uGBufferView");
    l.params0 = glGetUniformLocation(program, "uInstanceParams0");
    l.params1 = glGetUniformLocation(program, "uInstanceParams1");
    return l;
}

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
    for (int s = 0; s < kTextureSlots; ++s)
        texSlotUsed[s] = glGetUniformLocation(programs[Main], kTextureSlotNames[s]) != -1;

    // 0 when the shader doesn't handle GBUFFER_PASS; GBufferPass then uses the engine's generic GBuffer shader.
    programs[GBuffer] = ShaderLoader::createVariantProgram(vertexAssetKey, fragmentAssetKey,
        GBufferVariant::Define, GBufferVariant::Preamble);
    // 0 when the vertex shader doesn't include engine/instancing.glsl: its meshes are then drawn one by one.
    programs[Instanced] = ShaderLoader::createVariantProgram(vertexAssetKey, fragmentAssetKey,
        InstancedVariant::Define, InstancedVariant::VertexPreamble, true);

    for (int v = 0; v < kVariants; ++v) {
        engineLocs[v] = ResolveEngineLocs(programs[v]);
        ApplyEngineSamplerUnits(programs[v]);
    }
}

Material::~Material() {
    // A later Material can get this address (or these program ids): it must not think its values are still there.
    auto& owners = programOwners();
    for (GLuint p : programs) {
        auto it = owners.find(p);
        if (p && it != owners.end() && it->second == this) owners.erase(it);
    }

    ShaderLoader::destroyProgram(vertexAssetKey, fragmentAssetKey);
    if (programs[GBuffer])
        ShaderLoader::destroyVariantProgram(vertexAssetKey, fragmentAssetKey, GBufferVariant::Define);
    if (programs[Instanced])
        ShaderLoader::destroyVariantProgram(vertexAssetKey, fragmentAssetKey, InstancedVariant::Define);
}

void Material::useVariant(Variant v) const
{
    const GLuint program = programs[v];
    glUseProgram(program);

    const Material*& owner = programOwners()[program];
    const bool all = owner != this;
    owner = this;
    for (size_t i = 0; i < uniforms.size(); ++i) {
        const UniformEntry& e = uniforms[i];
        if (!all && !e.dirty[v]) continue;
        e.dirty[v] = false;
        if (e.location[v] == -2)
            e.location[v] = glGetUniformLocation(program, uniformNames[i].c_str());
        if (e.location[v] != -1) uploadUniform(e.location[v], e.value);
    }
}

void Material::bindGBuffer(const glm::mat4& model,
    const glm::mat4& view,
    const glm::mat4& projection) const
{
    if (!programs[GBuffer]) return;
    useVariant(GBuffer);
    const EngineLocs& l = engineLocs[GBuffer];
    if (l.model != -1)       glUniformMatrix4fv(l.model, 1, GL_FALSE, glm::value_ptr(model));
    if (l.view != -1)        glUniformMatrix4fv(l.view, 1, GL_FALSE, glm::value_ptr(view));
    if (l.projection != -1)  glUniformMatrix4fv(l.projection, 1, GL_FALSE, glm::value_ptr(projection));
    if (l.gbufferView != -1) glUniformMatrix4fv(l.gbufferView, 1, GL_FALSE, glm::value_ptr(view));
}

void Material::bindInstanced(const glm::mat4& view, const glm::mat4& projection) const
{
    if (!programs[Instanced]) return;
    useVariant(Instanced);
    const EngineLocs& l = engineLocs[Instanced];
    if (l.view != -1)       glUniformMatrix4fv(l.view, 1, GL_FALSE, glm::value_ptr(view));
    if (l.projection != -1) glUniformMatrix4fv(l.projection, 1, GL_FALSE, glm::value_ptr(projection));
}

int Material::entryFor(const std::string& name, GLint loc)
{
    if (loc == -1) return -1;
    auto it = uniformIndex.find(name);
    if (it != uniformIndex.end()) return it->second;
    const int idx = static_cast<int>(uniforms.size());
    UniformEntry e;
    e.location[Main] = loc;
    uniforms.push_back(e);
    uniformNames.push_back(name);
    uniformIndex.emplace(name, idx);
    return idx;
}

void Material::storeAt(int handle, const UniformValue& value)
{
    if (handle < 0 || handle >= static_cast<int>(uniforms.size())) return;
    UniformEntry& e = uniforms[handle];
    // Unchanged: nothing to upload. A brand-new entry is already dirty, so it still goes up once.
    if (e.value == value) return;
    e.value = value;
    for (bool& d : e.dirty) d = true;
}

void Material::store(const std::string& name, GLint loc, const UniformValue& value)
{
    storeAt(entryFor(name, loc), value);
}

int Material::uniformHandle(const std::string& name)
{
    const GLint loc = getLocation(name);
    if (loc == -1) return -1;
    const int idx = entryFor(name, loc);
    return idx;
}

void Material::setFloat(int handle, float value) { storeAt(handle, value); }
void Material::setVec3(int handle, const glm::vec3& value) { storeAt(handle, value); }
void Material::setVec4(int handle, const glm::vec4& value) { storeAt(handle, value); }

void Material::setFloat(const std::string& name, float value) { store(name, getLocation(name), value); }
void Material::setInt(const std::string& name, int value) { store(name, getLocation(name), value); }
void Material::setIVec2(const std::string& name, const glm::ivec2& value) { store(name, getLocation(name), glm::vec2(value)); }
void Material::setVec2(const std::string& name, const glm::vec2& value) { store(name, getLocation(name), value); }
void Material::setVec3(const std::string& name, const glm::vec3& value) { store(name, getLocation(name), value); }
void Material::setVec4(const std::string& name, const glm::vec4& value) { store(name, getLocation(name), value); }
void Material::setMat4(const std::string& name, const glm::mat4& value) { store(name, getLocation(name), value); }

void Material::bind(const glm::mat4& model,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec4* instanceParams) const
{
    if (!programs[Main]) {
        Debug::Error("Material") << "Cannot bind: shader program not initialized.\n";
        return;
    }

    useVariant(Main);
    const EngineLocs& l = engineLocs[Main];
    if (l.model != -1) glUniformMatrix4fv(l.model, 1, GL_FALSE, glm::value_ptr(model));
    if (l.view != -1) glUniformMatrix4fv(l.view, 1, GL_FALSE, glm::value_ptr(view));
    if (l.projection != -1) glUniformMatrix4fv(l.projection, 1, GL_FALSE, glm::value_ptr(projection));
    if (instanceParams) {
        if (l.params0 != -1) glUniform4fv(l.params0, 1, glm::value_ptr(instanceParams[0]));
        if (l.params1 != -1) glUniform4fv(l.params1, 1, glm::value_ptr(instanceParams[1]));
    }
}

GLint Material::lookup(const std::string& name)
{
    if (!programs[Main]) return -1;

    auto it = locationCache.find(name);
    if (it != locationCache.end()) return it->second;

    const GLint loc = glGetUniformLocation(programs[Main], name.c_str());
    locationCache.emplace(name, loc);
    return loc;
}

GLint Material::getLocation(const std::string& name)
{
    const GLint loc = lookup(name);
    if (loc == -1 && warnedMissing.insert(name).second) {
        Debug::Warning("Material") << "Uniform '" << name << "' not found in shader '"
            << fragmentAssetKey << "'.\n";
    }
    return loc;
}

bool Material::hasUniform(const std::string& name)
{
    return lookup(name) != -1;
}

void Material::setIntIfPresent(const std::string& name, int value) { store(name, lookup(name), value); }
void Material::setVec3IfPresent(const std::string& name, const glm::vec3& value) { store(name, lookup(name), value); }
void Material::setFloatIfPresent(const std::string& name, float value) { store(name, lookup(name), value); }
void Material::setIVec4IfPresent(const std::string& name, const glm::ivec4& value) { store(name, lookup(name), value); }

void Material::uploadUniform(GLint location, const UniformValue& value)
{
    std::visit([location](const auto& v) {
        using T = std::decay_t<decltype(v)>;

        if constexpr (std::is_same_v<T, float>) {
            glUniform1f(location, v);
        }
        else if constexpr (std::is_same_v<T, int>) {
            glUniform1i(location, v);
        }
        else if constexpr (std::is_same_v<T, glm::vec2>) {
            glUniform2fv(location, 1, glm::value_ptr(v));
        }
        else if constexpr (std::is_same_v<T, glm::vec3>) {
            glUniform3fv(location, 1, glm::value_ptr(v));
        }
        else if constexpr (std::is_same_v<T, glm::vec4>) {
            glUniform4fv(location, 1, glm::value_ptr(v));
        }
        else if constexpr (std::is_same_v<T, glm::ivec4>) {
            glUniform4iv(location, 1, glm::value_ptr(v));
        }
        else if constexpr (std::is_same_v<T, glm::mat4>) {
            glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(v));
        }
        }, value);
}
