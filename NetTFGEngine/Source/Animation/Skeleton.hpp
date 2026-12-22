#pragma once
// SKELETON: the bones of a model (name, parent, rest pose), shared by every entity that uses the model. A pose is a
// local transform per bone, in this order (parents before children). Comes from a glTF (AnimationSet.hpp), where every
// node of the scene is a bone: joints of the skins and the nodes that only group or carry meshes alike.
//
// HUMANOID. The bones a biped has (Hips, Spine, Head, the arms and legs...) are found by name when the skeleton loads
// (Mixamo, Blender/Rigify, Unreal/Unity-style names), or set by hand (SetHumanBone). Retargeting (clips of one humanoid
// on another) and the full-body IK work through them.

#include "AnimMath.hpp"
#include <array>
#include <string>
#include <unordered_map>
#include <vector>

namespace Anim
{
    enum class HumanBone : int {
        Hips, Spine, Chest, UpperChest, Neck, Head,
        LeftShoulder, LeftUpperArm, LeftLowerArm, LeftHand,
        RightShoulder, RightUpperArm, RightLowerArm, RightHand,
        LeftUpperLeg, LeftLowerLeg, LeftFoot, LeftToes,
        RightUpperLeg, RightLowerLeg, RightFoot, RightToes,
        Count
    };
    inline constexpr int kHumanBoneCount = static_cast<int>(HumanBone::Count);
    const char* HumanBoneName(HumanBone b);
    // From a HumanBoneName ("LeftHand"...), case-insensitive; Count if none.
    HumanBone HumanBoneFromName(const std::string& name);

    class Skeleton {
    public:
        struct Bone {
            std::string   name;
            int           parent = -1;
            BoneTransform rest;           // local
        };

        std::vector<Bone> bones;          // parents before children

        int  BoneCount() const { return static_cast<int>(bones.size()); }
        // -1 if there is none. Exact name first, then ignoring case and the usual prefixes ("mixamorig:", "Armature_"...).
        int  FindBone(const std::string& name) const;

        int  Human(HumanBone b) const { return m_human[static_cast<int>(b)]; }
        void SetHumanBone(HumanBone b, int bone) { m_human[static_cast<int>(b)] = bone; }
        // Hips, the spine, the head and both arms and legs: enough to retarget and for the full-body IK.
        bool IsHumanoid() const;
        // Fills the human bones it can from the bone names (doesn't overwrite ones already set).
        void DetectHumanoid();

        // Rest pose: local transforms, and model-space matrices (parent * local down the hierarchy).
        std::vector<BoneTransform> RestPose() const;
        std::vector<glm::mat4> RestModel() const;
        // Model-space matrices of any local pose.
        void ModelMatrices(const std::vector<BoneTransform>& local, std::vector<glm::mat4>& model) const;

        // Call after filling `bones` (name lookup, humanoid detection).
        void Finalize();

    private:
        std::unordered_map<std::string, int> m_byName;
        std::unordered_map<std::string, int> m_byLooseName;
        std::array<int, kHumanBoneCount> m_human{};
    };

    // Lowercase name without separators and the common rig prefixes, for matching bones across files.
    std::string LooseBoneName(const std::string& name);
}
