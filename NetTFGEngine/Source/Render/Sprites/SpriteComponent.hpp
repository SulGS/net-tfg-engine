#pragma once
// SPRITE: a textured quad, for 2D games (and 2.5D: sprites in a 3D world). The image comes from an Aseprite sheet (a
// frame of it: AsepriteSheet.hpp) or a plain image (one frame). Drawn by RenderSystem over the opaque scene, sorted by
// sortingLayer, then orderInLayer, then farthest first.
//
//   UNLIT (default)  the image's colours as they are (times `color`): pixel art and UI-like 2D. For exact colours in a
//                    2D game set PostProcessComponent::displayReferred (no tonemapping curve).
//   LIT              lit by the scene's lights like any surface (the default PBR shader, shadows received), with an
//                    optional normal map laid out like the sheet: 2.5D. Casts no shadow.
//
// The quad lies in the entity's local XY plane facing +Z, its size the frame's pixels / pixelsPerUnit (or `size`), its
// pivot at the entity's origin. A 2D game uses an orthographic Camera looking down -Z. Animate `frame` with an
// AnimatorComponent whose clips come from the sheet ("hero.json#run").

#include "ecs/ecs.hpp"
#include <glm/glm.hpp>
#include <memory>
#include <string>

namespace Anim { class SpriteSheetData; }

class SpriteComponent : public IComponent {
public:
    SpriteComponent() = default;
    explicit SpriteComponent(const std::string& sheetOrImage) : sheet(sheetOrImage) {}

    bool        enabled = true;
    std::string sheet;                  // Aseprite .json (listed in the scene's .ntfg), or an image (.png...)
    std::string image;                  // the sheet's image, if not the one its meta.image names
    int         frame = 0;              // index into the sheet's frames

    glm::vec4   color{ 1.0f };          // linear multiplier of the image; a = opacity
    glm::vec2   pivot{ -1.0f };         // in the frame, 0..1, y up; negative: the sheet's pivot slice, or the centre
    float       pixelsPerUnit = 100.0f;
    glm::vec2   size{ 0.0f };           // world size of the frame; 0: from its pixels
    bool        flipX = false, flipY = false;

    int         sortingLayer = 0;
    int         orderInLayer = 0;

    enum class Filter : uint8_t { Auto, Nearest, Linear };
    Filter      filter = Filter::Auto;  // Auto: Nearest for Aseprite sheets (pixel art), Linear for plain images
    // Turn to face the camera: entirely, or only about the entity's Y axis (trees, characters standing in 3D).
    enum class Billboard : uint8_t { None, Full, Vertical };
    Billboard   billboard = Billboard::None;

    bool        lit = false;
    std::string normalMap;              // lit: tangent-space normal map with the sheet's layout (green up)
    glm::vec3   emissive{ 0.0f };       // lit: light it gives off (linear, times the image's colour)
    float       roughness = 1.0f, metallic = 0.0f;

    // Runtime (RenderSystem): the sheet as loaded.
    std::shared_ptr<const Anim::SpriteSheetData> loadedSheet;
    std::string loadedKey;
};
