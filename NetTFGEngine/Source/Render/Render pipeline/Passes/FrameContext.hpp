#pragma once
// What a pass needs to know about the frame being rendered: the camera now and one frame ago, the resolution and the
// textures the earlier passes left. RenderSystem::Update fills it once, adding textures as they get written.

#include <cstdint>
#include <glm/glm.hpp>
#include "Render/RenderIncludes.hpp"

struct FrameContext
{
    uint64_t   frame = 0;            // counts every rendered frame
    float      deltaTime = 0.0f;     // real seconds since the last one
    glm::ivec2 size{ 1 };            // render resolution: the scene, its depth, normals and velocity
    glm::ivec2 outputSize{ 1 };      // the window's framebuffer

    // `projection` is what the frame is drawn with: with temporal effects on it carries this frame's sub-pixel jitter,
    // so a depth read back from the frame must be unprojected with it. `viewProjectionNoJitter` is for anything that
    // compares two frames or must not shimmer: velocities, shadow cascades, culling volumes.
    glm::mat4  view{ 1.0f };
    glm::mat4  projection{ 1.0f };
    glm::mat4  projectionNoJitter{ 1.0f };
    glm::mat4  viewProjectionNoJitter{ 1.0f };
    glm::mat4  prevViewProjectionNoJitter{ 1.0f };
    glm::vec2  jitter{ 0.0f };       // pixels, -0.5..0.5 each way; 0 without temporal anti-aliasing
    glm::vec3  cameraPos{ 0.0f };
    float      nearPlane = 0.1f, farPlane = 100.0f;

    // The previous frame was the same view of the same scene at the same size: what it left can be reused. False on
    // the first frame, after a resize and after Camera::cut().
    bool       historyValid = false;

    // Passes that can may run on the compute queue (rhi::ComputePassDesc::async): the setting, where the GPU has one.
    bool       asyncCompute = false;

    rhi::Buffer  quad;               // full-screen triangle (PassUtils)
    rhi::Texture white;              // 1x1

    // HDR scene, finished as far as the frame has got. At the render resolution while the scene is drawn;
    // RenderSystem::HandOverScene may replace it with a larger one. What comes after works at the size this texture has
    // (PassUtils::SizeOf), and looks depth and velocity up by position on the screen, not by pixel.
    rhi::Texture color;
    rhi::Texture depth;              // GBuffer depth; null when the GBuffer didn't run
    rhi::Texture normal;             // GBuffer: view-space normal, roughness
    rhi::Texture velocity;           // VelocityPass: screen motion since the last frame, UV units; null when not needed
};
