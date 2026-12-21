#pragma once
// PER-DRAW UNIFORM BLOCK of the mesh shaders (rhi::ConstantSlot::Draw): the matrices and per-instance parameters that
// Material::bind sends before each draw. `#include "engine/draw.glsl"` in any stage that needs them; an instanced draw
// reads the model and the parameters from the instance attributes instead (InstancedVariant.hpp).

#include <glm/glm.hpp>

namespace DrawUniforms
{
    inline constexpr const char* IncludeKey = "engine/draw.glsl";

    struct Block {
        glm::mat4 model{ 1.0f };
        glm::mat4 view{ 1.0f };
        glm::mat4 projection{ 1.0f };
        glm::vec4 instanceParams0{ 0.0f };
        glm::vec4 instanceParams1{ 0.0f };
        glm::mat4 prevModel{ 1.0f };
        glm::vec4 time{ 0.0f };          // x = seconds since the last frame (0 while the scene is frozen)
    };
    static_assert(sizeof(Block) == 304, "DrawUniforms::Block must match the std140 layout of EngineDraw");

    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_DRAW_GLSL
#define ENGINE_DRAW_GLSL
// ---- Per-draw uniforms (engine/draw.glsl, see DrawUniforms.hpp) ----
layout(set = 2, binding = 0, std140) uniform EngineDraw {
    mat4 uModel;
    mat4 uView;
    mat4 uProjection;
    vec4 uInstanceParams0;
    vec4 uInstanceParams1;
    mat4 uPrevModel;        // uModel one frame ago (GBuffer pass; the same as uModel elsewhere)
    vec4 uDrawTime;         // x = seconds between that frame and this one
};
#endif
)GLSL";
}
