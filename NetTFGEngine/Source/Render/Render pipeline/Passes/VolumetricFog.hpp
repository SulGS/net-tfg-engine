#pragma once
// VOLUMETRIC FOG (Wronski 2014, Hillaire 2015). The space in front of the camera, out to the component's distance, is
// divided into a 3D grid of cells ("froxels"): a cell is a patch of the screen and a range of depth. Three steps:
//   1. inject      how much light each cell scatters towards the camera and how much it blocks: the directional light
//                  through its shadow cascades (shafts of light), every point light reaching it, and the ambient. One
//                  sample per cell, at another spot inside it each frame, averaged with the previous frames' grid.
//   2. integrate   front to back: what reaches the camera from everything before each cell, and the share of what is
//                  behind it that still gets through.
//   3. composite   over the finished opaque scene, by its depth. Blended surfaces and particles are drawn later and look
//                  themselves up in the same grid (engine/fog.glsl).
// Needs compute shaders. Point lights with a shadow map cast their shadows in it too, at the grid's resolution.

#include "PassUtils.hpp"
#include "HistoryTexture.hpp"
#include "ecs/ecs_common.hpp"

class VolumetricFog
{
public:
    // What RenderSystem has ready by then.
    struct Inputs {
        rhi::Pipeline    lightCullPipe;       // LightGrid::CullSource; null: the point lights are left out
        rhi::BufferSlice lights;              // GPUPointLight[]
        int              lightCount = 0;
        rhi::BufferSlice dirLight;            // GPUDirLight, with its cascades
        rhi::Texture     dirShadow;
        rhi::Sampler     dirShadowCompare;
        // The point lights' shadow maps (cube map array) and what says which light has which (GPUShadowData[]).
        rhi::Texture     pointShadow;
        rhi::Sampler     pointShadowCompare;
        rhi::BufferSlice shadows;
        int              shadowCount = 0;
        glm::vec3        ambient{ 0.0f };     // radiance arriving from all around
        glm::vec3        sunColor{ 0.0f };    // the directional light's colour x intensity
    };

    void Init();
    void Release();
    void ReleaseTargets();

    // Steps 1 and 2. quality: 0.., an index into the grid sizes. False: nothing to show (no fog, no compute).
    bool Build(const FrameContext& ctx, const VolumetricFogComponent& fog, int quality, const Inputs& in);
    // Step 3, over ctx.color. sceneDepth: the depth it was drawn with. sharpShadowSamples > 0: the sun's part follows each
    // pixel's ray over the shadow map with that many samples, at half resolution (the shafts as sharp as the shadows on the ground), instead of
    // the grid's, where anything a froxel or two wide blurs away. Only for this composite: what is drawn later through the
    // fog (engine/fog.glsl) still gets the grid's.
    void Composite(const FrameContext& ctx, rhi::Texture sceneDepth, int sharpShadowSamples);

    // For shaders that look the fog up: rgb = light added, a = share of what is behind that gets through. Null when off.
    rhi::Texture Volume() const { return m_active ? m_integrated : rhi::Texture{}; }
    float MaxDistance() const { return m_active ? m_maxDistance : 0.0f; }

    static constexpr int kQualityLevels = 4;

private:
    rhi::Pipeline m_injectPipe, m_integratePipe, m_compositePipe;
    rhi::Pipeline m_shaftPipe;        // the sun along each ray, at half resolution
    rhi::Texture  m_shafts;           // its result: light, depth
    HistoryTexture m_scatter;         // rgb = light scattered per unit of distance, a = extinction
    HistoryTexture m_sunScatter;      // the sun's part of it, per unit of the sun's radiance
    rhi::Texture  m_sunIntegrated;
    Inputs        m_in;               // Build's, for Composite
    VolumetricFogComponent m_fog;
    glm::vec3     m_sunColor{ 0.0f };
    rhi::Texture  m_integrated;
    rhi::Buffer   m_lightGrid;
    size_t        m_lightGridBytes = 0;
    glm::mat4     m_prevView{ 1.0f };
    float         m_maxDistance = 0.0f;
    bool          m_active = false;
};
