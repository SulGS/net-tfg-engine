#include "ShaderCompiler.hpp"
#include "Utils/UserDataPath.hpp"

#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <spirv-reflect/spirv_reflect.h>
#include <spirv_cross/spirv_glsl.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

namespace rhi::shaders
{
namespace
{
    bool g_initialized = false;

    EShLanguage ToLang(ShaderStage s)
    {
        switch (s) {
        case ShaderStage::Fragment: return EShLangFragment;
        case ShaderStage::Compute:  return EShLangCompute;
        default:                    return EShLangVertex;
        }
    }
    const char* StageName(ShaderStage s)
    {
        switch (s) {
        case ShaderStage::Fragment: return "fragment";
        case ShaderStage::Compute:  return "compute";
        default:                    return "vertex";
        }
    }

    // ---- GLSL -> SPIR-V ----------------------------------------------------------------------------------------------
    bool ToSpirv(const std::vector<ShaderSource>& sources, std::vector<std::vector<uint32_t>>& spirv, std::string& log)
    {
        std::vector<std::unique_ptr<glslang::TShader>> shaders;   // outlive the program
        glslang::TProgram program;
        const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        bool ok = true;
        for (const ShaderSource& s : sources) {
            auto shader = std::make_unique<glslang::TShader>(ToLang(s.stage));
            const char* code = s.code.c_str();
            shader->setStrings(&code, 1);
            shader->setEnvInput(glslang::EShSourceGlsl, ToLang(s.stage), glslang::EShClientVulkan, 100);
            shader->setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_2);
            shader->setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_5);
            if (!shader->parse(GetDefaultResources(), 450, false, messages)) {
                log += std::string(StageName(s.stage)) + " shader: " + shader->getInfoLog() + "\n";
                ok = false;
            }
            program.addShader(shader.get());
            shaders.push_back(std::move(shader));
        }
        if (ok && !program.link(messages)) {
            log += std::string("link: ") + program.getInfoLog() + "\n";
            ok = false;
        }
        if (!ok) return false;

        spirv.clear();
        for (const ShaderSource& s : sources) {
            std::vector<uint32_t> words;
            glslang::SpvOptions options;
            options.disableOptimizer = true;
            spv::SpvBuildLogger logger;
            glslang::GlslangToSpv(*program.getIntermediate(ToLang(s.stage)), words, &logger, &options);
            if (words.empty()) {
                log += "SPIR-V generation failed: " + logger.getAllMessages() + "\n";
                return false;
            }
            spirv.push_back(std::move(words));
        }
        return true;
    }

    // ---- SPIR-V cache ------------------------------------------------------------------------------------------------
    constexpr uint32_t kCacheMagic = 0x4B56544Eu;   // "NTVK"
    constexpr const char* kCompilerTag = "nettfg-shaders-1|glslang 14.3|spirv 1.5";   // bump when ToSpirv changes

    uint64_t Fnv(uint64_t h, const void* data, size_t n)
    {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
        return h;
    }

    std::filesystem::path CacheFile(uint64_t key)
    {
        const std::filesystem::path dir = UserDataPath::Directory();
        if (dir.empty()) return {};
        char name[40];
        std::snprintf(name, sizeof(name), "%016llx.spv", static_cast<unsigned long long>(key));
        return dir / "shader_cache" / name;
    }

    bool LoadCache(uint64_t key, size_t stageCount, std::vector<std::vector<uint32_t>>& spirv)
    {
        const auto path = CacheFile(key);
        if (path.empty()) return false;
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        uint32_t magic = 0, count = 0;
        f.read(reinterpret_cast<char*>(&magic), 4);
        f.read(reinterpret_cast<char*>(&count), 4);
        if (!f || magic != kCacheMagic || count != stageCount) return false;
        spirv.assign(count, {});
        for (auto& stage : spirv) {
            uint32_t words = 0;
            f.read(reinterpret_cast<char*>(&words), 4);
            if (!f || words == 0 || words > (64u << 20)) return false;
            stage.resize(words);
            f.read(reinterpret_cast<char*>(stage.data()), static_cast<std::streamsize>(words) * 4);
            if (!f) return false;
        }
        return true;
    }

    void StoreCache(uint64_t key, const std::vector<std::vector<uint32_t>>& spirv)
    {
        const auto path = CacheFile(key);
        if (path.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        const std::string tmp = path.string() + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) return;
            const uint32_t magic = kCacheMagic, count = static_cast<uint32_t>(spirv.size());
            f.write(reinterpret_cast<const char*>(&magic), 4);
            f.write(reinterpret_cast<const char*>(&count), 4);
            for (const auto& stage : spirv) {
                const uint32_t words = static_cast<uint32_t>(stage.size());
                f.write(reinterpret_cast<const char*>(&words), 4);
                f.write(reinterpret_cast<const char*>(stage.data()), static_cast<std::streamsize>(words) * 4);
            }
            if (!f) return;
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) std::filesystem::remove(tmp, ec);
    }

    // ---- Reflection --------------------------------------------------------------------------------------------------
    struct ReflectedModule {
        SpvReflectShaderModule module{};
        bool ok = false;
        explicit ReflectedModule(const std::vector<uint32_t>& spirv)
        {
            ok = spvReflectCreateShaderModule(spirv.size() * 4, spirv.data(), &module) == SPV_REFLECT_RESULT_SUCCESS;
        }
        ~ReflectedModule() { if (ok) spvReflectDestroyShaderModule(&module); }
        ReflectedModule(const ReflectedModule&) = delete;
        ReflectedModule& operator=(const ReflectedModule&) = delete;
    };

    bool ReflectBinding(const SpvReflectDescriptorBinding& rb, Binding& b, std::string& log)
    {
        b.set = static_cast<int>(rb.set);
        if (b.name.empty()) {
            // A block without an instance name: its type's name.
            b.name = rb.name ? rb.name : "";
            if (b.name.empty() && rb.type_description && rb.type_description->type_name) b.name = rb.type_description->type_name;
        }
        b.slot.binding = static_cast<int>(rb.binding);
        switch (rb.descriptor_type) {
        case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: b.slot.type = BindingType::Texture; break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:          b.slot.type = BindingType::StorageImage; break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:         b.slot.type = BindingType::StorageBuffer; return true;
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER:         b.slot.type = BindingType::UniformBuffer; return true;
        default:
            log += "unsupported descriptor type in '" + b.name + "'\n";
            return false;
        }
        const bool arrayed = rb.image.arrayed != 0;
        b.slot.dim = rb.image.dim == SpvDim3D ? TextureType::Tex3D
            : rb.image.dim == SpvDimCube ? (arrayed ? TextureType::CubeArray : TextureType::Cube)
            : rb.image.ms != 0 ? TextureType::Tex2DMS : arrayed ? TextureType::Tex2DArray : TextureType::Tex2D;
        b.slot.depthCompare = rb.image.depth == 1;
        return true;
    }

    BaseType BaseOf(const SpvReflectInterfaceVariable& v)
    {
        const SpvReflectTypeFlags f = v.type_description ? v.type_description->type_flags : 0;
        if (f & SPV_REFLECT_TYPE_FLAG_FLOAT) return BaseType::Float;
        if (f & SPV_REFLECT_TYPE_FLAG_BOOL)  return BaseType::Bool;
        if (f & SPV_REFLECT_TYPE_FLAG_INT)   return v.numeric.scalar.signedness ? BaseType::Int : BaseType::UInt;
        return BaseType::Float;
    }

    bool Reflect(CompiledProgram& out)
    {
        std::map<std::pair<uint32_t, uint32_t>, Binding> merged;
        for (size_t s = 0; s < out.spirv.size(); ++s) {
            const ReflectedModule m(out.spirv[s]);
            if (!m.ok) { out.log += "SPIR-V reflection failed\n"; return false; }

            uint32_t count = 0;
            spvReflectEnumerateDescriptorBindings(&m.module, &count, nullptr);
            std::vector<SpvReflectDescriptorBinding*> bindings(count);
            spvReflectEnumerateDescriptorBindings(&m.module, &count, bindings.data());
            for (const SpvReflectDescriptorBinding* rb : bindings) {
                if (rb->set != static_cast<uint32_t>(kSetConstants)) {
                    if (!ReflectBinding(*rb, merged[{ rb->set, rb->binding }], out.log)) return false;
                    continue;
                }
                const int slot = static_cast<int>(rb->binding);
                const bool known = std::any_of(out.constants.begin(), out.constants.end(), [&](const UniformBlock& b) { return b.slot == slot; });
                if (known) continue;   // the same block in another stage
                UniformBlock block;
                block.slot = slot;
                block.size = std::max(rb->block.padded_size, rb->block.size);
                for (uint32_t i = 0; i < rb->block.member_count; ++i) {
                    const SpvReflectBlockVariable& v = rb->block.members[i];
                    block.members.push_back({ v.name ? v.name : "", v.offset, v.size });
                }
                out.constants.push_back(std::move(block));
            }

            const bool vertex = out.stages[s] == ShaderStage::Vertex;
            if (!vertex && out.stages[s] != ShaderStage::Fragment) continue;
            const auto enumerate = vertex ? spvReflectEnumerateInputVariables : spvReflectEnumerateOutputVariables;
            enumerate(&m.module, &count, nullptr);
            std::vector<SpvReflectInterfaceVariable*> variables(count);
            enumerate(&m.module, &count, variables.data());
            for (const SpvReflectInterfaceVariable* v : variables) {
                if (v->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) continue;
                if (vertex) out.vertexInputs.push_back({ v->location, std::max(1u, v->numeric.matrix.column_count), BaseOf(*v) });
                else if (v->location < 32) out.fragmentOutputs |= 1u << v->location;
            }
        }
        for (auto& [key, b] : merged) out.bindings.push_back(std::move(b));
        return true;
    }

    bool CheckLayouts(CompiledProgram& out, const SetLayouts& sets)
    {
        bool ok = true;
        for (const Binding& b : out.bindings) {
            const std::vector<BindingSlot>* layout = b.set == kSetFrame ? sets.frame : sets.resources;
            if (b.set == kSetResources && !layout) continue;   // its layout is made from what it declares
            const bool found = layout && std::any_of(layout->begin(), layout->end(), [&](const BindingSlot& s) {
                return s.type == b.slot.type && s.binding == b.slot.binding; });
            if (found) continue;
            out.log += "'" + b.name + "' (set " + std::to_string(b.set) + ", binding " + std::to_string(b.slot.binding)
                + ") isn't in the program's layouts\n";
            ok = false;
        }
        return ok;
    }
}

void Initialize()
{
    if (g_initialized) return;
    glslang::InitializeProcess();
    g_initialized = true;
}

void Shutdown()
{
    if (!g_initialized) return;
    glslang::FinalizeProcess();
    g_initialized = false;
}

bool Compile(const std::vector<ShaderSource>& sources, const SetLayouts& sets, CompiledProgram& out)
{
    Initialize();
    out = CompiledProgram{};
    out.key = Fnv(14695981039346656037ull, kCompilerTag, std::strlen(kCompilerTag));
    for (const ShaderSource& s : sources) {
        out.stages.push_back(s.stage);
        if (s.stage == ShaderStage::Compute) out.compute = true;
        const uint64_t head[2] = { static_cast<uint64_t>(s.stage), s.code.size() };
        out.key = Fnv(out.key, head, sizeof(head));
        out.key = Fnv(out.key, s.code.data(), s.code.size());
    }
    if (!LoadCache(out.key, sources.size(), out.spirv)) {
        if (!ToSpirv(sources, out.spirv, out.log)) return false;
        StoreCache(out.key, out.spirv);
    }
    return Reflect(out) && CheckLayouts(out, sets);
}

int GLNumber(int set, const std::vector<BindingSlot>& layout, BindingType type, int binding)
{
    int rank = 0;
    bool found = false;
    for (const BindingSlot& s : layout) {
        if (s.type != type) continue;
        if (s.binding == binding) found = true;
        else if (s.binding < binding) ++rank;
    }
    if (!found) return -1;
    if (set != kSetFrame) return rank;
    switch (type) {   // after the resources set's
    case BindingType::Texture:       return 16 + rank;
    case BindingType::StorageBuffer: return 4 + rank;
    case BindingType::UniformBuffer: return 8 + rank;
    default:                         return 4 + rank;
    }
}

std::vector<std::string> ToOpenGL(const CompiledProgram& program, const std::vector<BindingSlot>& frame,
                                  const std::vector<BindingSlot>& resources, std::string& log)
{
    std::vector<std::string> out;
    for (size_t s = 0; s < program.spirv.size(); ++s) {
        try {
            spirv_cross::CompilerGLSL compiler(program.spirv[s]);
            spirv_cross::CompilerGLSL::Options options;
            options.version = 430;
            options.es = false;
            options.vulkan_semantics = false;
            options.vertex.fixup_clipspace = true;   // clip z [0, w] -> OpenGL's [-w, w], at the end of main
            compiler.set_common_options(options);

            const spirv_cross::ShaderResources r = compiler.get_shader_resources();
            auto number = [&](const spirv_cross::SmallVector<spirv_cross::Resource>& list, BindingType type) {
                for (const spirv_cross::Resource& x : list) {
                    const int set = static_cast<int>(compiler.get_decoration(x.id, spv::DecorationDescriptorSet));
                    const int binding = static_cast<int>(compiler.get_decoration(x.id, spv::DecorationBinding));
                    const int n = set == kSetConstants ? GLConstantNumber(static_cast<ConstantSlot>(binding))
                        : GLNumber(set, set == kSetFrame ? frame : resources, type, binding);
                    compiler.unset_decoration(x.id, spv::DecorationDescriptorSet);
                    compiler.set_decoration(x.id, spv::DecorationBinding, static_cast<uint32_t>(std::max(n, 0)));
                }
            };
            number(r.sampled_images, BindingType::Texture);
            number(r.storage_images, BindingType::StorageImage);
            number(r.uniform_buffers, BindingType::UniformBuffer);
            number(r.storage_buffers, BindingType::StorageBuffer);
            // gl_Layer outside a geometry shader is an extension in GL, and SPIRV-Cross doesn't ask for it.
            compiler.update_active_builtins();
            if (program.stages[s] == ShaderStage::Vertex && compiler.has_active_builtin(spv::BuiltInLayer, spv::StorageClassOutput))
                compiler.require_extension("GL_ARB_shader_viewport_layer_array");
            out.push_back(compiler.compile());
        } catch (const spirv_cross::CompilerError& e) {
            log += std::string(StageName(program.stages[s])) + " shader to OpenGL: " + e.what() + "\n";
            return {};
        }
    }
    return out;
}
}
