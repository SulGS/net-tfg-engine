#pragma once

#include <atomic>

#include "Utils/Input.hpp"

// GameClient --debug: turns on the debug keys. Without the flag none of them does anything, so a normal player can't
// hit them by accident.
//
// Plain F keys (handled by IECSGameRenderer::Render):
//   F1..F5  quality preset Very low..Ultra, live and not saved (render reinit + mesh textures reloaded)
//   F6      one capture per upscaler (Nearest, Bilinear, FSR 1.0, NIS) of the same frozen frame, as
//           Render/<timestamp>_<upscaler>.png; only when the render resolution isn't native
//   F7      one capture per quality preset (VeryLow..Ultra) of the same frozen frame, each once its reflection probes
//           are recaptured, as Render/<timestamp>_<preset>.png; all graphics settings restored afterwards
//   F8      the same per anti-aliasing technique (off, FXAA, TAA, MSAA 2x/4x/8x), as Render/<timestamp>_aa_<technique>.png
//   F9      freeze / unfreeze the scene (Utils/SceneFreeze.hpp)
//   F11     final frame only, without HUD/UI, to Render/<timestamp>.png
//   F12     every render pass + all render targets to Render/<timestamp>/
//
// Combinations (Tapped(key, Mod::X)), free for game-side debug tools. Taken so far (Last Chance, CameraFollowSystem):
//   Ctrl+F1 top-down view of the whole arena (toggle)
//   Ctrl+F2 close-up of the followed ship (toggle)
// A plain F key only fires with no Ctrl/Alt held, so a combination never also triggers the plain key.
// Avoid Alt+F4: Windows closes the window before the game sees it.
namespace DebugKeys {
    inline std::atomic<bool> g_enabled{ false };

    inline void Enable() { g_enabled = true; }
    inline bool Enabled() { return g_enabled.load(std::memory_order_relaxed); }

    enum class Mod { None, Ctrl, Alt, Shift };

    inline bool CtrlDown() { return Input::KeyPressed(GLFW_KEY_LEFT_CONTROL) || Input::KeyPressed(GLFW_KEY_RIGHT_CONTROL); }
    inline bool AltDown() { return Input::KeyPressed(GLFW_KEY_LEFT_ALT) || Input::KeyPressed(GLFW_KEY_RIGHT_ALT); }
    inline bool ShiftDown() { return Input::KeyPressed(GLFW_KEY_LEFT_SHIFT) || Input::KeyPressed(GLFW_KEY_RIGHT_SHIFT); }

    // `key` tapped this frame with exactly the modifier `mod` (Ctrl and Alt are exclusive: Ctrl+Alt+F1 is neither
    // Ctrl+F1 nor Alt+F1). Shift is only checked for Mod::Shift. Always false without --debug.
    inline bool Tapped(int key, Mod mod = Mod::None) {
        if (!Enabled() || !Input::KeyTapped(key)) return false;
        const bool ctrl = CtrlDown();
        const bool alt = AltDown();
        switch (mod) {
        case Mod::None:  return !ctrl && !alt;
        case Mod::Ctrl:  return ctrl && !alt;
        case Mod::Alt:   return alt && !ctrl;
        case Mod::Shift: return ShiftDown() && !ctrl && !alt;
        }
        return false;
    }
}
