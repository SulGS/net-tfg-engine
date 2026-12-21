#pragma once
// MOTION BLUR, after McGuire et al. 2012 ("A Reconstruction Filter for Plausible Motion Blur"). The velocities become blur
// RADII in pixels (half the displacement during the exposure), clamped to one tile. Tile max + 3x3 neighbour max give
// every pixel the largest blur that can reach it, so a moving object also smears over the static background around it
// instead of only inside its own silhouette.

#include "PassUtils.hpp"

class MotionBlur
{
public:
    void Init();
    void Release();
    void ReleaseTargets();

    // Over ctx.color, in place, at whatever size it has. linearDepth: view-space Z at the render resolution / depthScale.
    // strength: shutter time as a fraction of a 1/60 s frame. Nothing to do on a frame without history.
    void Execute(const FrameContext& ctx, rhi::Texture linearDepth, int depthScale, float strength, int samples);

private:
    rhi::Pipeline m_radiusPipe, m_tileMaxPipe, m_neighborMaxPipe, m_gatherPipe;
    rhi::Texture  m_radius, m_tileMax, m_neighborMax, m_source;
};
