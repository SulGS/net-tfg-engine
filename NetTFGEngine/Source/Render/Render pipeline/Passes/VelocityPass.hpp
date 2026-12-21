#pragma once
// Screen-space velocity of every pixel since the last frame (RG16F, UV units, this frame's position minus last frame's):
// the camera's motion, from reprojecting the depth, plus the object's own from the GBuffer. Whatever reuses the previous
// frame, and the motion blur, reads it. Sky pixels move with the camera's rotation.

#include "PassUtils.hpp"

class VelocityPass
{
public:
    void Init();
    void Release();
    void ReleaseTargets() { rhi::Release(m_velocity); }

    // Needs ctx.depth and the GBuffer's object velocity. The result is also what it returns.
    rhi::Texture Execute(const FrameContext& ctx, rhi::Texture objectVelocity);

private:
    rhi::Pipeline m_pipe;
    rhi::Texture  m_velocity;
};
