#pragma once
// `#include "engine/fog.glsl"`: the volumetric fog (VolumetricFog.hpp) for materials drawn after it was laid over the
// opaque scene, i.e. blended and additive ones. Both leave the colour alone while there is no fog.
//
//     color = ApplyFog(color, vWorldPos);              // a blended surface: dimmed, and the fog in front of it added
//     color *= FogTransmittance(vWorldPos);            // light-only (additive): just dimmed

namespace FogLookup
{
    inline constexpr const char* IncludeKey = "engine/fog.glsl";
    inline constexpr const char* Source = R"GLSL(
#ifndef ENGINE_FOG_GLSL
#define ENGINE_FOG_GLSL
#include "engine/frame.glsl"   // uFogDepthPlane, uFogParams
layout(set = 0, binding = 13) uniform sampler3D uFogTex;
vec4 FogAt(vec3 worldPos)
{
    if (uFogParams.x <= 0.0) return vec4(0.0, 0.0, 0.0, 1.0);
    float slices = float(textureSize(uFogTex, 0).z);
    float z = sqrt(clamp(dot(uFogDepthPlane, vec4(worldPos, 1.0)) / uFogParams.x, 0.0, 1.0)) * slices;
    vec4 fog = textureLod(uFogTex, vec3(gl_FragCoord.xy * uFogParams.yz, (z - 0.5) / slices), 0.0);
    return mix(vec4(0.0, 0.0, 0.0, 1.0), fog, clamp(z, 0.0, 1.0));
}
vec3  ApplyFog(vec3 color, vec3 worldPos)   { vec4 f = FogAt(worldPos); return color * f.a + f.rgb; }
float FogTransmittance(vec3 worldPos)       { return FogAt(worldPos).a; }
#endif
)GLSL";
}
