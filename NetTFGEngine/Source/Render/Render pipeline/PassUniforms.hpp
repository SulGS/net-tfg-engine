#pragma once
// CPU side of the uniform blocks of the engine's own passes (rhi::ConstantSlot::Draw, `layout(set = 2, binding = 0,
// std140) uniform Pass { ... };` in each shader): same members, same order, padded to 16 bytes. std140 rules that matter here:
// a mat4 or vec4 starts at a multiple of 16, a vec2 at a multiple of 8, a vec3 at a multiple of 16 (the next scalar
// fills its fourth component), a mat3 is three vec4, and a bool is a 4-byte int.

#include <cstdint>
#include <glm/glm.hpp>

namespace PassUniforms
{
    // RenderSystem_Shaders.cpp
    struct PointShadow {
        glm::mat4 lightSpaceMatrices[6];
        glm::vec3 lightPos; float farPlane;
    };
    struct DirShadow {
        glm::mat4 lightSpaceMatrix;
        glm::mat4 model{ 1.0f };          // unused by the instanced program
    };
    struct GBuffer {
        glm::mat4 viewProjection;         // instanced program
        glm::mat4 view;                   // instanced program
        glm::mat4 modelViewProjection{ 1.0f };
        glm::mat4 prevModelViewProjection{ 1.0f };
        glm::vec4 viewNormalMatrix[3] = {};
        float     hasEnvReflection; float pad[3] = {};

        void SetNormalMatrix(const glm::mat3& m) { for (int c = 0; c < 3; ++c) viewNormalMatrix[c] = glm::vec4(m[c], 0.0f); }
    };
    struct Fxaa { glm::vec2 texelSize; float subpix, edgeThreshold; float edgeThresholdMin; float pad[3] = {}; };
    struct LinearDepth { glm::mat4 invProjection; int32_t scale; float pad[3] = {}; };
    struct Ssr {
        glm::mat4 projection, invProjection;
        int32_t   scale, steps; float maxDistance, thickness;
        float     maxRoughness, intensity, maxLod, noise;
    };
    struct SsrCopy { float maxLuminance; float pad[3] = {}; };
    struct SsrComposite { glm::mat4 invProjection; int32_t scale; float fogDistance; float pad[2] = {}; };
    struct FsrEasu { uint32_t con0[4], con1[4], con2[4], con3[4]; };
    struct FsrRcas { uint32_t con[4]; };
    struct Copy { int32_t nearest; float pad[3] = {}; };

    // RenderSystem_Environment.cpp
    struct EnvSky {
        glm::vec4 worldToSky[3];
        int32_t   hasSky, face, size; float intensity;
        float     lod; float pad[3] = {};
    };
    struct SkyBackground { glm::mat4 clipToSky; float intensity; float pad[3] = {}; };
    struct EnvPrefilter { int32_t face, targetSize; float sourceSize, roughness; int32_t sampleCount; float pad[3] = {}; };
    struct EnvBrdf { int32_t size, sampleCount; float pad[2] = {}; };
    struct EnvEquirect { int32_t face, size; float lod; float pad = 0.0f; };

    static_assert(sizeof(PointShadow) == 400 && sizeof(DirShadow) == 128 && sizeof(GBuffer) == 320);
    static_assert(sizeof(Fxaa) == 32 && sizeof(LinearDepth) == 80 && sizeof(Ssr) == 160);
    static_assert(sizeof(EnvSky) == 80 && sizeof(EnvPrefilter) == 32);
}
