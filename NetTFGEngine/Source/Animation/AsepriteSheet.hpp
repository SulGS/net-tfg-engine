#pragma once
// ASEPRITE SPRITE SHEETS: the JSON Aseprite writes next to the image (File > Export Sprite Sheet, "JSON Data", either
// "Hash" or "Array"): where each frame is in the image, how long it lasts, and the TAGS, which become animation clips
// (Animator) named like the tag, playing its frames in its direction (forward, reverse, ping-pong) and repeat count.
// Trimmed frames ("Trim Cels") keep their place in the untrimmed frame. A slice with a pivot sets the sprites' pivot.
//
// The image is the asset named in meta.image (its file name: assets are looked up by name), or given separately.

#include "AnimationClip.hpp"
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

namespace Anim
{
    struct SpriteFrame {
        glm::ivec4 rect{ 0 };          // x, y, w, h in the image, pixels, y down (as Aseprite writes it)
        glm::ivec2 sourceSize{ 0 };    // the untrimmed frame
        glm::ivec2 offset{ 0 };        // where `rect` sits in it, from its top-left
        float      duration = 0.1f;    // seconds
        std::string name;
    };

    struct SpriteTag {
        std::string name;
        int from = 0, to = 0;          // frames, inclusive
        enum class Direction { Forward, Reverse, PingPong, PingPongReverse } direction = Direction::Forward;
        int repeat = 0;                // 0 = forever
    };

    class SpriteSheetData {
    public:
        std::string              image;          // meta.image, without folders
        glm::ivec2               imageSize{ 0 };
        std::vector<SpriteFrame> frames;
        std::vector<SpriteTag>   tags;
        bool                     hasPivot = false;
        glm::vec2                pivot{ 0.5f };  // from a slice's pivot, 0..1 of the frame, y up

        int FindFrame(const std::string& name) const;
        // The clips: one per tag, and "" with every frame in order.
        std::vector<ClipPtr> MakeClips() const;

        // False (with err) if it isn't an Aseprite sheet.
        static std::shared_ptr<SpriteSheetData> Parse(const uint8_t* data, size_t size, std::string& err);
        // A sheet that is just an image of `columns` x `rows` equal cells (frame i = row-major), all `frameSeconds` long.
        static std::shared_ptr<SpriteSheetData> Grid(const std::string& image, glm::ivec2 imageSize, int columns, int rows, float frameSeconds);
    };
}
