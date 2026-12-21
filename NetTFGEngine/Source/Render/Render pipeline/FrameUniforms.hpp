#pragma once
// PER-FRAME UNIFORM BLOCK. The lighting state every lit material reads (camera, light / shadow counts, Forward+ grid,
// environment, PCSS taps) used to be ~20 uniforms set by name on every Material before every draw, through the
// Material's string map, and uploaded again each time: the default material is shared, so the same values were
// rewritten and re-sent once per mesh. Now RenderSystem fills this struct and uploads it once per viewpoint
// (RenderSystem::BindLightingInputs: the camera view, and each reflection probe face) into the frame group (RenderLayouts::kUboFrame).
//
// GLSL side: `#include "engine/frame.glsl"` (env_lighting.glsl and light_grid.glsl include it themselves; it has an
// include guard). The members keep their old uniform names, so shader code reads them exactly as before.
//
// The slots of the lighting inputs are listed in RenderLayouts.hpp.

#include <glm/glm.hpp>
#include <cstdint>

namespace FrameUniforms
{
    inline constexpr const char* IncludeKey = "engine/frame.glsl";

    // std140: every member below is 4 bytes or a 16-byte-aligned vec4/ivec4, laid out to match the GLSL block 1:1.
    struct alignas(16) Block {
        glm::vec3 cameraPos;      int32_t shadowCount;
        int32_t lightCount;       int32_t shadowRes;       int32_t dirShadowRes;    int32_t ssaoScale;
        glm::ivec4 shadowSamples;
        int32_t lightGridEnabled; int32_t lightGridTilesX; int32_t envEnabled;      int32_t envProbeCount;
        float envMaxLod;          float envIntensity;      int32_t envDebugView;    float envSkyStandIn;
        glm::vec4 noise;          // x = NoiseOffset of this frame, y = 1: there are contact shadows, z = 1: decals
        glm::vec4 fogDepthPlane, fogParams;
    };
    static_assert(sizeof(Block) == 128, "FrameUniforms::Block must match the std140 layout of EngineFrame");

    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_FRAME_GLSL
#define ENGINE_FRAME_GLSL
// ---- Per-frame uniforms (engine/frame.glsl, see FrameUniforms.hpp) ----
layout(set = 0, binding = 0, std140) uniform EngineFrame {
    vec3  uCameraPos;        int uShadowCount;
    int   uLightCount;       int uShadowRes;        int uDirShadowRes;   int uSSAOScale;
    ivec4 uShadowSamples;    // PCSS taps: x/y point blocker search / PCF, z/w directional (shadow filter quality)
    int   uLightGridEnabled; int uLightGridTilesX;  int uEnvEnabled;     int uEnvProbeCount;
    float uEnvMaxLod;        float uEnvIntensity;   int uEnvDebugView;   float uEnvSkyStandIn;   // see env_lighting.glsl
    vec4  uFrameNoise;       // x: add it to gl_FragCoord.xy in a dither pattern to get another one each frame, which
                             // temporal anti-aliasing then averages. 0 without it: the pattern stays still
                             // y: 1 = the contact shadow mask holds this view (DefaultShader.hpp)
                             // z: 1 = there are decals in this view (engine/decals.glsl)
    vec4  uFogDepthPlane;    // dot with (world position, 1) = view depth; see engine/fog.glsl
    vec4  uFogParams;        // x = reach of the fog (0: none), yz = 1 / render size
};
#endif
)GLSL";
}
