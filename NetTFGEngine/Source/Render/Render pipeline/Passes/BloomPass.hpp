#pragma once
// BLOOM over a chain of halved images (Jimenez 2014, "Next Generation Post Processing in Call of Duty"): what passes the
// threshold is filtered down level by level and added back up, so each level contributes a glow twice as wide as the one
// before. Wide and smooth for a fraction of what a large blur costs, and without its boxy shape.

#include "PassUtils.hpp"
#include <vector>

class BloomPass
{
public:
    struct Settings {
        float threshold = 0.65f;   // luminance where a colour starts to glow; a soft knee eases into it
        int   levels = 6;          // halvings: how wide the glow gets (fewer on small images)
        float scatter = 0.7f;      // 0..1, share of each level that comes from the wider ones
    };

    void Init();
    void Release();
    void ReleaseTargets();
    // The glow of ctx.color, at half resolution, to be added to it scaled by the strength. Energy is kept: it is as
    // bright as what passed the threshold, only spread out.
    rhi::Texture Execute(const FrameContext& ctx, const Settings& s);
    // The last result (null when off).
    rhi::Texture Result() const { return m_up.empty() ? rhi::Texture{} : m_up[0]; }

private:
    rhi::Pipeline m_downPipe, m_upPipe;
    std::vector<rhi::Texture> m_down, m_up;   // [i] = 1 / 2^(i+1) of the resolution; the last level has no m_up
    glm::ivec2 m_size{ 0 };
    int        m_levels = 0;
};
