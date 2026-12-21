#pragma once
// Which objects are hidden behind others, so the GBuffer and the shading can skip them. The GPU's hierarchical Z is copied
// to the CPU without waiting for it: it arrives a couple of frames later, and each object's sphere is tested against it as
// seen by the camera of back then. Whatever can't be told (not arrived yet, off that image, too close) is drawn.
// The sphere grows with how much the camera has moved since. Even so, something behind a fast moving occluder can appear a
// couple of frames late. Worth it when objects hide each other a lot (interiors, a street), not from above.

#include "HiZPyramid.hpp"
#include <array>
#include <vector>

class OcclusionCuller
{
public:
    void Release();

    // Before drawing: takes what has arrived.
    void BeginFrame(const FrameContext& ctx);
    // After HiZPyramid::Execute: sends this frame's.
    void Submit(const FrameContext& ctx, rhi::Texture pyramid);

    // Render thread.
    bool Hidden(const glm::vec3& centre, float radius) const;

private:
    static constexpr int kLevel = 4;             // cells of 32 pixels: 60 x 34 at 1080p
    static constexpr int kCell = 2 << kLevel;

    struct View {
        glm::mat4  view{ 1.0f }, projection{ 1.0f };
        glm::vec3  cameraPos{ 0.0f };
        glm::ivec2 size{ 0 }, cells{ 0 };
        float      nearPlane = 0.1f;
        uint64_t   frame = 0;
    };
    struct Pending { rhi::Readback read; View view; };
    std::array<Pending, 3> m_pending;
    std::vector<glm::vec2> m_cells;   // what is tested against, seen from m_view
    View      m_view;
    float     m_margin = 0.0f;
    bool      m_valid = false;
};
