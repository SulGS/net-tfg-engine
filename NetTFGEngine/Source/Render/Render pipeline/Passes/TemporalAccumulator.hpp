#pragma once
// Averages a noisy screen-space effect over time: each pixel mixes a little of this frame's result into what it had, looked
// up where it was (FrameContext::velocity). The effect changes its noise pattern every frame (NoiseOffset) and needs far
// fewer samples for the same smoothness.

#include "HistoryTexture.hpp"

class TemporalAccumulator
{
public:
    enum class Kind {
        Scalar,   // one value (occlusion): history dropped where another surface was in view, told by the depth
        Color,    // premultiplied colour + alpha (reflections): history limited to the colours around the pixel, since
                  // what a surface reflects doesn't move with it
    };

    void Init(Kind kind);
    void Release();
    void ReleaseTargets() { m_history.Release(); }

    // `input` at the render resolution / scale, with the view-space Z of the same pixels. Returns the average (Scalar: in
    // the red channel), bilinear. Without a velocity to follow, the input itself.
    rhi::Texture Execute(const FrameContext& ctx, rhi::Texture input, rhi::Texture linearDepth, int scale);

    // To add to gl_FragCoord.xy in the effect's dither: another pattern each frame, 8 in all.
    static float NoiseOffset(const FrameContext& ctx) { return ctx.velocity ? 5.588238f * float(ctx.frame % 8) : 0.0f; }

private:
    Kind           m_kind = Kind::Scalar;
    rhi::Pipeline  m_pipe;
    rhi::Pipeline  m_computePipe;   // Scalar: the same, for the compute queue (ctx.asyncCompute)
    HistoryTexture m_history;
};
