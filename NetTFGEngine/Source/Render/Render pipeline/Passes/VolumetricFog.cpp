#include "VolumetricFog.hpp"
#include "../LightGrid.hpp"
#include <algorithm>

namespace
{
    constexpr int kFroxelsPerTile = 4;   // along each side of a light grid tile

    struct InjectConstants {
        glm::mat4  invViewProjection, prevViewProjection;
        glm::vec4  prevDepthPlane;       // dot with (world, 1) = depth in last frame's view
        glm::ivec4 grid;                 // size, w = light grid tiles per row
        glm::vec3  cameraPos; float nearPlane;
        glm::vec3  jitter; float farPlane;         // 0..1 inside the froxel
        glm::vec3  albedo; float density;
        glm::vec3  ambient; float anisotropy;
        glm::vec3  up; float baseHeight;
        float falloff, maxDistance, dirScale, pointScale;
        int32_t historyValid, hasLights, shadowCount; float pad;
    };
    struct IntegrateConstants { glm::mat4 invViewProjection; glm::ivec4 grid; glm::vec3 cameraPos; float nearPlane; float farPlane, maxDistance, pad[2]; };
    struct CompositeConstants {
        glm::mat4 invProjection, invViewProjection;
        glm::vec3 cameraPos; float maxDistance;
        glm::vec3 up; float baseHeight;
        glm::vec3 sunRadiance; float density;
        glm::vec3 forward; float falloff;
        float anisotropy, slices, noise; int32_t samples;
    };

    const char* const kCommon = R"GLSL(
        #version 450
        // Slices get thicker with distance: depth = maxDistance * w^2.
        // World position at screen uv and view depth, along the straight line between the near and the far plane.
        vec3 WorldAt(mat4 invViewProjection, vec2 uv, float depth, float n, float f)
        {
            vec4 a = invViewProjection * vec4(uv * 2.0 - 1.0, 0.0, 1.0);
            vec4 b = invViewProjection * vec4(uv * 2.0 - 1.0, 1.0, 1.0);
            return mix(a.xyz / a.w, b.xyz / b.w, (depth - n) / (f - n));
        }
    )GLSL";

    const char* const kInject = R"GLSL(
        layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

        layout(set = 1, binding = 0) uniform sampler3D uHistoryTex;
        layout(set = 1, binding = 1, rgba16f) uniform writeonly image3D uScatter;
        layout(set = 1, binding = 2) uniform sampler2DArrayShadow uDirShadowMap;
        layout(set = 1, binding = 3, std140) uniform DirLightBlock {
            vec4 uDirLightDirIntensity;
            vec4 uDirLightColorEnabled;
            mat4 uDirLightSpaceMatrices[4];
            vec4 uDirCascadeTexel;
            vec4 uDirCascadeDepthRange;
            vec4 uDirLightParams;
        };
        struct PointLight { vec4 posRadius; vec4 colorIntensity; };
        layout(set = 1, binding = 4, std430) readonly buffer LightBuffer { PointLight lights[]; };
        layout(set = 1, binding = 5, std430) readonly buffer LightGridBuffer { uint lightGrid[]; };
        layout(set = 1, binding = 6, r32f) uniform writeonly image3D uSunScatter;   // the sun's part of the light, per unit of its radiance
        layout(set = 1, binding = 7) uniform sampler3D uSunHistoryTex;
        // The point lights' shadows: the cube map array the surfaces use (distance to the light / farPlane).
        layout(set = 1, binding = 8) uniform samplerCubeArrayShadow uPointShadowMap;
        struct ShadowData { mat4 lightSpaceMatrices[6]; int lightIndex; float farPlane; float sourceRadius; int pad; };
        layout(set = 1, binding = 9, std430) readonly buffer ShadowBuffer { ShadowData shadows[]; };

        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uInvViewProjection, uPrevViewProjection;
            vec4  uPrevDepthPlane;
            ivec4 uGrid;
            vec3  uCameraPos;  float uNear;
            vec3  uJitter;     float uFar;
            vec3  uAlbedo;     float uDensity;
            vec3  uAmbient;    float uAnisotropy;
            vec3  uUp;         float uBaseHeight;
            float uFalloff, uMaxDistance, uDirScale, uPointScale;
            int   uHistoryValid, uHasLights, uShadowCount;
        };

        // Henyey-Greenstein: how much goes on at cosine c from the light's direction. g > 0: mostly forwards.
        float Phase(float c)
        {
            float g = uAnisotropy;
            float d = max(1.0 + g * g - 2.0 * g * c, 1e-4);
            return (1.0 - g * g) / (4.0 * 3.14159265 * d * sqrt(d));
        }

        float DirShadowAt(vec3 p)
        {
            int count = int(uDirLightParams.x);
            for (int c = 0; c < count; ++c)
            {
                vec4 ls  = uDirLightSpaceMatrices[c] * vec4(p, 1.0);
                vec3 uvz = vec3(ls.xy / ls.w * 0.5 + 0.5, ls.z / ls.w);
                vec2 e   = abs(uvz.xy - 0.5) * 2.0;
                if (max(e.x, e.y) >= 0.97 || uvz.z > 1.0) continue;
                return textureGrad(uDirShadowMap, vec4(uvz.xy, float(c), uvz.z), vec2(0.0), vec2(0.0));
            }
            return 1.0;
        }

        // How much of light `index` reaches p, if it casts shadows: one comparison, bilinear, in its cube map. Lights without a
        // shadow map reach everything.
        float PointShadowAt(uint index, vec3 p, vec3 lightPos, float bias)
        {
            for (int s = 0; s < uShadowCount; ++s)
            {
                if (uint(shadows[s].lightIndex) != index) continue;
                vec3  d   = p - lightPos;
                float ref = (length(d) - bias) / shadows[s].farPlane;
                // The four texels around, compared and averaged. (Not texture(): with no derivatives in a compute shader,
                // OpenGL's translation asks for textureGrad, which cube map array shadows don't have.)
                vec4 lit = textureGather(uPointShadowMap, vec4(d, float(s)), ref);
                return dot(lit, vec4(0.25));
            }
            return 1.0;
        }

        void main()
        {
            ivec3 cell = ivec3(gl_GlobalInvocationID);
            if (any(greaterThanEqual(cell, uGrid.xyz))) return;
            vec3 size = vec3(uGrid.xyz);

            vec3  q     = (vec3(cell) + uJitter) / size;
            float depth = max(uMaxDistance * q.z * q.z, uNear);
            vec3  P     = WorldAt(uInvViewProjection, q.xy, depth, uNear, uFar);
            vec3  V     = normalize(P - uCameraPos);

            float height     = max(dot(P, uUp) - uBaseHeight, 0.0);
            float extinction = uDensity * (uFalloff > 0.0 ? exp(-height / uFalloff) : 1.0);

            vec3  light = uAmbient;
            float sun = 0.0;
            if (uDirLightColorEnabled.a > 0.5 && uDirScale > 0.0)
            {
                sun = Phase(dot(normalize(uDirLightDirIntensity.xyz), V)) * DirShadowAt(P);
                light += uDirLightColorEnabled.rgb * uDirLightDirIntensity.w * uDirScale * sun;
            }

            if (uHasLights != 0 && extinction > 0.0)
            {
                // No closer than the froxel is wide: the one around a lamp would blink as the jitter goes by it.
                float width = length(WorldAt(uInvViewProjection, q.xy + vec2(1.0 / size.x, 0.0), depth, uNear, uFar) - P);
                uint  base  = (uint(cell.y / 4) * uint(uGrid.w) + uint(cell.x / 4)) * 128u;
                uint  n     = lightGrid[base];
                for (uint k = 0u; k < n; ++k)
                {
                    uint word = lightGrid[base + 1u + (k >> 1)];
                    uint index = ((k & 1u) == 0u) ? (word & 0xFFFFu) : (word >> 16);
                    PointLight l = lights[index];
                    vec3  d  = P - l.posRadius.xyz;
                    float d2 = dot(d, d);
                    float r2 = d2 / (l.posRadius.w * l.posRadius.w);
                    if (r2 >= 1.0) continue;
                    float window = 1.0 - r2 * r2;   // the same falloff the surfaces get
                    float atten  = l.colorIntensity.a / max(d2, max(width * width, 0.01)) * window * window;
                    // The froxel is a volume, not a surface: the bias is about its own size, so its centre doesn't shadow itself.
                    float shadow = uShadowCount > 0 ? PointShadowAt(index, P, l.posRadius.xyz, max(width, 0.05)) : 1.0;
                    if (shadow <= 0.0) continue;
                    light += l.colorIntensity.rgb * atten * shadow * uPointScale * Phase(dot(d, V) / max(sqrt(d2), 1e-4));
                }
            }
            vec4  now = vec4(light * uAlbedo * extinction, extinction);
            float sunNow = sun * extinction;

            // Where the centre of this cell was in last frame's grid.
            if (uHistoryValid != 0)
            {
                vec3  w  = (vec3(cell) + 0.5) / size;
                vec3  C  = WorldAt(uInvViewProjection, w.xy, max(uMaxDistance * w.z * w.z, uNear), uNear, uFar);
                vec4  cl = uPrevViewProjection * vec4(C, 1.0);
                float pd = dot(uPrevDepthPlane, vec4(C, 1.0));
                vec3  h  = vec3(cl.xy / cl.w * 0.5 + 0.5, sqrt(max(pd, 0.0) / uMaxDistance));
                if (cl.w > 0.0 && pd > 0.0 && all(greaterThanEqual(h, vec3(0.0))) && all(lessThanEqual(h, vec3(1.0))))
                {
                    now = mix(now, textureLod(uHistoryTex, h, 0.0), 0.92);
                    sunNow = mix(sunNow, textureLod(uSunHistoryTex, h, 0.0).r, 0.92);
                }
            }
            if (any(isnan(now)) || any(isinf(now))) now = vec4(0.0);
            imageStore(uSunScatter, cell, vec4(isnan(sunNow) || isinf(sunNow) ? 0.0 : min(sunNow, 60000.0)));
            imageStore(uScatter, cell, min(now, vec4(60000.0)));
        }
    )GLSL";

    const char* const kIntegrate = R"GLSL(
        layout(local_size_x = 8, local_size_y = 8) in;
        layout(set = 1, binding = 0) uniform sampler3D uScatterTex;
        layout(set = 1, binding = 1, rgba16f) uniform writeonly image3D uIntegrated;
        layout(set = 1, binding = 2) uniform sampler3D uSunScatterTex;
        layout(set = 1, binding = 3, r32f) uniform writeonly image3D uSunIntegrated;
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uInvViewProjection;
            ivec4 uGrid;
            vec3  uCameraPos; float uNear;
            float uFar, uMaxDistance;
        };

        void main()
        {
            ivec2 px = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(px, uGrid.xy))) return;
            vec2 uv = (vec2(px) + 0.5) / vec2(uGrid.xy);
            // World distance per unit of depth along this ray.
            vec3  a = WorldAt(uInvViewProjection, uv, uNear, uNear, uFar), b = WorldAt(uInvViewProjection, uv, uFar, uNear, uFar);
            float stretch = length(b - a) / (uFar - uNear);

            vec3  sum = vec3(0.0);
            float sunSum = 0.0;
            float through = 1.0;
            float from = 0.0;
            for (int z = 0; z < uGrid.z; ++z)
            {
                float w     = float(z + 1) / float(uGrid.z);
                float to    = uMaxDistance * w * w;
                float len   = (to - from) * stretch;
                vec4  s     = texelFetch(uScatterTex, ivec3(px, z), 0);
                float trans = exp(-s.a * len);
                // Exact for constant light and density along the slice: the near part of it dims the far part.
                float sun   = texelFetch(uSunScatterTex, ivec3(px, z), 0).r;
                sum     += through * (s.a > 1e-6 ? s.rgb * (1.0 - trans) / s.a : s.rgb * len);
                sunSum  += through * (s.a > 1e-6 ? sun * (1.0 - trans) / s.a : sun * len);
                through *= trans;
                from     = to;
                imageStore(uIntegrated, ivec3(px, z), vec4(sum, through));   // up to the far side of the slice
                imageStore(uSunIntegrated, ivec3(px, z), vec4(sunSum));
            }
        }
    )GLSL";

    // The grid's light, and over it, with sharpShadows, the sun's part once more along this pixel's own ray: a few samples of
    // the shadow map instead of one per froxel, which blurs the shadows of anything a froxel or two wide. The grid's sun part
    // (uSunTex, worked out the same way) goes out to make room for it.
    const char* const kComposite = R"GLSL(
        layout(location = 0) in vec2 vUV;
        layout(set = 1, binding = 0) uniform sampler3D uFogTex;
        layout(set = 1, binding = 1) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 2) uniform sampler3D uSunTex;
        layout(set = 1, binding = 3) uniform sampler2DArrayShadow uDirShadowMap;
        layout(set = 1, binding = 4, std140) uniform DirLightBlock {
            vec4 uDirLightDirIntensity;
            vec4 uDirLightColorEnabled;
            mat4 uDirLightSpaceMatrices[4];
            vec4 uDirCascadeTexel;
            vec4 uDirCascadeDepthRange;
            vec4 uDirLightParams;
        };
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uInvProjection, uInvViewProjection;
            vec3  uCameraPos;  float uMaxDistance;
            vec3  uUp;         float uBaseHeight;
            vec3  uSunRadiance; float uDensity;     // sun colour x intensity x the component's scale x albedo
            vec3  uForward;    float uFalloff;      // the camera's view direction
            float uAnisotropy, uSlices, uNoise;
            int   uSamples;                         // 0: the grid alone
        };

        float Phase(float c)
        {
            float g = uAnisotropy;
            float d = max(1.0 + g * g - 2.0 * g * c, 1e-4);
            return (1.0 - g * g) / (4.0 * 3.14159265 * d * sqrt(d));
        }
        float DirShadowAt(vec3 p)
        {
            int count = int(uDirLightParams.x);
            for (int c = 0; c < count; ++c)
            {
                vec4 ls  = uDirLightSpaceMatrices[c] * vec4(p, 1.0);
                vec3 uvz = vec3(ls.xy / ls.w * 0.5 + 0.5, ls.z / ls.w);
                vec2 e   = abs(uvz.xy - 0.5) * 2.0;
                if (max(e.x, e.y) >= 0.97 || uvz.z > 1.0) continue;
                return textureGrad(uDirShadowMap, vec4(uvz.xy, float(c), uvz.z), vec2(0.0), vec2(0.0));
            }
            return 1.0;
        }

        float ViewDepth(ivec2 px)
        {
            float d = texelFetch(uDepthTex, px, 0).r;
            if (d >= 1.0) return uMaxDistance;
            vec4 v = uInvProjection * vec4((vec2(px) + 0.5) / vec2(textureSize(uDepthTex, 0)) * 2.0 - 1.0, d, 1.0);
            return min(-v.z / v.w, uMaxDistance);
        }
        float Dither(vec2 p) { return fract(52.9829189 * fract(dot(p + uNoise, vec2(0.06711056, 0.00583715)))); }

    #ifdef SHAFTS
        // At half resolution: the sun's light along the ray of full pixel 2p, and that pixel's depth.
        layout(location = 0) out vec2 FragShaft;
        void main()
        {
            ivec2 full  = textureSize(uDepthTex, 0);
            ivec2 px    = min(ivec2(gl_FragCoord.xy) * 2, full - 1);
            float depth = ViewDepth(px);
            vec2  uv    = (vec2(px) + 0.5) / vec2(full);
            float ign   = Dither(gl_FragCoord.xy);

            // The ray up to the surface (or to the fog's reach): the distance along it grows in step with view depth.
            vec4  far = uInvViewProjection * vec4(uv * 2.0 - 1.0, 1.0, 1.0);
            vec3  dir = normalize(far.xyz / far.w - uCameraPos);
            float perDepth = 1.0 / max(dot(dir, uForward), 1e-3);
            float stepDepth = depth / float(uSamples);

            // The cascades project orthographically: a point's place in each is linear along the ray. Worked out at both
            // ends, then each sample only mixes them.
            int  count = int(uDirLightParams.x);
            vec3 from[4], to[4];
            vec3 end = uCameraPos + dir * (depth * perDepth);
            for (int c = 0; c < count; ++c)
            {
                vec4 a = uDirLightSpaceMatrices[c] * vec4(uCameraPos, 1.0), b = uDirLightSpaceMatrices[c] * vec4(end, 1.0);
                from[c] = vec3(a.xy * 0.5 + 0.5, a.z);
                to[c]   = vec3(b.xy * 0.5 + 0.5, b.z);
            }
            float upStart = dot(uCameraPos, uUp) - uBaseHeight, upPerDepth = dot(dir, uUp) * perDepth;

            float sun = 0.0;
            for (int i = 0; i < uSamples; ++i)
            {
                float k = (float(i) + ign) / float(uSamples);
                float t = k * depth;   // view depth of the sample
                float height = max(upStart + upPerDepth * t, 0.0);
                float extinction = uDensity * (uFalloff > 0.0 ? exp(-height / uFalloff) : 1.0);
                float z = sqrt(clamp(t / uMaxDistance, 0.0, 1.0)) * uSlices;
                float through = textureLod(uFogTex, vec3(uv, (z - 0.5) / uSlices), 0.0).a;   // from the camera to there
                float lit = 1.0;
                for (int c = 0; c < count; ++c)
                {
                    vec3 uvz = mix(from[c], to[c], k);
                    vec2 e   = abs(uvz.xy - 0.5) * 2.0;
                    if (max(e.x, e.y) >= 0.97 || uvz.z > 1.0) continue;
                    lit = textureGrad(uDirShadowMap, vec4(uvz.xy, float(c), uvz.z), vec2(0.0), vec2(0.0));
                    break;
                }
                sun += extinction * through * lit;
            }
            sun *= stepDepth * perDepth * Phase(dot(normalize(uDirLightDirIntensity.xyz), dir));
            FragShaft = vec2(sun, depth);
        }
    #else
        layout(location = 0) out vec4 FragColor;
        layout(set = 1, binding = 5) uniform sampler2D uShaftTex;   // SHAFTS' result
        void main()
        {
            ivec2 px    = ivec2(gl_FragCoord.xy);
            float depth = ViewDepth(px);
            // Dithered by a fraction of a slice: 16-bit steps of a smooth gradient would show as bands.
            float z   = sqrt(depth / uMaxDistance) * uSlices + (Dither(gl_FragCoord.xy) - 0.5) * 0.5;
            vec3  at  = vec3(vUV, (z - 0.5) / uSlices);
            // Inside the first slice: from nothing at the camera.
            float first = clamp(z, 0.0, 1.0);
            vec4  fog = mix(vec4(0.0, 0.0, 0.0, 1.0), textureLod(uFogTex, at, 0.0), first);

            if (uSamples > 0)
            {
                // Half pixel h stands for full pixel 2h: bilinear between the four around, each if it is the same surface.
                ivec2 size = textureSize(uShaftTex, 0);
                vec2  pos = vec2(px) * 0.5;
                ivec2 p0  = ivec2(pos);
                vec2  f   = pos - vec2(p0);
                float sum = 0.0, wsum = 0.0;
                for (int y = 0; y < 2; ++y)
                for (int x = 0; x < 2; ++x)
                {
                    vec2  s = texelFetch(uShaftTex, min(p0 + ivec2(x, y), size - 1), 0).rg;
                    float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
                    w *= max(0.0, 1.0 - abs(s.g - depth) / (0.02 * depth + 0.1)) + 1e-4;
                    sum += s.r * w; wsum += w;
                }
                float gridSun = textureLod(uSunTex, at, 0.0).r * first;
                fog.rgb = max(fog.rgb + uSunRadiance * (sum / wsum - gridSun), vec3(0.0));
            }
            FragColor = fog;   // blended: scene * a + rgb
        }
    #endif
    )GLSL";
}

void VolumetricFog::Init()
{
    m_injectPipe = PassUtils::BuildCompute("fogInject", std::string(kCommon) + kInject);
    m_integratePipe = PassUtils::BuildCompute("fogIntegrate", std::string(kCommon) + kIntegrate);
    rhi::RenderState over;
    over.blend = true;
    over.srcRGB = rhi::BlendFactor::One;
    over.dstRGB = rhi::BlendFactor::SrcAlpha;
    over.srcAlpha = rhi::BlendFactor::Zero;
    over.dstAlpha = rhi::BlendFactor::One;
    m_compositePipe = PassUtils::BuildFullscreen("fogComposite", std::string(kCommon) + kComposite, rhi::Format::RGBA16F, over);
    m_shaftPipe = PassUtils::BuildFullscreen("fogShafts", std::string(kCommon) + "#define SHAFTS 1\n" + kComposite, rhi::Format::RG16F);
}

void VolumetricFog::ReleaseTargets()
{
    m_scatter.Release();
    rhi::Release(m_integrated);
    m_sunScatter.Release();
    rhi::Release(m_sunIntegrated);
    rhi::Release(m_shafts);
    rhi::Release(m_lightGrid);
    m_lightGridBytes = 0;
    m_active = false;
}

void VolumetricFog::Release()
{
    ReleaseTargets();
    rhi::Release(m_injectPipe);
    rhi::Release(m_integratePipe);
    rhi::Release(m_compositePipe);
    rhi::Release(m_shaftPipe);
}

bool VolumetricFog::Build(const FrameContext& ctx, const VolumetricFogComponent& fog, int quality, const Inputs& in)
{
    m_active = false;
    if (!m_injectPipe || !m_integratePipe || !m_compositePipe || fog.density <= 0.0f || fog.maxDistance <= 0.0f) return false;
    using E = rhi::BindEntry;
    rhi::Device& d = rhi::D();

    static constexpr glm::ivec3 kGrids[kQualityLevels] = { { 96, 54, 48 }, { 128, 72, 64 }, { 160, 90, 64 }, { 240, 135, 96 } };
    const glm::ivec3 grid = kGrids[std::clamp(quality, 0, kQualityLevels - 1)];
    rhi::TextureDesc t;
    t.type = rhi::TextureType::Tex3D;
    t.format = rhi::Format::RGBA16F;
    t.width = grid.x;
    t.height = grid.y;
    t.depth = grid.z;
    t.storage = true;
    t.sampler = rhi::SamplerDesc::LinearClamp();
    t.debugName = "FogScatter";
    m_scatter.Ensure(t);
    t.debugName = "FogIntegrated";
    PassUtils::EnsureTexture(m_integrated, t);
    t.format = rhi::Format::R32F;
    t.debugName = "FogSunScatter";
    m_sunScatter.Ensure(t);
    t.debugName = "FogSunIntegrated";
    PassUtils::EnsureTexture(m_sunIntegrated, t);

    const float maxDistance = std::min(fog.maxDistance, ctx.farPlane);
    const glm::mat4 invViewProjection = glm::inverse(ctx.viewProjectionNoJitter);

    // The point lights of each column of froxels: the Forward+ culling on an imaginary screen where a light grid tile is
    // 4x4 froxels, without depth bounds (the lists of the real one only hold lights that reach a surface).
    const glm::ivec2 tiles = (glm::ivec2(grid) + kFroxelsPerTile - 1) / kFroxelsPerTile;
    const bool hasLights = in.lightCullPipe && in.lightCount > 0 && fog.pointLightScale > 0.0f;
    const size_t gridBytes = static_cast<size_t>(tiles.x) * tiles.y * LightGrid::kWordsPerTile * sizeof(uint32_t);
    if (!m_lightGrid || m_lightGridBytes != gridBytes) {
        rhi::Release(m_lightGrid);
        m_lightGrid = d.CreateBuffer(gridBytes, rhi::BufferStorage, rhi::BufferMemory::GpuOnly, nullptr, "FogLightGrid");
        m_lightGridBytes = gridBytes;
    }
    if (hasLights) {
        LightGrid::CullPass c{};
        c.view = ctx.view;
        c.invProjection = glm::inverse(ctx.projectionNoJitter);
        c.screenSize = glm::ivec2(grid) * (LightGrid::kTileSize / kFroxelsPerTile);
        c.useDepth = 0;
        c.lightCount = in.lightCount;
        c.tilesX = tiles.x;
        rhi::ComputePassDesc pass;
        pass.name = "FogLightCull";
        pass.bufferWrites = { m_lightGrid };
        d.BeginComputePass(pass);
        d.SetPipeline(in.lightCullPipe);
        d.SetResources(rhi::kSetResources, { E::Tex(LightGrid::kCullDepth, ctx.white), E::Ssbo(LightGrid::kCullLights, in.lights),
            E::Ssbo(LightGrid::kCullGrid, m_lightGrid) });
        d.SetConstants(rhi::ConstantSlot::Draw, c);
        d.Dispatch(static_cast<uint32_t>(tiles.x), static_cast<uint32_t>(tiles.y), 1);
        d.EndComputePass();
    }

    InjectConstants c{};
    c.invViewProjection = invViewProjection;
    c.prevViewProjection = ctx.prevViewProjectionNoJitter;
    c.prevDepthPlane = -glm::vec4(m_prevView[0][2], m_prevView[1][2], m_prevView[2][2], m_prevView[3][2]);
    c.grid = glm::ivec4(grid, tiles.x);
    c.cameraPos = ctx.cameraPos;
    c.nearPlane = ctx.nearPlane;
    c.farPlane = ctx.farPlane;
    // A slower sequence than the pixel jitter's: 16 spots in three dimensions.
    {
        auto halton = [](uint32_t i, uint32_t base) {
            float f = 1.0f, r = 0.0f;
            for (; i > 0; i /= base) { f /= float(base); r += f * float(i % base); }
            return r;
        };
        const uint32_t i = static_cast<uint32_t>(ctx.frame % 16) + 1;
        c.jitter = glm::vec3(halton(i, 2), halton(i, 3), halton(i, 5));
    }
    c.albedo = fog.albedo;
    c.density = fog.density;
    c.ambient = in.ambient + fog.ambient;
    c.anisotropy = glm::clamp(fog.anisotropy, -0.95f, 0.95f);
    c.up = glm::length(fog.upAxis) > 1e-6f ? glm::normalize(fog.upAxis) : glm::vec3(0.0f, 1.0f, 0.0f);
    c.baseHeight = fog.baseHeight;
    c.falloff = fog.heightFalloff;
    c.maxDistance = maxDistance;
    c.dirScale = fog.directionalLightScale;
    c.pointScale = fog.pointLightScale;
    c.historyValid = (m_scatter.CanReuse(ctx) && m_maxDistance == maxDistance) ? 1 : 0;
    c.hasLights = hasLights ? 1 : 0;
    c.shadowCount = (hasLights && in.pointShadow && in.shadows) ? in.shadowCount : 0;

    const rhi::Texture scatter = m_scatter.Current();
    const rhi::Texture history = m_scatter.Previous();
    const rhi::Texture sunScatter = m_sunScatter.Current();
    const rhi::Texture sunHistory = m_sunScatter.Previous();
    {
        rhi::ComputePassDesc pass;
        pass.name = "FogInject";
        pass.reads = { in.dirShadow };
        if (c.shadowCount > 0) pass.reads.push_back(in.pointShadow);
        if (c.historyValid) { pass.reads.push_back(history); pass.reads.push_back(sunHistory); }
        pass.writes = { scatter, sunScatter };
        d.BeginComputePass(pass);
        d.SetPipeline(m_injectPipe);
        d.SetResources(rhi::kSetResources, { E::Tex(0, c.historyValid ? history : rhi::Texture{}), E::Image(1, scatter),
            E::Tex(2, in.dirShadow, in.dirShadowCompare), E::Ubo(3, in.dirLight), E::Ssbo(4, in.lights), E::Ssbo(5, m_lightGrid),
            E::Image(6, sunScatter), E::Tex(7, c.historyValid ? sunHistory : rhi::Texture{}),
            E::Tex(8, c.shadowCount > 0 ? in.pointShadow : rhi::Texture{}, in.pointShadowCompare), E::Ssbo(9, in.shadows) });
        d.SetConstants(rhi::ConstantSlot::Draw, c);
        d.Dispatch((grid.x + 3) / 4, (grid.y + 3) / 4, (grid.z + 3) / 4);
        d.EndComputePass();
    }
    m_scatter.Advance(ctx);
    m_sunScatter.Advance(ctx);
    {
        IntegrateConstants k{};
        k.invViewProjection = invViewProjection;
        k.grid = c.grid;
        k.cameraPos = ctx.cameraPos;
        k.nearPlane = ctx.nearPlane;
        k.farPlane = ctx.farPlane;
        k.maxDistance = maxDistance;
        rhi::ComputePassDesc pass;
        pass.name = "FogIntegrate";
        pass.reads = { scatter, sunScatter };
        pass.writes = { m_integrated, m_sunIntegrated };
        d.BeginComputePass(pass);
        d.SetPipeline(m_integratePipe);
        d.SetResources(rhi::kSetResources, { E::Tex(0, scatter), E::Image(1, m_integrated), E::Tex(2, sunScatter), E::Image(3, m_sunIntegrated) });
        d.SetConstants(rhi::ConstantSlot::Draw, k);
        d.Dispatch((grid.x + 7) / 8, (grid.y + 7) / 8, 1);
        d.EndComputePass();
    }
    m_prevView = ctx.view;
    m_maxDistance = maxDistance;
    m_in = in;
    m_sunColor = in.sunColor;
    m_fog = fog;
    m_active = true;
    return true;
}

void VolumetricFog::Composite(const FrameContext& ctx, rhi::Texture sceneDepth, int sharpShadowSamples)
{
    if (!m_active) return;
    CompositeConstants c{};
    c.invProjection = glm::inverse(ctx.projection);
    c.invViewProjection = glm::inverse(ctx.projection * ctx.view);
    c.cameraPos = ctx.cameraPos;
    c.maxDistance = m_maxDistance;
    c.up = glm::length(m_fog.upAxis) > 1e-6f ? glm::normalize(m_fog.upAxis) : glm::vec3(0.0f, 1.0f, 0.0f);
    c.baseHeight = m_fog.baseHeight;
    c.sunRadiance = m_sunColor * m_fog.directionalLightScale * m_fog.albedo;
    c.density = m_fog.density;
    c.forward = -glm::vec3(ctx.view[0][2], ctx.view[1][2], ctx.view[2][2]);
    c.falloff = m_fog.heightFalloff;
    c.anisotropy = glm::clamp(m_fog.anisotropy, -0.95f, 0.95f);
    c.slices = static_cast<float>(rhi::D().GetTextureDesc(m_integrated)->depth);
    c.noise = ctx.jitter != glm::vec2(0.0f) ? 5.588238f * float(ctx.frame % 64) : 0.0f;
    c.samples = (m_in.dirShadow && m_fog.directionalLightScale > 0.0f && m_shaftPipe) ? sharpShadowSamples : 0;
    using E = rhi::BindEntry;
    std::vector<E> inputs = { E::Tex(0, m_integrated), E::Tex(1, sceneDepth), E::Tex(2, m_sunIntegrated),
        E::Tex(3, m_in.dirShadow, m_in.dirShadowCompare), E::Ubo(4, m_in.dirLight) };
    if (c.samples > 0) {
        const glm::ivec2 half = (ctx.size + 1) / 2;
        PassUtils::EnsureTarget(m_shafts, rhi::Format::RG16F, half.x, half.y, rhi::Filter::Nearest, "FogShafts");
        PassUtils::Fullscreen(ctx.quad, "FogShafts", m_shafts, m_shaftPipe, inputs, c);
        inputs.push_back(E::Tex(5, m_shafts));
    } else {
        rhi::Release(m_shafts);
    }
    PassUtils::Fullscreen(ctx.quad, "FogComposite", ctx.color, m_compositePipe, inputs, c, rhi::LoadOp::Load);
}
