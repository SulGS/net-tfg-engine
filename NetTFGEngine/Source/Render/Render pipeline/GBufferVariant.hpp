#pragma once
// GBUFFER VARIANT of a material's fragment shader. By default GBufferPass draws every mesh with the engine's own
// GBuffer shader (normal map + MR map), which knows nothing about custom materials: vertex displacement, procedural
// normals or roughness computed in the shader never reach SSAO/SSR. A fragment shader opts in by handling GBUFFER_PASS:
//
//     #ifndef GBUFFER_PASS
//     layout(location = 0) out vec4 FragColor;   // the GBuffer owns locations 0-3 in the variant
//     #endif
//     ...
//     void main() {
//         ... evaluate the surface: N (world space), roughness, metallic, albedo ...
//     #ifdef GBUFFER_PASS
//         WriteGBuffer(N, roughness, metallic, albedo, false);
//     #else
//         ... lighting, FragColor = ...
//     #endif
//     }
//
// Material compiles that variant alongside the normal program, with the same vertex shader (so displacement matches)
// and the same uniform values; GBufferPass then uses it for that mesh. Keep the lighting out of the GBUFFER_PASS branch:
// the shadow maps and SSAO it would reference aren't written yet when the GBuffer pass runs.
//
// VELOCITY. WriteGBuffer() reports no motion of the object's own. A material whose mesh moves, or whose vertex shader
// animates it, adds it after that call, so temporal effects and motion blur follow the surface:
//
//     vertex shader:    vPrevWorldPos = where this vertex was last frame, in the world. uPrevModel is last frame's
//                       matrix, and uDrawTime.x the seconds since then, to evaluate an animation at `time - uDrawTime.x`
//     fragment shader:  #ifdef GBUFFER_PASS
//                       WriteObjectVelocity(vWorldPos, vPrevWorldPos);

#include <string>
#include "DrawUniforms.hpp"

namespace GBufferVariant
{
    inline constexpr const char* Define = "GBUFFER_PASS";

    // Injected right after the fragment shader's #version line. Layout must match RenderSystem::InitGBufferFBO().
    inline const std::string Preamble = std::string("#define GBUFFER_PASS 1\n") + DrawUniforms::Source + R"GLSL(
layout(location = 0) out vec4 gbNormalRoughness; // RGBA16F: xyz = view-space normal, w = perceptual roughness
layout(location = 1) out vec4 gbMaterial;        // RGBA8:   r = metalness, g = 1 if the shader has its own env reflection
layout(location = 2) out vec4 gbAlbedo;          // RGBA8:   rgb = base colour
layout(location = 3) out vec2 gbObjectVelocity;  // RG16F:   the object's own screen motion; 0 = static (the camera's is added by VelocityPass)

// hasEnvReflection: the material already adds a fallback reflection (sky colour, probe...). SSR then REPLACES that
// share of the colour where its ray hits instead of adding on top of it.
void WriteGBuffer(vec3 worldNormal, float perceptualRoughness, float metallic, vec3 albedo, bool hasEnvReflection)
{
    float r = clamp(perceptualRoughness, 0.045, 1.0);
    gbNormalRoughness = vec4(normalize(mat3(uView) * worldNormal), r);
    gbMaterial        = vec4(clamp(metallic, 0.0, 1.0), hasEnvReflection ? 1.0 : 0.0, 0.0, 1.0);
    gbAlbedo          = vec4(clamp(albedo, 0.0, 1.0), 1.0);
    gbObjectVelocity  = vec2(0.0);
}

// Where this point of the surface is and was last frame, both in the world.
void WriteObjectVelocity(vec3 worldPos, vec3 prevWorldPos)
{
    mat4 viewProjection = uProjection * uView;
    vec4 now  = viewProjection * vec4(worldPos, 1.0);
    vec4 prev = viewProjection * vec4(prevWorldPos, 1.0);
    gbObjectVelocity = (now.xy / now.w - prev.xy / prev.w) * 0.5;
}
)GLSL";
}
