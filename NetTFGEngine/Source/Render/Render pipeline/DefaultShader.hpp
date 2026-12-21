#pragma once
// Engine DEFAULT SURFACE SHADER: GGX/Cook-Torrance PBR, point-light cube shadows (PCSS), directional cascaded shadows (PCSS), glTF PBR
// textures. Used by Meshes without a Material; reused by lava/water.frag. Embedded (static lib, no loose files) like
// RenderSystem_Shaders.cpp; registered in ShaderLoader under the keys below by Mesh::InitDefaultMaterial().

#include "Render/ShaderLoader.hpp"
#include "EnvLighting.hpp"
#include "LightGrid.hpp"
#include "Passes/FogLookup.hpp"
#include "Passes/DecalPass.hpp"
#include "FrameUniforms.hpp"
#include "DrawUniforms.hpp"
#include "InstancedVariant.hpp"
#include "MaterialFactors.hpp"

namespace DefaultShader
{
    // The "engine/" prefix keeps these apart from game asset names.
    inline constexpr const char* VertexKey = "engine/ggx.vert";
    inline constexpr const char* FragmentKey = "engine/ggx.frag";
    // Same shader with ALPHA_MASK defined: alpha-tested (glTF MASK) submeshes discard. See Mesh::DefaultMaterial.
    inline constexpr const char* MaskedFragmentKey = "engine/ggx_masked.frag";

    inline constexpr const char* VertexSource = R"GLSL(#version 450

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec4 aTangent; // xyz = tangent, w = bitangent sign

// uModel, or the per-instance model when RenderSystem batches identical meshes (InstancedVariant.hpp).
#include "engine/instancing.glsl"   // with uView and uProjection

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec2 vUV;
layout(location = 2) out vec3 vT;
layout(location = 3) out vec3 vB;
layout(location = 4) out vec3 vN;

void main()
{
    mat4 model    = INSTANCE_MODEL;
    vec4 worldPos = model * vec4(aPos, 1.0);
    vWorldPos     = worldPos.xyz;
    vUV           = aUV;

    // Rotation-only from the model matrix by stripping each column's scale: stable at any uniform scale, unlike
    // transpose(inverse(model)) whose 1/scale values lose precision in TBN varyings (the specular dot/ring artifact).
    mat3 modelMat = mat3(model);
    mat3 rotOnly  = mat3(
        modelMat[0] / length(modelMat[0]),
        modelMat[1] / length(modelMat[1]),
        modelMat[2] / length(modelMat[2])
    );

    vec3 N = normalize(rotOnly * aNormal);
    vec3 T = normalize(rotOnly * aTangent.xyz);
    T      = normalize(T - dot(T, N) * N); // Gram-Schmidt re-orthogonalize
    vec3 B = cross(N, T) * aTangent.w;     // w = bitangent handedness

    vT = T;
    vB = B;
    vN = N;

    gl_Position = uProjection * uView * worldPos;
}
)GLSL";

    inline constexpr const char* FragmentSource = R"GLSL(#version 450

// -------------------------------------------------------
// Varyings from vertex shader
// -------------------------------------------------------
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec2 vUV;
layout(location = 2) in vec3 vT;
layout(location = 3) in vec3 vB;
layout(location = 4) in vec3 vN;

// -------------------------------------------------------
// MRT output
// -------------------------------------------------------
layout(location = 0) out vec4 FragColor;

// -------------------------------------------------------
// Textures: set 1 = the surface, set 0 = the frame (RenderLayouts.hpp)
// -------------------------------------------------------
layout(set = 1, binding = 0) uniform sampler2D      uAlbedoTex;         // baseColor  (sRGB)
layout(set = 1, binding = 1) uniform sampler2D      uNormalTex;         // tangent-space normal
layout(set = 1, binding = 2) uniform sampler2D      uMRTex;             // G=roughness, B=metallic
layout(set = 1, binding = 3) uniform sampler2D      uOcclusionTex;      // R=AO
layout(set = 1, binding = 4) uniform sampler2D      uEmissiveTex;       // emissive
layout(set = 0, binding = 6) uniform samplerCubeArray uShadowCubeArray; // point light cubemap array
layout(set = 0, binding = 7) uniform samplerCubeArrayShadow uShadowCubeArrayCmp; // same cubemap array, depth-compare sampler (hardware PCF)
layout(set = 0, binding = 9) uniform sampler2DArrayShadow uDirShadowMap; // directional light cascades, depth-compare sampler (hardware PCF)
layout(set = 0, binding = 8) uniform sampler2DArray uDirShadowDepth;      // same cascades, raw depth (PCSS blocker search)
layout(set = 0, binding = 10) uniform sampler2D      uSSAOTex;           // screen-space AO, reduced res (all 1.0 when SSAO is off)

layout(set = 0, binding = 14) uniform sampler2D      uContactShadowTex;  // directional light, 1 = lit (ContactShadows.hpp)

// -------------------------------------------------------
// Per-frame uniforms
// -------------------------------------------------------
#include "engine/frame.glsl"   // uCameraPos, uShadowCount, uLightCount, uShadowRes, uShadowSamples, uDirShadowRes, uSSAOScale...
#include "engine/fog.glsl"
#include "engine/decals.glsl"

// -------------------------------------------------------
// Point lights
// -------------------------------------------------------
struct PointLight {
    vec4 posRadius;       // xyz = world pos,  w = radius
    vec4 colorIntensity;  // rgb = color,       a = intensity
};
layout(set = 0, binding = 2, std430) readonly buffer LightBuffer { PointLight lights[]; };

// -------------------------------------------------------
// Point light shadows
// -------------------------------------------------------
struct ShadowData {
    mat4  lightSpaceMatrices[6];
    int   lightIndex;
    float farPlane;
    float sourceRadius;   // light size for PCSS
    int   pad;
};
layout(set = 0, binding = 3, std430) readonly buffer ShadowBuf { ShadowData shadows[]; };

// ---- Directional light ----
// colorEnabled.a == 0 -> no directional light (skip term).
// uDirLightSpaceMatrices[c] transforms world -> shadow NDC of cascade c (only the first uDirLightParams.x are valid).
layout(set = 0, binding = 1, std140) uniform DirLightBlock {
    vec4 uDirLightDirIntensity;   // xyz = direction (world, toward scene), w = intensity
    vec4 uDirLightColorEnabled;   // rgb = color, a = 1.0 if light exists else 0.0
    mat4 uDirLightSpaceMatrices[4]; // per-cascade ortho VP (world -> NDC)
    vec4 uDirCascadeTexel;          // world size of one shadow texel, per cascade
    vec4 uDirCascadeDepthRange;     // world distance spanned by each cascade's [0,1] depth
    vec4 uDirLightParams;           // x = cascade count (0 = no shadow), y = tan(light angular radius)
};

// Ambient light + reflections from the sky / reflection probes . See EnvLighting.hpp.
#include "engine/env_lighting.glsl"

// Forward+ tile light lists (LightGrid.hpp).
#include "engine/light_grid.glsl"

// glTF factors and alpha mode of the submesh being drawn (MaterialFactors.hpp).
#include "engine/material_factors.glsl"

// -------------------------------------------------------
// Constants
// -------------------------------------------------------
const float PI = 3.14159265358979;

// -------------------------------------------------------
// Normal map decode
// -------------------------------------------------------
vec3 SampleNormal()
{
    vec3 n = texture(uNormalTex, vUV).rgb;
    n      = n * 2.0 - 1.0;
    n.xy  *= uEmissiveFactor.w;   // normalTexture.scale (glTF): scales the XY of the tangent-space normal

    vec3 T = normalize(vT);
    vec3 B = normalize(vB);
    vec3 N = normalize(vN);

    return normalize(mat3(T, B, N) * n);
}

// -------------------------------------------------------
// GGX / Cook-Torrance BRDF
// -------------------------------------------------------
float D_GGX(float NdotH, float alpha)
{
    float a = NdotH * alpha;
    float k = alpha / (1.0 - NdotH * NdotH + a * a);
    return k * k * (1.0 / PI);
}

float V_SmithGGXCorrelated(float NdotV, float NdotL, float alpha)
{
    float a2   = alpha * alpha;
    float GGXV = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float GGXL = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    return 0.5 / max(GGXV + GGXL, 1e-5);
}

vec3 F_Schlick(float VdotH, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - VdotH, 0.0, 1.0), 5.0);
}

float F_Schlick90(float u, float f90)
{
    float m = clamp(1.0 - u, 0.0, 1.0);
    float m2 = m * m;
    return 1.0 + (f90 - 1.0) * (m2 * m2 * m);
}

// Burley / Disney diffuse (Burley 2012), in Filament's form: Lambert scaled by a Fresnel-like factor on each side
// that brightens rough surfaces at grazing angles (retro-reflection) and darkens smooth ones. It replaces the
// (1 - F) weighting: its own Schlick terms already model the light lost to the specular at the interface.
// perceptualRoughness = sqrt(alpha), the artist-facing roughness Disney defines FD90 with.
float Fd_Burley(float NdotV, float NdotL, float LdotH, float perceptualRoughness)
{
    float f90   = 0.5 + 2.0 * perceptualRoughness * LdotH * LdotH;
    float light = F_Schlick90(NdotL, f90);
    float view  = F_Schlick90(NdotV, f90);
    return light * view * (1.0 / PI);
}

// energyComp: multiple-scattering compensation of the specular (see main), 1 + F0 * (1 / Ess - 1).
vec3 CookTorranceBRDF(vec3 N, vec3 V, vec3 L,
                      vec3 albedo, vec3 F0,
                      float alpha, float metallic, vec3 energyComp)
{
    vec3  H     = normalize(V + L);
    float NdotV = max(abs(dot(N, V)), 1e-5);
    float NdotL = clamp(dot(N, L), 0.0, 1.0);
    float NdotH = clamp(dot(N, H), 0.0, 1.0);
    float VdotH = clamp(dot(V, H), 0.0, 1.0);

    float D   = D_GGX(NdotH, alpha);
    float Vis = V_SmithGGXCorrelated(NdotV, NdotL, alpha);
    vec3  F   = F_Schlick(VdotH, F0);
    vec3  spec = D * Vis * F * energyComp;

    float LdotH = VdotH; // H bisects V and L
    vec3 diff = albedo * (1.0 - metallic) * Fd_Burley(NdotV, NdotL, LdotH, sqrt(alpha));

    return (diff + spec) * NdotL;
}
)GLSL" // MSVC caps a single string literal at ~16 KB: the source is split into adjacent literals (concatenated).
R"GLSL(
// -------------------------------------------------------
// PCSS - point lights
// -------------------------------------------------------
// Interleaved gradient noise (Jimenez 2014): per-pixel rotation of the sample disks. Screen-stable, so it reads as a
// fine dither instead of the crawling grain of a world-position hash.
float InterleavedGradientNoise(vec2 p)
{
    return fract(52.9829189 * fract(dot(p + uFrameNoise.x, vec2(0.06711056, 0.00583715))));
}

// Vogel (golden-angle spiral) disk: even coverage of the unit disk for any sample count, rotated by phi.
vec2 VogelDisk(int i, int count, float phi)
{
    float r     = sqrt((float(i) + 0.5) / float(count));
    float theta = float(i) * 2.39996323 + phi;
    return r * vec2(cos(theta), sin(theta));
}

// Distance from the light to the receiver's tangent plane along dir: each tap compares against the surface it
// actually lands on, so wide penumbrae on sloped surfaces don't shadow themselves.
float ReceiverPlaneDist(vec3 dir, vec3 planeOffset, vec3 Ng, float fallback)
{
    float denom = dot(dir, Ng);
    if (denom > -0.05) return fallback; // grazing / facing away: the plane is no help there
    return clamp(dot(planeOffset, Ng) / denom, fallback * 0.5, fallback * 2.0);
}

// Everything is angular: offsets are added to the unit light->fragment direction, in the plane perpendicular to it,
// so an offset of k equals k / dist world units on the receiver. One cube texel is ~2/res of that.
float ShadowPCSS(int shadowIdx, vec3 lightPos, float farPlane, float sourceRadius)
{
    // Tap counts from the shadow filter quality (16/32 if the engine didn't set them).
    const int kBlockerSamples = uShadowSamples.x > 0 ? uShadowSamples.x : 16;
    const int kPCFSamples     = uShadowSamples.y > 0 ? uShadowSamples.y : 32;

    vec3  Ng       = normalize(vN); // geometric normal: the bias must not follow the normal map
    vec3  toFrag   = vWorldPos - lightPos;
    float dist     = length(toFrag);
    float NdotL    = clamp(dot(Ng, -toFrag / dist), 0.0, 1.0);
    float sinT     = sqrt(1.0 - NdotL * NdotL);

    float texelAngle = 2.0 / float(uShadowRes);
    float texelWorld = texelAngle * dist;

    // Normal offset (more at grazing angles) instead of a big depth bias: no acne, no detached "peter pan" shadows.
    vec3  samplePos   = vWorldPos + Ng * texelWorld * (0.5 + 1.5 * sinT);
    vec3  fragToLight = samplePos - lightPos;
    float receiverDist = length(fragToLight);
    vec3  dir          = fragToLight / receiverDist;
    float depthBias    = texelWorld * 0.5;

    vec3 up = (abs(dir.y) < 0.99) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 T  = normalize(cross(up, dir));
    vec3 B  = cross(dir, T);

    float phi   = InterleavedGradientNoise(gl_FragCoord.xy) * 6.28318531;
    float layer = float(shadowIdx);

    // 1) Blocker search over the part of the map the light's disk can be hidden by (covers blockers down to ~1/3 of
    //    the way to the light; anything closer would need an unbounded region).
    float searchRadius = clamp(2.0 * sourceRadius / receiverDist, texelAngle * 2.0, 0.3);

    float blockerSum   = 0.0;
    int   blockerCount = 0;
    for (int i = 0; i < kBlockerSamples; i++)
    {
        vec2  o     = VogelDisk(i, kBlockerSamples, phi) * searchRadius;
        vec3  d     = normalize(dir + T * o.x + B * o.y);
        float ref   = (ReceiverPlaneDist(d, fragToLight, Ng, receiverDist) - depthBias) / farPlane;
        float depth = texture(uShadowCubeArray, vec4(d, layer)).r;
        if (depth < ref) { blockerSum += depth; blockerCount++; }
    }

    if (blockerCount == 0) return 1.0;
    // Every search tap blocked: fully inside the shadow, the PCF taps (inside the same region) would all agree.
    if (blockerCount == kBlockerSamples) return 0.0;

    // 2) Penumbra width on the receiver from similar triangles, as an angle from the light. Never below ~1.5 texels so
    //    contact shadows stay antialiased, never past the region the search looked at.
    float blockerDist   = max(blockerSum / float(blockerCount) * farPlane, 1e-3);
    float penumbraWorld = sourceRadius * (receiverDist - blockerDist) / blockerDist;
    float filterRadius  = clamp(penumbraWorld / receiverDist, texelAngle * 1.5, searchRadius);

    // 3) PCF: each tap is a hardware bilinear comparison, so even few texels give a smooth edge.
    float shadow = 0.0;
    for (int i = 0; i < kPCFSamples; i++)
    {
        vec2  o   = VogelDisk(i, kPCFSamples, phi) * filterRadius;
        vec3  d   = normalize(dir + T * o.x + B * o.y);
        float ref = (ReceiverPlaneDist(d, fragToLight, Ng, receiverDist) - depthBias) / farPlane;
        shadow += texture(uShadowCubeArrayCmp, vec4(d, layer), ref);
    }
    return shadow / float(kPCFSamples);
}

float GetShadowFactor(int lightBufIndex, vec3 lightPos)
{
    for (int s = 0; s < uShadowCount; s++)
    {
        if (shadows[s].lightIndex == lightBufIndex)
            return ShadowPCSS(s, lightPos, shadows[s].farPlane, shadows[s].sourceRadius);
    }
    return 1.0;
}
)GLSL"
R"GLSL(
// -------------------------------------------------------
// Directional light - cascaded shadow maps with PCSS
// -------------------------------------------------------
// Penumbra = occluder-to-receiver distance x tan(light angular radius), in world units, so it matches across cascades.
// The blocker search assumes occluders at most this far from the receiver (beyond it the penumbra is underestimated).
const float kDirOccluderReach = 20.0;

// Shadow-map uv (xy) and depth (z) of a world position in cascade c.
vec3 DirShadowCoord(int c, vec3 p)
{
    vec4 ls = uDirLightSpaceMatrices[c] * vec4(p, 1.0);
    vec3 ndc = ls.xyz / ls.w;
    return vec3(ndc.xy * 0.5 + 0.5, ndc.z);
}

float DirShadowCascade(int c, vec3 Ng, float NdotL, float phi)
{
    const int kBlockerSamples = uShadowSamples.z > 0 ? uShadowSamples.z : 16;
    const int kPCFSamples     = uShadowSamples.w > 0 ? uShadowSamples.w : 24;

    float texelWorld = uDirCascadeTexel[c];
    float depthRange = uDirCascadeDepthRange[c];
    float texelUV    = 1.0 / float(uDirShadowRes);
    float layer      = float(c);

    // Normal offset (more at grazing angles) instead of a big depth bias: no acne, no detached shadows.
    float sinT  = sqrt(1.0 - NdotL * NdotL);
    vec3  p     = vWorldPos + Ng * texelWorld * (0.5 + 1.5 * sinT);
    vec3  coord = DirShadowCoord(c, p);

    // Receiver plane: depth change per unit of uv across the surface, from two points on its tangent plane (analytic,
    // no screen derivatives). Each tap then compares against the surface it lands on, so wide penumbrae on sloped
    // surfaces don't shadow themselves. Capped at a slope of 4 so grazing surfaces don't swallow every shadow.
    vec3  t1  = normalize(cross(Ng, abs(Ng.z) < 0.99 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0)));
    vec3  t2  = cross(Ng, t1);
    vec3  a   = DirShadowCoord(c, p + t1) - coord;
    vec3  b   = DirShadowCoord(c, p + t2) - coord;
    float det = a.x * b.y - a.y * b.x;
    vec2  dz  = (abs(det) > 1e-12) ? vec2(a.z * b.y - a.y * b.z, a.x * b.z - a.z * b.x) / det : vec2(0.0);
    float maxGrad = 4.0 * texelWorld / texelUV / depthRange;
    if (length(dz) > maxGrad) dz *= maxGrad / length(dz);

    float bias = 0.5 * texelWorld / depthRange;

    // Farthest cascade when there are 3 or more: few texels per unit and far from the camera, where a soft penumbra
    // can't be told apart. Plain 4-tap PCF (hardware bilinear compares) instead of the blocker search + PCF.
    if (c >= 2 && c == int(uDirLightParams.x) - 1)
    {
        float r  = 1.5 * texelUV;
        float sh = 0.0;
        for (int i = 0; i < 4; i++)
        {
            vec2 o = VogelDisk(i, 4, phi) * r;
            sh += texture(uDirShadowMap, vec4(coord.xy + o, layer, coord.z + dot(dz, o) - bias));
        }
        return sh * 0.25;
    }

    // 1) Blocker search.
    float searchUV = clamp(uDirLightParams.y * kDirOccluderReach / texelWorld, 2.0, 32.0) * texelUV;

    float blockerSum   = 0.0;
    int   blockerCount = 0;
    for (int i = 0; i < kBlockerSamples; i++)
    {
        vec2  o     = VogelDisk(i, kBlockerSamples, phi) * searchUV;
        float ref   = coord.z + dot(dz, o) - bias;
        float depth = texture(uDirShadowDepth, vec3(coord.xy + o, layer)).r;
        if (depth < ref) { blockerSum += depth; blockerCount++; }
    }

    if (blockerCount == 0) return 1.0;
    // Every search tap blocked: fully inside the shadow, the PCF taps (inside the same region) would all agree.
    if (blockerCount == kBlockerSamples) return 0.0;

    // 2) Penumbra from the average blocker distance; at least 1.5 texels so hard contact edges stay antialiased.
    float blockerDist = max(coord.z - blockerSum / float(blockerCount), 0.0) * depthRange;
    float filterUV    = clamp(blockerDist * uDirLightParams.y / texelWorld * texelUV, 1.5 * texelUV, searchUV);

    // 3) PCF: each tap is a hardware bilinear comparison.
    float shadow = 0.0;
    for (int i = 0; i < kPCFSamples; i++)
    {
        vec2  o   = VogelDisk(i, kPCFSamples, phi) * filterUV;
        float ref = coord.z + dot(dz, o) - bias;
        shadow += texture(uDirShadowMap, vec4(coord.xy + o, layer, ref));
    }
    return shadow / float(kPCFSamples);
}

// Picks the first (finest) cascade whose map holds this fragment with room for the filter, and cross-fades into the
// next one near its border so the resolution change doesn't show as a seam. The last one fades out to unshadowed.
float DirShadow()
{
    int count = int(uDirLightParams.x);
    if (count == 0) return 1.0;

    vec3  Ng    = normalize(vN); // geometric normal: the bias must not follow the normal map
    vec3  L     = normalize(-uDirLightDirIntensity.xyz);
    float NdotL = clamp(dot(Ng, L), 0.0, 1.0);
    float phi   = InterleavedGradientNoise(gl_FragCoord.xy) * 6.28318531;

    const float kUsable     = 0.94; // past this (0 = map centre, 1 = edge) the filter would read outside the map
    const float kBlendStart = 0.80;

    for (int c = 0; c < count; c++)
    {
        vec3  coord = DirShadowCoord(c, vWorldPos);
        vec2  e     = abs(coord.xy - 0.5) * 2.0;
        float edge  = max(e.x, e.y);
        if (edge >= kUsable || coord.z > 1.0) continue;

        float shadow = DirShadowCascade(c, Ng, NdotL, phi);
        float w      = smoothstep(kBlendStart, kUsable, edge);
        if (w > 0.0)
            shadow = mix(shadow, (c + 1 < count) ? DirShadowCascade(c + 1, Ng, NdotL, phi) : 1.0, w);
        return shadow;
    }
    return 1.0;
}

// -------------------------------------------------------
// Point light accumulation
// -------------------------------------------------------
// Direct light takes no ambient occlusion (material AO, SSAO): it is occlusion of the AMBIENT light, the direct one has
// its shadows. Multiplying it in darkened lit crevices and smeared the SSAO over well-lit areas.
vec3 CalcPointLights(vec3 N, vec3 V,
                     vec3 albedo, vec3 F0,
                     float alpha, float metallic, vec3 energyComp)
{
    vec3 result = vec3(0.0);

    // Forward+: only the lights the tile's culling kept (all of them when the grid is off). See LightGrid.hpp. A BLEND
    // surface visits every light: the tile lists are cut to the depth range of the opaque GBuffer, and a transparent
    // surface in front of it can be outside that range.
    int gridBase = -1;
    int lightN = (uAlphaMode == 2) ? uLightCount : LightGridBegin(uLightCount, gridBase);
    for (int k = 0; k < lightN; k++)
    {
        int i = LightGridLight(gridBase, k);
        PointLight l = lights[i];

        vec3  lVec = l.posRadius.xyz - vWorldPos;
        float dist = length(lVec);
        float rad  = l.posRadius.w;
        if (dist > rad) continue;

        vec3  L     = lVec / dist;
        float NdotL = clamp(dot(N, L), 0.0, 1.0);

        // Inverse square, windowed to reach 0 at the radius: (1 - (d/r)^4)^2 (Karis 2013, UE4 / Frostbite), which
        // keeps the inverse square almost untouched until close to the radius.
        float atten = l.colorIntensity.a / max(dist * dist, 0.0001);
        float d2    = (dist / rad) * (dist / rad);
        float w     = max(0.0, 1.0 - d2 * d2);
        atten *= w * w;

        // Adds nothing (facing away, or no light reaching): skip the shadow lookup, which for a PCSS light is up
        // to 48 cube-map taps. The BRDF is scaled by NdotL and Li by atten, so this changes no pixel.
        if (NdotL <= 0.0 || atten <= 0.0) continue;

        vec3  Li     = l.colorIntensity.rgb * atten;
        float shadow = GetShadowFactor(i, l.posRadius.xyz);

        vec3 brdf = CookTorranceBRDF(N, V, L, albedo, F0, alpha, metallic, energyComp);
        result += brdf * Li * shadow;
    }

    return result;
}

// -------------------------------------------------------
// Directional light contribution
// -------------------------------------------------------
vec3 CalcDirLight(vec3 N, vec3 V,
                  vec3 albedo, vec3 F0,
                  float alpha, float metallic, vec3 energyComp)
{
    if (uDirLightColorEnabled.a < 0.5)
        return vec3(0.0);

    vec3  L     = normalize(-uDirLightDirIntensity.xyz);
    float NdotL = clamp(dot(N, L), 0.0, 1.0);

    // Facing away: the BRDF is scaled by NdotL, so this adds nothing. Skips the cascade PCSS (up to 16 + 24 taps).
    if (NdotL <= 0.0)
        return vec3(0.0);

    vec3 Li = uDirLightColorEnabled.rgb * uDirLightDirIntensity.w;

    float shadow = DirShadow();
    // Not on a BLEND surface: the mask is about the opaque one behind it.
    if (uFrameNoise.y > 0.5 && uAlphaMode != 2)
        shadow = min(shadow, texelFetch(uContactShadowTex, ivec2(gl_FragCoord.xy), 0).r);

    vec3 brdf = CookTorranceBRDF(N, V, L, albedo, F0, alpha, metallic, energyComp);
    return brdf * Li * shadow;
}

// -------------------------------------------------------
// Main
// -------------------------------------------------------
void main()
{
    // glTF: every map times its factor (MaterialFactors.hpp); a missing map is bound as white.
    vec4  baseColor = texture(uAlbedoTex, vUV) * uBaseColorFactor;
#ifdef ALPHA_MASK
    // MASK. Only in the masked build (MaskedFragmentKey, for meshes with a MASK submesh): a discard anywhere in the
    // shader can turn off early depth testing on some GPUs, and the depth-reuse shading of every other mesh relies on it.
    if (uAlphaMode == 1 && baseColor.a < uAlphaCutoff) discard;
#endif

    vec3  albedo              = baseColor.rgb;
    vec2  mr                  = texture(uMRTex,        vUV).gb * vec2(uRoughnessFactor, uMetallicFactor);
    // 0.089 = Filament's minimum for half-float targets: below it D_GGX alone passes ~20k and a lit mirror-like
    // metal overflows the RGBA16F HDR buffer to inf (-> NaN/black after tonemap, spread by bloom and SSR mips).
    // The GBuffer keeps the true roughness, so SSR reflections stay sharp.
    float perceptualRoughness = clamp(mr.x, 0.089, 1.0);
    float metallic            = clamp(mr.y, 0.0,   1.0);
    float ao                  = 1.0 + uOcclusionStrength * (texture(uOcclusionTex, vUV).r - 1.0);
    // Screen-space AO: reduced texel p holds full pixel s*p, bilinear upscale aligned to that. Not on a BLEND surface:
    // the SSAO texture holds the occlusion of the opaque surface behind it.
    if (uAlphaMode != 2)
        ao *= texture(uSSAOTex, ((gl_FragCoord.xy - 0.5) / float(max(uSSAOScale, 1)) + 0.5)
                                / vec2(textureSize(uSSAOTex, 0))).r;

    vec3 N = SampleNormal();
    // Decals become part of the surface. Not of a BLEND one: they are on what is behind it.
    vec3 decalLight = vec3(0.0);
    if (uFrameNoise.z > 0.5 && uAlphaMode != 2)
    {
        ApplyDecals(albedo, N, mr.x, mr.y, decalLight);
        perceptualRoughness = clamp(mr.x, 0.089, 1.0);
        metallic            = clamp(mr.y, 0.0,   1.0);
    }

    float alpha = perceptualRoughness * perceptualRoughness;

    vec3 V  = normalize(uCameraPos - vWorldPos);
    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    // Multiple-scattering energy compensation of the direct specular (Fdez-Aguera 2019, Filament): single-scatter GGX
    // loses the light that bounces more than once between microfacets, so rough metals came out darker under the
    // lights than under the environment, which already compensates (EnvLighting.hpp). Ess = A + B of the split-sum
    // LUT, the single-scatter albedo for F0 = 1. Without the LUT (it reads 0) no compensation.
    vec2  dfg = texture(uEnvBrdfLUT, vec2(max(abs(dot(N, V)), 1e-4), perceptualRoughness)).rg;
    float Ess = dfg.x + dfg.y;
    vec3  energyComp = (Ess > 1e-3) ? 1.0 + F0 * (1.0 / Ess - 1.0) : vec3(1.0);

    vec3 color = CalcPointLights(N, V, albedo, F0, alpha, metallic, energyComp)
               + CalcDirLight   (N, V, albedo, F0, alpha, metallic, energyComp);

    // Ambient + reflections: what a metal shows wherever no light's highlight lands (with SSR on, its hits replace
    // this share; the GBuffer flags it, see GBufferPass). The unclamped roughness: the 0.089 floor only protects the
    // analytic highlight, the prefiltered map can't overflow. The AO applies here only.
    vec3 env = EnvLighting(vWorldPos, N, normalize(vN), V, albedo, F0, clamp(mr.x, 0.0, 1.0), metallic, ao);
    color += env;

    color += texture(uEmissiveTex, vUV).rgb * uEmissiveFactor.rgb + decalLight;
    if (uEnvDebugView == 1) color = env;

    // Opaque surfaces get the fog from a pass over the whole image; this one is drawn after it.
    if (uAlphaMode == 2) color = ApplyFog(color, vWorldPos);

    // Last line of defence against inf in the RGBA16F target (max 65504): a light right next to a smooth metal can
    // still get there. Normal values are far below this, so it changes nothing else. Alpha: the coverage a BLEND
    // surface is composited with (TransparentPass), 1 otherwise.
    FragColor = vec4(min(color, vec3(60000.0)), (uAlphaMode == 2) ? baseColor.a : 1.0);
}
)GLSL";

    // Makes the sources available to ShaderLoader under VertexKey / FragmentKey.
    inline void Register()
    {
        ShaderLoader::registerBuiltIn(VertexKey, VertexSource);
        ShaderLoader::registerBuiltIn(FragmentKey, FragmentSource);
        // The define goes right after the #version line, which must stay first.
        static const char kVersionLine[] = "#version 450";
        const std::string masked = std::string(kVersionLine) + "\n#define ALPHA_MASK 1"
            + (FragmentSource + (sizeof(kVersionLine) - 1));
        ShaderLoader::registerBuiltIn(MaskedFragmentKey, masked.c_str());
        // Before any program is compiled: this one and the game's lit materials #include it.
        ShaderLoader::registerBuiltIn(DrawUniforms::IncludeKey, DrawUniforms::Source);
        ShaderLoader::registerBuiltIn(FrameUniforms::IncludeKey, FrameUniforms::Source);
        ShaderLoader::registerBuiltIn(FogLookup::IncludeKey, FogLookup::Source);
        ShaderLoader::registerBuiltIn(DecalPass::IncludeKey, DecalPass::IncludeSource);
        ShaderLoader::registerBuiltIn(InstancedVariant::IncludeKey, InstancedVariant::Source);
        ShaderLoader::registerBuiltIn(EnvLighting::IncludeKey, EnvLighting::Source);
        ShaderLoader::registerBuiltIn(LightGrid::IncludeKey, LightGrid::Source);
        ShaderLoader::registerBuiltIn(MaterialFactors::IncludeKey, MaterialFactors::Source);
    }
}
