#ifndef MATERIAL_HPP
#define MATERIAL_HPP

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "Render/RenderIncludes.hpp"
#include "Render/Render pipeline/DrawUniforms.hpp"
#include "ShaderLoader.hpp"
#include "Utils/AssetManager.hpp"

// Owns a shader program (plus its GBuffer / instanced variants) and the values of its parameters; multiple meshes can
// share one Material via shared_ptr.
//
// Parameters are the members of the shader's blocks at rhi::ConstantSlot::Material (fragment stage) and MaterialVertex
// (vertex stage). They are written by name into a CPU copy of each block, laid out as the compiler reports it, and sent
// whole when the material is bound. A name both blocks have (uTime) is written to both. Hot callers can resolve a name
// once with uniformHandle() and set by handle, with no string hashing per frame.
class Material {
public:
    Material(const std::string& vertexShaderAsset,
        const std::string& fragmentShaderAsset);
    ~Material();

    Material(const Material&) = delete;
    Material& operator=(const Material&) = delete;

    void setFloat(const std::string& name, float value) { set(uniformHandle(name), value); }
    void setInt(const std::string& name, int value) { set(uniformHandle(name), value); }
    void setIVec2(const std::string& name, const glm::ivec2& value) { set(uniformHandle(name), value); }
    void setVec2(const std::string& name, const glm::vec2& value) { set(uniformHandle(name), value); }
    void setVec3(const std::string& name, const glm::vec3& value) { set(uniformHandle(name), value); }
    void setVec4(const std::string& name, const glm::vec4& value) { set(uniformHandle(name), value); }
    void setMat4(const std::string& name, const glm::mat4& value) { set(uniformHandle(name), value); }

    // Handle of a parameter for the setters below: -1 when the shader doesn't have it (warns once, like the setters
    // above: likely a typo). Stable for the Material's life.
    int uniformHandle(const std::string& name);
    void setFloat(int handle, float value) { set(handle, value); }
    void setVec3(int handle, const glm::vec3& value) { set(handle, value); }
    void setVec4(int handle, const glm::vec4& value) { set(handle, value); }

    // For parameters the ENGINE offers every material, which a shader needn't have: these skip silently.
    bool hasUniform(const std::string& name) const { return lookup(name) != -1; }
    void setVec3IfPresent(const std::string& name, const glm::vec3& value) { set(lookup(name), value); }

    // Set the pipeline of `pass` (RenderLayouts::MeshPass), the per-draw block and the parameters, inside a render pass.
    // False when there is nothing to draw with (the shader failed to build): skip the draw.
    bool bind(int pass, const DrawUniforms::Block& draw) const { return bindVariant(Main, pass, draw); }
    // GBuffer variant (see Render pipeline/GBufferVariant.hpp): built automatically when the fragment shader handles
    // GBUFFER_PASS.
    bool hasGBufferProgram() const { return bool(programs[GBuffer]); }
    bool bindGBuffer(int pass, const DrawUniforms::Block& draw) const { return bindVariant(GBuffer, pass, draw); }
    // Instanced variant (Render pipeline/InstancedVariant.hpp): built when the vertex shader includes
    // engine/instancing.glsl. The model matrix and per-instance params come from the instance vertex buffer.
    bool hasInstancedProgram() const { return bool(programs[Instanced]); }
    bool bindInstanced(int pass, const DrawUniforms::Block& draw) const { return bindVariant(Instanced, pass, draw); }

    rhi::Program getProgram() const { return programs[Main]; }

private:
    enum Variant { Main = 0, GBuffer = 1, Instanced = 2, kVariants = 3 };

    rhi::Program programs[kVariants] = {};

    // Asset keys - stored so the destructor can release the cached programs
    std::string vertexAssetKey;
    std::string fragmentAssetKey;

    struct ParamBlock {
        rhi::ConstantSlot    slot;
        std::vector<uint8_t> data;
    };
    struct Param {
        // Where it is in each of `blocks` (size 0 = not there).
        struct { uint32_t offset = 0, size = 0; } in[2];
    };
    std::vector<ParamBlock> blocks;   // up to 2
    std::vector<Param> params;
    std::unordered_map<std::string, int> paramIndex;
    std::unordered_set<std::string> warnedMissing;

    int lookup(const std::string& name) const;
    void write(int handle, const void* value, size_t size);
    template <typename T> void set(int handle, const T& value) { write(handle, &value, sizeof(T)); }

    bool bindVariant(Variant v, int pass, const DrawUniforms::Block& draw) const;
};

#endif // MATERIAL_HPP
