#pragma once
// PER-SUBMESH glTF MATERIAL FACTORS. Each SubMeshRange owns a small UBO with its material's constant factors (base
// colour, metallic, roughness, emissive, normal scale, occlusion strength) and alpha mode, filled once at load
// (MeshBufferLoader). Mesh binds it at kBinding before drawing each submesh, in every path that draws one (shading,
// GBuffer, shadows), so a shader that declares the block reads the factors of the submesh being drawn whatever program
// is bound, instanced or not, with no per-program uniform lookups.
//
// GLSL side: `#include "engine/material_factors.glsl"` (ShaderLoader), or MaterialFactors::Source pasted in for the
// engine's own programs, which don't go through ShaderLoader.
//
// glTF semantics (2.0 spec, 3.9): each factor multiplies its texture (a missing texture counts as white, see the
// fallbacks in Mesh.cpp), emissiveFactor defaults to black, alphaCutoff to 0.5. A primitive with no material gets the
// engine's default instead: white, non-metal, fully rough.

#include <glm/glm.hpp>
#include <cstdint>

namespace MaterialFactors
{
    inline constexpr const char* IncludeKey = "engine/material_factors.glsl";
    inline constexpr int kBinding = 5;   // UBO (2 = directional light, 3 = per-frame block)

    enum AlphaMode : int32_t { Opaque = 0, Mask = 1, Blend = 2 };

    // std140, matching the GLSL block below 1:1.
    struct alignas(16) Block {
        glm::vec4 baseColor{ 1.0f };                         // rgba
        glm::vec4 emissive{ 0.0f, 0.0f, 0.0f, 1.0f };        // rgb = emissiveFactor, w = normalTexture.scale
        float     metallic = 1.0f;
        float     roughness = 1.0f;
        float     occlusionStrength = 1.0f;
        float     alphaCutoff = 0.5f;
        int32_t   alphaMode = Opaque;
        int32_t   pad[3] = { 0, 0, 0 };
    };
    static_assert(sizeof(Block) == 64, "MaterialFactors::Block must match the std140 layout of MaterialFactorsBlock");

    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_MATERIAL_FACTORS_GLSL
#define ENGINE_MATERIAL_FACTORS_GLSL
// ---- glTF material factors of the submesh being drawn (engine/material_factors.glsl, see MaterialFactors.hpp) ----
layout(std140, binding = 5) uniform MaterialFactorsBlock {
    vec4  uBaseColorFactor;      // multiplies the albedo texture (rgba)
    vec4  uEmissiveFactor;       // rgb multiplies the emissive texture, w = normal map scale
    float uMetallicFactor;
    float uRoughnessFactor;
    float uOcclusionStrength;    // ao = 1 + strength * (texture - 1)
    float uAlphaCutoff;          // MASK: discarded below it
    int   uAlphaMode;            // 0 OPAQUE, 1 MASK, 2 BLEND
};
#endif
)GLSL";
}
