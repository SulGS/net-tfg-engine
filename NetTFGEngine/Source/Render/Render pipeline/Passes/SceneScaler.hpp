#pragma once
// The finished HDR scene at another size: Catmull-Rom, on range-compressed colours so a very bright pixel doesn't ring.
// What RenderSystem::HandOverScene uses to take the scene to the output resolution before the post-process.

#include "PassUtils.hpp"

class SceneScaler
{
public:
    void Init();
    void Release();
    void ReleaseTargets() { rhi::Release(m_scaled); }
    // ctx.color at `size`, as a texture of its own.
    rhi::Texture Execute(const FrameContext& ctx, const glm::ivec2& size);

private:
    rhi::Pipeline m_pipe;
    rhi::Texture  m_scaled;
};
