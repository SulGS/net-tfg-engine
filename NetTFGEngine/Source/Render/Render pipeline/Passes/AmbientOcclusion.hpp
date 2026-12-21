#pragma once
// SCREEN-SPACE AMBIENT OCCLUSION, ground-truth flavour (GTAO, Jimenez et al. 2016). For a few directions on the screen it
// walks both ways over the depth buffer to find how high the surroundings rise, the horizon, and integrates exactly the
// cosine-weighted light that still comes in between the two. Closer to the real thing than testing random points, with
// fewer samples. Then a depth-aware blur over the 4x4 noise pattern and the average over time.

#include "PassUtils.hpp"
#include "TemporalAccumulator.hpp"

class AmbientOcclusion
{
public:
    struct Settings {
        int   samples = 32;        // quality: 16 / 32 / 64 and around
        float radius = 1.5f;       // world units: how far an occluder counts
        float intensity = 1.5f;    // exponent on the visibility
    };

    void Init();
    void Release();
    void ReleaseTargets();

    // linearDepth: view-space Z at the render resolution / scale, which is also the result's. 1 = open, 0 = closed, in the
    // red channel, for what the ambient light is multiplied by.
    rhi::Texture Execute(const FrameContext& ctx, rhi::Texture linearDepth, int scale, const Settings& s);
    // The last result; null when off.
    rhi::Texture Result() const { return m_result; }

private:
    rhi::Pipeline m_aoPipe, m_blurPipe;
    rhi::Pipeline m_aoComputePipe, m_blurComputePipe;   // the same, for the compute queue (ctx.asyncCompute)
    rhi::Texture  m_raw, m_blurred, m_result;
    TemporalAccumulator m_accumulator;
};
