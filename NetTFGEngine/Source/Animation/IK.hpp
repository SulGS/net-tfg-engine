#pragma once
// INVERSE KINEMATICS: bend a pose so that bones reach targets, after the Animator and before drawing.
//
//   TWO-BONE   an arm or a leg (upper, lower, end bone): the end reaches the target exactly when it can, the elbow /
//              knee bending towards a POLE (a point it should point at) or the way the animation already bends it.
//   LOOK-AT    a chain (spine -> neck -> head by default) turns so the head faces a target, each bone taking its share,
//              within a maximum angle.
//   CHAIN      any number of bones (tails, tentacles, cables, a spine) reaching for a target: FABRIK or CCD, with a
//              maximum bend per joint.
//   FULL-BODY  hands, feet, hips and head pulled to targets together: the body (hips, spine, shoulders) moves and leans so
//              the limbs can reach (a hand that grabs something far away drags the torso; planted feet hold the hips
//              down), then each limb is solved exactly. Needs a humanoid skeleton (Skeleton::IsHumanoid).
//
// Targets are in the world (a position, or an entity to follow). Weights blend with the animated pose (0 = off).
// Solvers work in the skeleton's model space on the pose of a SkeletonComponent; AnimationSystem runs them in this order:
// full-body, chains, two-bone, look-at.

#include "Skeleton.hpp"
#include "ecs/ecs.hpp"
#include <string>
#include <vector>

namespace Anim
{
    // A point (and optionally an orientation) in the world, or an entity's.
    struct IKTarget {
        Entity    entity = NULL_ENTITY;     // follow this entity's world transform (its position, and rotation if used)
        glm::vec3 position{ 0.0f };         // world, when no entity
        glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
        glm::vec3 offset{ 0.0f };           // added in the entity's space (or the world's)
    };

    struct TwoBoneIK {
        bool        enabled = true;
        // The bones: `end` alone is enough (its parent is the lower bone, and that one's parent the upper), or a humanoid
        // limb end (HumanBone::LeftHand...).
        std::string upper, lower, end;
        HumanBone   humanEnd = HumanBone::Count;
        IKTarget    target;
        bool        usePole = false;
        IKTarget    pole;
        float       weight = 1.0f;
        float       rotationWeight = 0.0f;  // the end bone takes the target's rotation
        // Soft reach (fraction of the limb's length): near full extension the limb straightens gradually and stops a
        // little short instead of snapping straight (and the elbow / knee popping). 0 = exact.
        float       softness = 0.02f;
        // Without a rotation target the end bone keeps its animated orientation in model space (a foot stays level as
        // the leg bends more or less), instead of turning with the lower bone.
        bool        keepEndRotation = true;
        // Resolved bones (AnimationSystem).
        int a = -1, b = -1, c = -1;
        const Skeleton* resolvedFor = nullptr;
    };

    struct LookAtIK {
        bool        enabled = true;
        // Bones and their share, root first. Empty: the humanoid spine, chest, neck and head.
        std::vector<std::pair<std::string, float>> bones;
        IKTarget    target;
        float       weight = 1.0f;
        float       maxAngle = 75.0f;       // degrees from where the animation looks
        glm::vec3   forward{ 0.0f, 0.0f, 1.0f };   // where the character looks in the rest pose (model space; glTF: +Z)
        std::vector<std::pair<int, float>> resolved;
        const Skeleton* resolvedFor = nullptr;
    };

    struct ChainIK {
        bool        enabled = true;
        // Root to tip; or just `root` and `tip` (the chain is the bones between).
        std::vector<std::string> bones;
        std::string root, tip;
        IKTarget    target;
        enum class Solver : uint8_t { FABRIK, CCD } solver = Solver::FABRIK;
        int         iterations = 12;
        float       tolerance = 0.001f;     // model units
        float       maxBend = 180.0f;       // degrees each joint may turn away from its parent's direction
        float       weight = 1.0f;
        std::vector<int> resolved;
        const Skeleton* resolvedFor = nullptr;
    };

    struct FullBodyEffector {
        IKTarget target;
        float    positionWeight = 0.0f;
        float    rotationWeight = 0.0f;
        float    pull = 1.0f;               // limbs: how much the body follows when the target is out of reach
        bool     useBendGoal = false;       // limbs: elbow / knee towards this point (else as animated)
        IKTarget bendGoal;
    };

    struct FullBodyIK {
        bool  enabled = false;
        float softness = 0.02f;             // of the limbs, see TwoBoneIK::softness
        float weight = 1.0f;
        int   iterations = 10;
        float spineStiffness = 0.5f;        // 0 = the spine bends freely, 1 = it barely bends (the hips move instead)
        FullBodyEffector hips, head, leftHand, rightHand, leftFoot, rightFoot;
    };

    namespace IK
    {
        // The pose being solved: local transforms and their model-space matrices (kept in step by the solvers).
        struct Pose {
            const Skeleton& skeleton;
            std::vector<BoneTransform>& local;
            std::vector<glm::mat4>& model;
            void Update(int fromBone = 0);   // model matrices of `fromBone` and everything after it
            glm::vec3 Position(int b) const { return glm::vec3(model[b][3]); }
            glm::quat Rotation(int b) const;
            // Turns bone b by `q` (model space) about its own origin, and updates the model matrices after it.
            void RotateModel(int b, const glm::quat& q, bool update = true);
            // Sets bone b's model-space rotation.
            void SetModelRotation(int b, const glm::quat& r, bool update = true);
        };

        // softness: see TwoBoneIK::softness.
        void TwoBone(Pose& pose, int a, int b, int c, const glm::vec3& target, const glm::vec3* pole, float weight,
            const glm::quat* endRotation, float rotationWeight, float softness = 0.0f, bool keepEndRotation = true);
        void LookAt(Pose& pose, const std::vector<std::pair<int, float>>& chain, const glm::vec3& target,
            const glm::vec3& restForward, float maxAngleRadians, float weight);
        void Chain(Pose& pose, const std::vector<int>& bones, const glm::vec3& target, ChainIK::Solver solver,
            int iterations, float tolerance, float maxBendRadians, float weight);

        // Full-body: model-space targets per effector (null = not used).
        struct FullBodyGoals {
            const glm::vec3* position[6] = {};   // hips, head, left hand, right hand, left foot, right foot
            const glm::quat* rotation[6] = {};
            const glm::vec3* bendGoal[6] = {};
            float positionWeight[6] = {}, rotationWeight[6] = {}, pull[6] = {};
        };
        void FullBody(Pose& pose, const FullBodyGoals& goals, int iterations, float spineStiffness, float weight, float softness = 0.0f);
    }
}
