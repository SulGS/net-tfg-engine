#pragma once
// Where skeletons and clips come from. An ANIMATION SET is what one asset file provides:
//   model.glb        its skeleton (every node a bone), its animations as clips, its morph target names
//   sheet.json       an Aseprite sprite sheet (AsepriteSheet.hpp): a clip per tag, and "" with every frame
//   name.anim.json   clips of property curves / sprite frames / events written by hand (format in AnimationLibrary.cpp)
// A clip is named "file#clip" ("hero.glb#Run", "slime.json#jump"); "file" alone is its first clip.
//
// Loaded on demand from the asset bins (the file must be listed in the scene's .ntfg) and shared while anything holds
// them: when the last entity using a set goes, so does its memory (nothing stays resident between scenes). CPU only,
// any thread.

#include "AnimationClip.hpp"
#include "AsepriteSheet.hpp"
#include "Skeleton.hpp"
#include <memory>
#include <string>
#include <vector>

namespace Anim
{
    struct AnimationSet {
        std::string                      source;
        std::shared_ptr<const Skeleton>  skeleton;     // null for sets without one (sprite sheets, .anim.json)
        std::vector<ClipPtr>             clips;
        std::vector<std::string>         morphNames;   // every mesh's morph targets, in glTF mesh order
        std::shared_ptr<const SpriteSheetData> sheet;  // Aseprite sets

        ClipPtr FindClip(const std::string& name) const;
    };
    using AnimationSetPtr = std::shared_ptr<const AnimationSet>;

    namespace Library
    {
        // The set of an asset file (cached while in use). Null, logged, if it doesn't load.
        AnimationSetPtr Set(const std::string& file);
        // "file#clip" or "file". Null, logged, if there is no such clip.
        ClipPtr Clip(const std::string& reference);

        // Parsers, for data that doesn't come from the bins (tests, tools, generated content).
        AnimationSetPtr FromGltf(const uint8_t* data, size_t size, const std::string& name);
        AnimationSetPtr FromAseprite(const uint8_t* data, size_t size, const std::string& name);
        AnimationSetPtr FromAnimJson(const uint8_t* data, size_t size, const std::string& name);
        // Humanoid bones of a glb whose bone names don't say (Skeleton::DetectHumanoid), by bone name. Applies to the
        // skeleton the file loads with from now on, and so to its clips as a retargeting source too.
        void MapHumanBones(const std::string& file, const std::vector<std::pair<HumanBone, std::string>>& bones);
        // Registers a set under a name, as if it had been loaded from a file of that name (held until Forget).
        void Provide(const std::string& file, AnimationSetPtr set);
        void Forget(const std::string& file);
    }
}
