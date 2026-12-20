#pragma once
// The shader pipeline both backends share. The engine's and the game's shaders are Vulkan GLSL (#version 450, explicit
// set/binding/location, clip z in [0, w]):
//
//     GLSL --glslang--> SPIR-V --SPIRV-Reflect--> bindings, constant blocks, vertex inputs
//                          |
//                          +--> Vulkan: vkCreateShaderModule, as it is
//                          +--> OpenGL: SPIRV-Cross --> GLSL 4.30 (ToOpenGL)
//
// The SPIR-V is cached on disk, keyed by the sources. Render thread only (glslang's process state is initialised once).

#include <cstdint>
#include <string>
#include <vector>
#include "RHI/RHI.hpp"

namespace rhi::shaders
{
    inline constexpr int kSetConstants = 2;   // after kSetFrame and kSetResources: the ConstantSlot blocks

    enum class BaseType : uint8_t { Float, Int, UInt, Bool };

    // A resource of set 0 or 1, as the shaders declare it.
    struct Binding {
        int         set = 0;
        BindingSlot slot;
        std::string name;
    };

    struct VertexInput {
        uint32_t location = 0;
        uint32_t locations = 1;        // a matrix takes one per column
        BaseType base = BaseType::Float;
    };

    struct CompiledProgram {
        uint64_t                           key = 0;        // hash of the sources (and of the compiler's version)
        bool                               compute = false;
        std::vector<ShaderStage>           stages;
        std::vector<std::vector<uint32_t>> spirv;          // per stage, entry point "main"
        std::vector<Binding>               bindings;       // merged across stages
        std::vector<UniformBlock>          constants;      // set kSetConstants; UniformBlock::slot is the binding
        std::vector<VertexInput>           vertexInputs;
        uint32_t                           fragmentOutputs = 0;   // bit per color location written
        std::string                        log;            // errors
    };

    // Slots of the program's shared layouts; null = none (resources: whatever the shaders declare).
    struct SetLayouts {
        const std::vector<BindingSlot>* frame = nullptr;
        const std::vector<BindingSlot>* resources = nullptr;
    };

    void Initialize();
    void Shutdown();

    // Compiles (or loads from the cache) and reflects. False with `log` filled on an error, or when the shaders declare
    // something the layouts given don't have.
    bool Compile(const std::vector<ShaderSource>& stages, const SetLayouts& sets, CompiledProgram& out);

    // OpenGL has no sets, and numbers textures, images, uniform and storage buffers apart, with few of each (8 storage
    // buffers guaranteed). A binding's GL number is its rank among those of its type in its set's layout, after a fixed
    // base per set: the same in every program that shares the layout. -1 when the layout doesn't have it.
    int GLNumber(int set, const std::vector<BindingSlot>& layout, BindingType type, int binding);

    // The ConstantSlot blocks, uniform buffers too.
    inline constexpr int GLConstantNumber(ConstantSlot slot) { return 12 + static_cast<int>(slot); }

    // GLSL 4.30 of every stage, with those numbers. `frame` / `resources`: the slots of sets 0 and 1. Empty on an error.
    std::vector<std::string> ToOpenGL(const CompiledProgram& program, const std::vector<BindingSlot>& frame,
                                      const std::vector<BindingSlot>& resources, std::string& log);
}
