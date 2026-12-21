#pragma once
// CONTACT SHADOWS of the directional light: a short march over the depth buffer from each pixel towards the light, for the
// details the shadow map is too coarse for (its texels, its bias) right where things touch. Multiplied into the cascades'
// shadow by the default shader.

#include "PassUtils.hpp"

class ContactShadows
{
public:
    void Init();
    void Release();
    void ReleaseTargets() { rhi::Release(m_mask); }

    // lightDirection: world space, towards the scene. length: world units. The result is R8 at the render resolution,
    // 1 = lit.
    rhi::Texture Execute(const FrameContext& ctx, const glm::vec3& lightDirection, float length, int steps);
    rhi::Texture Result() const { return m_mask; }

private:
    rhi::Pipeline m_pipe;
    rhi::Texture  m_mask;
};
