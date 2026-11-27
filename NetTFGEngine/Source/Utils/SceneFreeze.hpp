#pragma once

#include <atomic>

// Capture aid (F9 with GameClient --debug, see Utils/DebugKeys.hpp): everything that moves or animates stands still,
// so the very same frame can be captured under every graphics preset (F1..F5). Two halves:
//  - IECSGameRenderer::Render stops applying new game states while frozen: ships, bullets, tiles and walls stay as
//    they were, whatever the simulation does meanwhile.
//  - Render-side clocks advance with AnimDt(), 0 while frozen: particles (ParticleSystem, still drawn), camera shake,
//    explosion lights, and the game's shader uTime, wall/shield/bolt easing and tile fall. The easings snap to their
//    end value instead of stopping half way (SnapEasing()).
namespace SceneFreeze {
    inline std::atomic<bool> g_active{ false };    // currently frozen

    inline bool Active() { return g_active.load(std::memory_order_relaxed); }
    inline void Toggle() { g_active = !g_active.load(); }
    inline void Set(bool active) { g_active = active; }

    // The frame's dt for a render-side animation clock: 0 while frozen.
    inline float AnimDt(float dt) { return Active() ? 0.0f : dt; }
    // For a fade/ease: while frozen it lands on its target this frame, so the still frame shows the settled look.
    inline bool SnapEasing() { return Active(); }
}
