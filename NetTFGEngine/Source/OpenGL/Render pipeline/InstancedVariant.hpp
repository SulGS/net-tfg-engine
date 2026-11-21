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
// garbage for SSBO reads in the vertex stage (see ParticleSystem.cpp). Every MeshBuffer VAO has these attributes set
// up at load (vertex buffer binding kBindingIndex), pointing at a one-instance dummy buffer until a batch binds its own.
//
// A vertex shader opts in with `#include "engine/instancing.glsl"` and reads INSTANCE_MODEL / INSTANCE_PARAMS0 /
// INSTANCE_PARAMS1. ShaderLoader then also builds the INSTANCED variant (VertexPreamble injected after #version), where
// they come from the attributes; in the plain program they are the uniforms uModel / uInstanceParams0 /
// uInstanceParams1, which RenderSystem sets from the same MeshComponent for a draw that isn't batched. Either way the
// shader sees the same values.

#include <glm/glm.hpp>
#include "OpenGL/OpenGLIncludes.hpp"

namespace InstancedVariant
{
    inline constexpr const char* Define = "INSTANCED";
    inline constexpr const char* VertexPreamble = "#define INSTANCED 1";

    inline constexpr const char* IncludeKey = "engine/instancing.glsl";

    inline constexpr GLuint kBindingIndex = 15;   // vertex buffer binding; 0-3 belong to the per-vertex attributes
    inline constexpr GLuint kFirstLocation = 8;
    inline constexpr GLuint kLocationCount = 6;   // 4 model columns + 2 params

    struct Instance {
        glm::mat4 model;
        glm::vec4 params0;
        glm::vec4 params1;
    };
    static_assert(sizeof(Instance) == 96, "Instance layout must match the attribute formats below");

    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_INSTANCING_GLSL
#define ENGINE_INSTANCING_GLSL
// ---- Instancing (engine/instancing.glsl, see InstancedVariant.hpp) ----
#ifdef INSTANCED
layout(location = 8)  in mat4 iModel;     // 8..11
layout(location = 12) in vec4 iParams0;
layout(location = 13) in vec4 iParams1;
#define INSTANCE_MODEL   iModel
#define INSTANCE_PARAMS0 iParams0
#define INSTANCE_PARAMS1 iParams1
#else
uniform mat4 uModel;
uniform vec4 uInstanceParams0;
uniform vec4 uInstanceParams1;
#define INSTANCE_MODEL   uModel
#define INSTANCE_PARAMS0 uInstanceParams0
#define INSTANCE_PARAMS1 uInstanceParams1
#endif
#endif
)GLSL";

    // One zeroed instance: what the VAOs read at kBindingIndex outside instanced draws (no shader reads it then, but an
    // enabled attribute must always have a buffer behind it). Created on first use on the render thread and kept for
    // the process (96 bytes).
    inline GLuint DummyInstanceBuffer()
    {
        static GLuint buffer = 0;
        if (!buffer) {
            const Instance zero{};
            glGenBuffers(1, &buffer);
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof(Instance), &zero, GL_STATIC_DRAW);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
        }
        return buffer;
    }

    // Declares the per-instance attributes on the currently bound VAO (call while building it).
    inline void SetupVertexArray()
    {
        for (GLuint i = 0; i < kLocationCount; ++i) {
            const GLuint loc = kFirstLocation + i;
            glVertexAttribFormat(loc, 4, GL_FLOAT, GL_FALSE, i * sizeof(glm::vec4));
            glVertexAttribBinding(loc, kBindingIndex);
            glEnableVertexAttribArray(loc);
        }
        glVertexBindingDivisor(kBindingIndex, 1);
        glBindVertexBuffer(kBindingIndex, DummyInstanceBuffer(), 0, sizeof(Instance));
    }
}
