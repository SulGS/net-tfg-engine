#pragma once
// INSTANCED DRAWING. The arena repeats a few meshes many times (121 pillars, 25 tiles, 220 laser beams), each one a
// draw of its own in every pass. RenderSystem now groups the draws that share a MeshBuffer and a Material and issues
// one glDrawElementsInstanced per group, with the per-instance data in a vertex buffer:
//
//   locations 8-11  mat4 model
//   location  12    vec4 params0   free per-instance values (MeshComponent::instanceParams[0])
//   location  13    vec4 params1   (MeshComponent::instanceParams[1])
//
// Vertex ATTRIBUTES with divisor 1, not an SSBO indexed by gl_InstanceID: an old AMD driver (Radeon 520) returned
// garbage for SSBO reads in the vertex stage (see ParticleSystem.cpp). Instanced pipelines have their own vertex layout
// (RenderLayouts::MeshInstanced) that reads them from vertex buffer binding kBindingIndex.
//
// A vertex shader opts in with `#include "engine/instancing.glsl"` and reads INSTANCE_MODEL / INSTANCE_PARAMS0 /
// INSTANCE_PARAMS1. ShaderLoader then also builds the INSTANCED variant (VertexPreamble injected after #version), where
// they come from the attributes; in the plain program they are members of the per-draw block (DrawUniforms.hpp), which
// RenderSystem fills from the same MeshComponent for a draw that isn't batched. Either way the shader sees the same.

#include <glm/glm.hpp>
#include <vector>
#include "Render/RenderIncludes.hpp"

namespace InstancedVariant
{
    inline constexpr const char* Define = "INSTANCED";
    inline constexpr const char* VertexPreamble = "#define INSTANCED 1";

    inline constexpr const char* IncludeKey = "engine/instancing.glsl";

    inline constexpr uint32_t kBindingIndex = 15;   // vertex buffer binding; 0-3 belong to the per-vertex attributes
    inline constexpr uint32_t kFirstLocation = 8;
    inline constexpr uint32_t kLocationCount = 6;   // 4 model columns + 2 params

    struct Instance {
        glm::mat4 model;
        glm::vec4 params0;
        glm::vec4 params1;
    };
    static_assert(sizeof(Instance) == 96, "Instance layout must match the attribute formats below");

    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_INSTANCING_GLSL
#define ENGINE_INSTANCING_GLSL
#include "engine/draw.glsl"   // uModel, uView, uProjection, uInstanceParams0/1
// ---- Instancing (engine/instancing.glsl, see InstancedVariant.hpp) ----
#ifdef INSTANCED
layout(location = 8)  in mat4 iModel;     // 8..11
layout(location = 12) in vec4 iParams0;
layout(location = 13) in vec4 iParams1;
#define INSTANCE_MODEL   iModel
#define INSTANCE_PARAMS0 iParams0
#define INSTANCE_PARAMS1 iParams1
#else
#define INSTANCE_MODEL   uModel
#define INSTANCE_PARAMS0 uInstanceParams0
#define INSTANCE_PARAMS1 uInstanceParams1
#endif
#endif
)GLSL";

    // The per-instance attributes and their binding, appended to a vertex layout.
    inline void AppendInstanceLayout(rhi::VertexLayout& layout)
    {
        for (uint32_t i = 0; i < kLocationCount; ++i)
            layout.attributes.push_back({ kFirstLocation + i, kBindingIndex, rhi::VertexFormat::Float4,
                                          static_cast<uint32_t>(i * sizeof(glm::vec4)) });
        layout.bindings.push_back({ kBindingIndex, static_cast<uint32_t>(sizeof(Instance)), true });
    }
}
