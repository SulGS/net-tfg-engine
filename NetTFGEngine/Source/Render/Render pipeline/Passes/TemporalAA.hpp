#pragma once
// TEMPORAL ANTI-ALIASING. Every frame is drawn with the image shifted by a different fraction of a pixel (JitterFor) and
// blended into the previous result, looked up where each pixel was then (VelocityPass): after a few frames each pixel
// holds the average of many positions inside it. Unlike MSAA it also smooths what is inside a triangle (specular
// highlights, alpha tests, noisy shadows), and the scene is shaded once per pixel.
//
// What keeps old colours from leaving trails: the history is limited to the range of colours around the pixel in the
// new frame, and the REACTIVE MASK says where the image changed for reasons the velocities don't know. Additive meshes,
// blended surfaces and particles write neither depth nor velocity, so the mask is made by comparing the scene before and
// after drawing them (BeginReactive / EndReactive); no material has to do anything.

#include "HistoryTexture.hpp"

class TemporalAA
{
public:
    void Init();
    void Release();
    void ReleaseTargets();

    // This frame's offset in pixels, -0.5..0.5: 8 points of the Halton (2, 3) sequence.
    static glm::vec2 JitterFor(uint64_t frame);

    // Around every step that draws something without velocity. `drew`: whether it drew anything (nothing to compare if
    // not). The first BeginReactive of a frame empties the mask.
    void BeginReactive(const FrameContext& ctx);
    void EndReactive(const FrameContext& ctx, bool drew);

    // ctx.color -> anti-aliased, in place. sharpness 0..1 makes up for the softening of resampling the history.
    void Execute(const FrameContext& ctx, float sharpness);

private:
    rhi::Pipeline  m_reactivePipe, m_resolvePipe, m_sharpenPipe;
    HistoryTexture m_history;
    rhi::Texture   m_before;         // the scene before a reactive step
    rhi::Texture   m_reactive;       // R8, 0 = the velocity tells the whole story, 1 = don't trust the history
    uint64_t       m_reactiveFrame = ~0ull;
    bool           m_anyReactive = false;
};
