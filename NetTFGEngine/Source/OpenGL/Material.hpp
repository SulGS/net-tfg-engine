#ifndef MATERIAL_HPP
#define MATERIAL_HPP

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>
#include "OpenGLIncludes.hpp"
#include "ShaderLoader.hpp"
#include "Utils/AssetManager.hpp"

using UniformValue = std::variant<
    float,
    glm::vec2,
    glm::vec3,
    glm::vec4,
    glm::mat4,
    int,
    glm::ivec4
>;

// Owns a shader program (plus its GBuffer / instanced variants) and all uniform state for it; multiple meshes can
// share one Material via shared_ptr.
//
// Uniforms live in a flat array, resolved to their location once per program. bind() uploads only what changed since
// this Material last bound that program, unless another Material used the same program in between (programs are
// shared through ShaderLoader's cache, and GL keeps uniform values per program): then it uploads all of them. Hot
// callers can resolve a name once with uniformHandle() and set by handle, with no string hashing per frame.
class Material {
public:
    Material(const std::string& vertexShaderAsset,
        const std::string& fragmentShaderAsset);
    ~Material();

    Material(const Material&) = delete;
    Material& operator=(const Material&) = delete;

    // typed setters (location is looked up and cached on first call)
    void setFloat(const std::string& name, float value);
    void setInt(const std::string& name, int value);
	void setIVec2(const std::string& name, const glm::ivec2& value);
    void setVec2(const std::string& name, const glm::vec2& value);
    void setVec3(const std::string& name, const glm::vec3& value);
    void setVec4(const std::string& name, const glm::vec4& value);
    void setMat4(const std::string& name, const glm::mat4& value);

    // Handle of a uniform for the setters below: -1 when the shader doesn't have it (warns once, like the setters
    // above). Stable for the Material's life.
    int uniformHandle(const std::string& name);
    void setFloat(int handle, float value);
    void setVec3(int handle, const glm::vec3& value);
    void setVec4(int handle, const glm::vec4& value);

    // For uniforms the ENGINE offers every material: shaders may not use them and the compiler strips unused ones, so
    // missing is not an error. The setters above warn (likely a typo); these skip silently.
    bool hasUniform(const std::string& name);
    void setIntIfPresent(const std::string& name, int value);
    void setVec3IfPresent(const std::string& name, const glm::vec3& value);
    void setFloatIfPresent(const std::string& name, float value);
    void setIVec4IfPresent(const std::string& name, const glm::ivec4& value);

    // Engine texture slots (Mesh.cpp: 0 albedo, 1 normal, 2 metallic/roughness, 3 occlusion, 4 emissive): whether the
    // shader samples them. Resolved once at creation; their sampler units are fixed then too.
    bool usesTextureSlot(int slot) const { return slot >= 0 && slot < kTextureSlots && texSlotUsed[slot]; }

    // Bind the shader and push the uniforms that changed to the GPU.
    // Engine uniforms (model/view/projection) are passed in here so they
    // can be set every frame without the caller touching the uniform map. `instanceParams` (2 vec4, may be null) feed
    // uInstanceParams0/1: what an instanced draw would read per instance (InstancedVariant.hpp).
    void bind(const glm::mat4& model,
        const glm::mat4& view,
        const glm::mat4& projection,
        const glm::vec4* instanceParams = nullptr) const;

    GLuint getProgram() const { return programs[Main]; }

    // GBuffer variant (see Render pipeline/GBufferVariant.hpp): built automatically when the fragment shader handles
    // GBUFFER_PASS. bindGBuffer() is bind() for that program: same engine matrices and the same uniform values.
    bool hasGBufferProgram() const { return programs[GBuffer] != 0; }
    void bindGBuffer(const glm::mat4& model,
        const glm::mat4& view,
        const glm::mat4& projection) const;

    // Instanced variant (Render pipeline/InstancedVariant.hpp): built when the vertex shader includes
    // engine/instancing.glsl. The model matrix and per-instance params come from the instance vertex buffer.
    bool hasInstancedProgram() const { return programs[Instanced] != 0; }
    void bindInstanced(const glm::mat4& view, const glm::mat4& projection) const;

    // Fixed sampler units of the engine's texture inputs (PBR maps, shadows, SSAO, environment), set once on a
    // program right after it's linked. Also used by RenderSystem on its own GBuffer shader.
    static void ApplyEngineSamplerUnits(GLuint program);

    static constexpr int kTextureSlots = 5;

private:
    enum Variant { Main = 0, GBuffer = 1, Instanced = 2, kVariants = 3 };

    // Engine matrices of one program variant (-1 = absent).
    struct EngineLocs {
        GLint model = -1, view = -1, projection = -1, gbufferView = -1, params0 = -1, params1 = -1;
    };

    GLuint programs[kVariants] = {};
    EngineLocs engineLocs[kVariants];

    // Asset keys - stored so the destructor and clone can reference the cache
    std::string vertexAssetKey;
    std::string fragmentAssetKey;

    bool texSlotUsed[kTextureSlots] = {};

    // User uniforms, in the order they were first set.
    struct UniformEntry {
        mutable GLint location[kVariants] = { -2, -2, -2 };   // per program variant; -2 = not looked up yet
        UniformValue value;
        mutable bool dirty[kVariants] = { true, true, true };  // changed since the last upload to that program
    };
    std::vector<UniformEntry> uniforms;
    std::unordered_map<std::string, int> uniformIndex;   // name -> index in uniforms (only while setting by name)
    std::vector<std::string> uniformNames;               // index -> name (variant program lookups)

    // Uniform locations in the main program by name, misses (-1) included, so each name costs one
    // glGetUniformLocation for the life of the material instead of one per call.
    std::unordered_map<std::string, GLint> locationCache;
    std::unordered_set<std::string> warnedMissing;

    // Silent lookup through the cache. -1 if the uniform doesn't exist in the shader.
    GLint lookup(const std::string& name);

    // lookup() that warns, once per name, when the uniform is missing.
    GLint getLocation(const std::string& name);

    // Index of the entry for `name` (created at `loc` if new), or -1 when loc == -1.
    int entryFor(const std::string& name, GLint loc);
    void store(const std::string& name, GLint loc, const UniformValue& value);
    void storeAt(int handle, const UniformValue& value);

    // glUseProgram + the user uniforms that variant still needs.
    void useVariant(Variant v) const;

    static EngineLocs ResolveEngineLocs(GLuint program);

    // Push a single UniformEntry to the GPU (dispatches on variant type)
    static void uploadUniform(GLint location, const UniformValue& value);

    // Which Material last uploaded its uniforms into each program (see the class comment).
    static std::unordered_map<GLuint, const Material*>& programOwners();
};

#endif // MATERIAL_HPP
