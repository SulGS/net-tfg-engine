#pragma once
// AUTOMATIC EXPOSURE: a histogram of the scene's luminance gives its average, leaving out the darkest and brightest ends,
// and the exposure moves towards the one that brings that average to middle grey, like an eye adapting. All on the GPU: the
// result is a 1x1 texture the tonemapper reads in the same frame.

#include "PassUtils.hpp"

class AutoExposure
{
public:
    struct Settings {
        float minEV = -2.0f, maxEV = 2.0f;                  // how far it may darken / brighten, in stops
        float speedBrighten = 1.5f, speedDarken = 3.0f;     // per second; eyes take longer to get used to the dark
    };

    void Init();
    void Release();
    void ReleaseTargets();
    // 1x1 R32F: what to multiply ctx.color by. Null without compute support.
    rhi::Texture Execute(const FrameContext& ctx, const Settings& s);

private:
    rhi::Pipeline m_histogramPipe, m_adaptPipe;
    rhi::Buffer   m_histogram;
    rhi::Texture  m_exposure;
    bool          m_started = false;
};
