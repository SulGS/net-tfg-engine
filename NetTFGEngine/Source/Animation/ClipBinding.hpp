#pragma once
// How a clip's tracks land on a skeleton. Same rig (the clip's own skeleton, a set exported from the same rig, or a clip
// without a skeleton): track -> bone by name. Another rig (RETARGETING): humanoid bones are matched through the
// humanoid map (Skeleton::Human), the rest by name, and rotations are carried over relative to each skeleton's rest
// pose, so a clip made for one body plays on another with other proportions and bone orientations:
//
//     target local = inverse(Tparent) * Sparent * source local * inverse(Srest) * inverse(Sparent) * Tparent * Trest
//
// (Sparent / Tparent: the parent's rest rotation in model space; Srest / Trest: the bone's rest rotation). Only the hips
// keep their translation, scaled by the ratio of leg lengths; other translations and scales stay at the target's rest.
// Works best when both rest poses are alike (both T-pose or both A-pose) and both face the same way.
//
// Bindings are built once per (clip, skeleton) and cached. Render thread (or any one thread at a time).

#include "AnimationClip.hpp"
#include <memory>
#include <string>
#include <vector>

namespace Anim
{
    struct ClipBinding {
        struct Bone {
            int  track = -1;
            int  bone = -1;
            bool retarget = false;
            glm::quat pre{ 1, 0, 0, 0 }, post{ 1, 0, 0, 0 };   // retarget: target local = pre * source local * post
            bool rootTranslation = false;                       // retarget: hips translation
            glm::mat4 sourceParentRest{ 1.0f };                 // hips: model-space rest of the parent, source / target
            glm::mat4 targetParentRestInverse{ 1.0f };
            glm::vec3 sourceRestModel{ 0.0f }, targetRestModel{ 0.0f };
            float     scale = 1.0f;
        };
        std::vector<Bone> bones;
        std::vector<int>  morphTarget;   // the clip's morph index -> the target's (-1: none)
        bool retargeted = false;
    };

    // Cached while the clip and the skeleton live. `targetMorphs`: the morph names of the model being animated (may be
    // null; must live as long as `target`, e.g. the same AnimationSet's).
    const ClipBinding& Bind(const ClipPtr& clip, const std::shared_ptr<const Skeleton>& target,
        const std::vector<std::string>* targetMorphs);
    // Drops cached bindings of clips or skeletons nobody holds any more (call now and then).
    void TrimBindings();

    // Writes the clip's values at `time` into `pose` (bones it animates; the rest are left as they are) and its morph
    // weights into `morphs` (if given, sized to the target's morph count). `animated` (if given, per bone) is set for every
    // bone the clip wrote.
    void SampleBones(const AnimationClip& clip, const ClipBinding& binding, float time, std::vector<BoneTransform>& pose,
        std::vector<float>* morphs, std::vector<uint8_t>* animated);
}
