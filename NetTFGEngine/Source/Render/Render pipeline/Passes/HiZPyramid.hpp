#pragma once
// HIERARCHICAL Z. The GBuffer's depth reduced level by level, each cell keeping the nearest and the farthest distance of
// the pixels it covers: 2x2 pixels in level 0, 4x4 in level 1... One read then answers for a whole block of the screen:
//   - rays over the screen (reflections, SSGI) cross the empty ones in one step (TraceSource)
//   - an object farther than everything its screen rectangle holds can't be seen (OcclusionCuller)
// Needs compute shaders.

#include "PassUtils.hpp"

class HiZPyramid
{
public:
    static constexpr int kLevels = 7;   // the last one in cells of 128 pixels

    void Init();
    void Release();
    void ReleaseTargets() { rhi::Release(m_tex); }

    // From ctx.depth. Null when it can't be built.
    rhi::Texture Execute(const FrameContext& ctx);
    // RG32F, distances along the view axis: r = nearest, g = farthest; 1e6 for the background. Cell (x, y) of level l
    // covers the pixels from (x, y) * (2 << l); cells off the image hold (1e6, 0).
    rhi::Texture Result() const { return m_tex; }
    bool Available() const { return m_firstPipe && m_secondPipe; }

    // GLSL: bool HiZTrace(origin, dir, maxDistance, thickness, maxIterations, size, out t), in view space. The shader
    // has before it: HIZ_BINDING; `mat4 uProjection`; HIZ_CELL, the pixels across of the finest cell to test (1, 2 or 4);
    // and `float HiZFine(ivec2 cell)`, the distance in one of those.
    static const char* const TraceSource;

private:
    rhi::Pipeline m_firstPipe, m_secondPipe;
    rhi::Texture  m_tex;
};
