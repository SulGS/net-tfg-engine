#pragma once
// From the HDR scene to the displayed image: bloom added, exposure, tone curve, the scene's grading and the film's marks.
// The tone curve comes from RenderSettings; everything else from the scene's PostProcessComponent (defaults: nothing).

#include "PassUtils.hpp"
#include "ecs/ecs_common.hpp"
#include <string>

class Tonemapper
{
public:
    void Init();
    void Release();

    // ctx.color -> target (RGBA8, gamma encoded). bloom and exposure may be null: none, and 1.
    void Execute(const FrameContext& ctx, const PostProcessComponent& post, rhi::Texture bloom, float bloomStrength,
        rhi::Texture exposure, rhi::Texture target);

private:
    // The component's LUT as a 3D texture, loaded when the name changes. Null without one, or if it can't be used (logged).
    rhi::Texture Lut(const std::string& asset);

    rhi::Pipeline m_pipe;
    rhi::Texture  m_lut;
    std::string   m_lutName;
    int           m_lutSize = 0;
};
