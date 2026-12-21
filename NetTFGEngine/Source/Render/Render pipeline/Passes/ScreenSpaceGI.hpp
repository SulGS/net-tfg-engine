#pragma once
// SCREEN-SPACE GLOBAL ILLUMINATION: the light surfaces bounce onto each other, as far as the screen shows it. From every
// second pixel a ray or a few leave in random directions over the surface, weighted like its diffuse reflection, and bring
// the colour of what they hit (HiZPyramid). Very noisy, so it is averaged over some 16 frames, following the surfaces,
// and then smoothed along them (a-trous: three passes, each twice as spread). One bounce; what is off the screen or hidden
// behind something gives no light.

#include "PassUtils.hpp"
#include "HistoryTexture.hpp"

class ScreenSpaceGI
{
public:
    struct Settings {
        int   rays = 1;               // per traced pixel
        int   iterations = 32;        // steps of each, at most
        float maxDistance = 30.0f;    // world units
        float thickness = 1.5f;       // how far behind a surface a ray still hits it
        float intensity = 1.0f;       // 1 = as much light as there is
    };

    void Init();
    void Release();
    void ReleaseTargets();

    // Adds it to ctx.color, the lit opaque scene. Needs ctx.velocity and a pyramid of this frame's depth.
    void Execute(const FrameContext& ctx, rhi::Texture hiZ, rhi::Texture albedo, rhi::Texture material, const Settings& s);
    // The light alone, at half the render resolution (rgb), before the surfaces' colour.
    rhi::Texture Result() const { return m_result; }

private:
    rhi::Pipeline  m_copyPipe, m_tracePipe, m_accumulatePipe, m_blurPipe, m_compositePipe;
    rhi::Texture   m_scene, m_trace, m_blur[2], m_result;
    HistoryTexture m_history;         // rgb = light, a = distance of the surface
};
