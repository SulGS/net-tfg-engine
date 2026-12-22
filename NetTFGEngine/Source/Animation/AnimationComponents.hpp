#pragma once
// The components of skeletal animation. Client / render side (see Animator.hpp):
//
//   SkeletonComponent   the bones of a model and their current pose, and its morph weights. Put it on the entity whose
//                       MeshComponent draws a skinned glb (usually the same file): the mesh then follows the pose.
//   AnimatorComponent   (Animator.hpp) writes the pose from clips.
//   IKComponent         (IK.hpp) bends it towards targets afterwards.
//
//     Entity e = ...;
//     em.AddComponent<MeshComponent>(e, MeshComponent(new Mesh("soldier.glb")));
//     auto* skel = em.AddComponent<SkeletonComponent>(e, SkeletonComponent("soldier.glb"));
//     em.AddComponent<AnimatorComponent>(e, AnimatorComponent("soldier.controller.json"));
//     // a sword in the right hand:
//     em.GetComponent<Transform>(sword)->setParent(e, skel->Bone(Anim::HumanBone::RightHand));

#include "Animator.hpp"
#include "AnimationLibrary.hpp"
#include "IK.hpp"
#include "ecs/ecs.hpp"
#include <functional>
#include <memory>
#include <string>
#include <vector>

class SkeletonComponent : public IComponent {
public:
    SkeletonComponent() = default;
    // The skeleton (and morph names) of a glb in the bins.
    explicit SkeletonComponent(const std::string& file) { Load(file); }

    bool Load(const std::string& file);
    void SetSkeleton(std::shared_ptr<const Anim::Skeleton> s);   // drops a MapHumanBone copy

    std::shared_ptr<const Anim::Skeleton> skeleton;
    Anim::AnimationSetPtr                 set;          // where it came from (keeps the morph names)

    // The pose: local per bone, as the Animator (or the game's code, without one) leaves it. IK never writes it: it bends
    // a copy, finalPose, each frame from this one (so it doesn't pile up frame after frame).
    std::vector<Anim::BoneTransform> localPose;
    // What is drawn: localPose after IK (local), and its model-space matrices (relative to the entity).
    std::vector<Anim::BoneTransform> finalPose;
    std::vector<glm::mat4>           modelPose;
    // Morph target weights (glTF blend shapes), in the order of MorphNames().
    std::vector<float>               morphWeights;

    bool  Valid() const { return skeleton != nullptr; }
    int   FindBone(const std::string& name) const { return skeleton ? skeleton->FindBone(name) : -1; }
    int   Bone(Anim::HumanBone h) const { return skeleton ? skeleton->Human(h) : -1; }
    const std::vector<std::string>* MorphNames() const { return set ? &set->morphNames : nullptr; }
    int   FindMorph(const std::string& name) const;
    // Humanoid bones the names didn't reveal (Skeleton::DetectHumanoid), set by hand. The skeleton is shared, so this
    // entity gets its own copy (clips of the original still play on it as the same rig). False if there's no such bone.
    bool  MapHumanBone(Anim::HumanBone h, const std::string& boneName);
    void  SetMorphWeight(const std::string& name, float w);

    // Bone matrices: relative to the entity, and in the world given the entity's world matrix.
    glm::mat4 BoneModel(int bone) const { return bone >= 0 && bone < static_cast<int>(modelPose.size()) ? modelPose[bone] : glm::mat4(1.0f); }
    glm::mat4 BoneWorld(int bone, const glm::mat4& entityWorld) const { return entityWorld * BoneModel(bone); }

    // Back to the rest pose (and model matrices).
    void ResetPose();
    // finalPose = localPose and modelPose from it (before IK).
    void UpdateModelPose();

private:
    std::shared_ptr<Anim::Skeleton> m_ownSkeleton;   // MapHumanBone's copy
};

class IKComponent : public IComponent {
public:
    bool enabled = true;
    // Called every frame after the Animator, with the animated pose in the skeleton (localPose / modelPose) and before
    // the solvers run: the place to set targets that depend on this frame's pose (feet on the ground under where the
    // animation puts them, a hand on the nearest wall...). Targets set elsewhere use last frame's pose.
    std::function<void(Entity, SkeletonComponent&, IKComponent&)> beforeSolve;
    std::vector<Anim::TwoBoneIK> twoBone;
    std::vector<Anim::LookAtIK>  lookAt;
    std::vector<Anim::ChainIK>   chains;
    Anim::FullBodyIK             fullBody;

    // Shortcuts that return the goal to fill in.
    Anim::TwoBoneIK& AddLimb(Anim::HumanBone end) { twoBone.emplace_back(); twoBone.back().humanEnd = end; return twoBone.back(); }
    Anim::TwoBoneIK& AddTwoBone(const std::string& endBone) { twoBone.emplace_back(); twoBone.back().end = endBone; return twoBone.back(); }
    Anim::LookAtIK&  AddLookAt() { lookAt.emplace_back(); return lookAt.back(); }
    Anim::ChainIK&   AddChain(const std::string& root, const std::string& tip) { chains.emplace_back(); chains.back().root = root; chains.back().tip = tip; return chains.back(); }
};
