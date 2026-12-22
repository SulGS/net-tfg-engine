#pragma once
// ANIMATOR: plays an AnimatorController (AnimatorController.hpp) on one entity. The same component animates
//   - a 3D model: the bones and morph weights of the entity's SkeletonComponent (AnimationComponents.hpp);
//   - a 2D sprite: the frame of its SpriteComponent (clips from an Aseprite sheet);
//   - any entity: properties through float curves ("position.x", "color.a"... see AnimationSystem.hpp).
// Cosmetic, render side only: it runs in the renderer's world (AnimationSystem) and never enters the game state, so
// rollback doesn't replay it. Drive it from the game state each frame (SetFloat("speed", ...), SetTrigger("jump")...).
//
//     auto* anim = em.AddComponent<AnimatorComponent>(e, AnimatorComponent("hero.controller.json"));
//     anim->SetFloat("speed", velocity);
//     anim->onEvent = [](Entity e, const Anim::AnimationEvent& ev) { if (ev.name == "step") PlayStep(e); };
//
// Without a controller, PlayClip plays one clip (cross-fading from whatever played before).

#include "AnimatorController.hpp"
#include "ecs/ecs.hpp"
#include <functional>
#include <string>
#include <vector>

namespace Anim
{
    // What one evaluation produced, for AnimationSystem to apply.
    struct AnimatorOutput {
        std::vector<BoneTransform> pose;          // local, the skeleton's bones (input: the pose to start from)
        std::vector<uint8_t>       animated;      // bones some layer wrote
        std::vector<float>         morphs;        // morph weights (input: the current ones)
        std::vector<uint8_t>       morphAnimated;
        std::vector<std::pair<std::string, float>> curves;   // property values
        int                        frame = -1;    // sprite frame, -1 if no clip has frames
        bool                       hasRootMotion = false;
        glm::vec3                  rootDeltaPosition{ 0.0f };   // skeleton model space, this frame
        float                      rootDeltaYaw = 0.0f;         // radians about the model's up (+Y)
    };
}

class AnimatorComponent : public IComponent {
public:
    AnimatorComponent() = default;
    // Loads the controller from the bins (AnimatorController::Load).
    explicit AnimatorComponent(const std::string& controllerFile);
    explicit AnimatorComponent(Anim::ControllerPtr c) { SetController(std::move(c)); }

    bool  enabled = true;
    float speed = 1.0f;                   // multiplies every state's speed
    // The root bone's horizontal motion and turning move the entity's Transform instead of the model drifting away
    // from it (walk cycles that don't slide). The pose keeps the root's height. The delta is in rootMotion* either way.
    bool  applyRootMotion = false;
    // Also the root's turning about the up axis (a clip that turns a corner). Off: the root keeps its turns in the pose
    // (hip sway stays) and only its travel moves the entity.
    bool  rootMotionTurns = false;
    std::string rootMotionBone;           // default: the humanoid hips

    void SetController(Anim::ControllerPtr c);
    const Anim::ControllerPtr& Controller() const { return m_controller; }

    // Parameters (unknown names are ignored, with a warning once).
    void  SetFloat(const std::string& name, float v);
    void  SetInt(const std::string& name, int v);
    void  SetBool(const std::string& name, bool v);
    void  SetTrigger(const std::string& name);
    void  ResetTrigger(const std::string& name);
    float GetFloat(const std::string& name) const;
    int   GetInt(const std::string& name) const;
    bool  GetBool(const std::string& name) const;

    // Jump straight to a state, or cross-fade to it over `seconds` (layer 0 by default).
    void Play(const std::string& state, int layer = 0, float normalizedTime = 0.0f);
    void CrossFade(const std::string& state, float seconds, int layer = 0, float normalizedTime = 0.0f);
    // One clip, no controller needed (replaces the controller with a one-state one).
    void PlayClip(Anim::ClipPtr clip, float fadeSeconds = 0.2f, bool loop = true);
    void PlayClip(const std::string& reference, float fadeSeconds = 0.2f, bool loop = true);

    bool  IsInState(const std::string& state, int layer = 0) const;
    bool  IsInTransition(int layer = 0) const;
    std::string CurrentState(int layer = 0) const;
    float NormalizedTime(int layer = 0) const;       // of the current state; 1 = one cycle
    void  SetLayerWeight(int layer, float weight);
    float LayerWeight(int layer) const;

    // Events fired during the last update, and a callback for each as it fires.
    std::vector<Anim::AnimationEvent> events;
    std::function<void(Entity, const Anim::AnimationEvent&)> onEvent;
    // Curves on properties the engine doesn't know (AnimationSystem.hpp lists the ones it does).
    std::function<void(Entity, const std::string& property, float value)> onProperty;

    // Root motion of the last update (skeleton model space).
    glm::vec3 rootMotionPosition{ 0.0f };
    float     rootMotionYaw = 0.0f;

    // ---- Runtime (AnimationSystem) ----
    struct Playing {
        int   state = -1;
        float time = 0.0f;        // normalised: 1 = one cycle of the state's motion
        float prevTime = 0.0f;
        float weight = 1.0f;
        float share = 0.0f;       // weight when the current transition began (fading states)
    };
    struct LayerRuntime {
        bool  started = false;
        Playing current;
        std::vector<Playing> fading;
        bool  inTransition = false;
        float fadeDuration = 0.0f, fadeElapsed = 0.0f;
        float weight = 1.0f;
    };
    // Advances by dt and writes the result. `skeleton` / `morphNames` may be null (sprites, plain entities).
    void Evaluate(float dt, const std::shared_ptr<const Anim::Skeleton>& skeleton, const std::vector<std::string>* morphNames,
        Anim::AnimatorOutput& out, Entity self);

private:
    Anim::ControllerPtr       m_controller;
    std::vector<float>        m_params;
    std::vector<LayerRuntime> m_layers;
    // Per-layer bone masks for the skeleton they were built for.
    const Anim::Skeleton*     m_maskSkeleton = nullptr;
    std::vector<std::vector<float>> m_masks;
    // Requests from Play/CrossFade, applied at the next Evaluate.
    struct Request { int layer; int state; float seconds; float time; };
    std::vector<Request>      m_requests;
    bool                      m_warned = false;
    // Per skeleton: rest pose (local and model space) and the root motion bone.
    std::vector<Anim::BoneTransform> m_rest;
    std::vector<glm::mat4>    m_restModel;
    int                       m_rootBone = -1;
    // Scratch: property curves of the layer being evaluated (sum of weight * value, sum of weights).
    std::vector<std::pair<std::string, glm::vec2>> m_curveAcc;
    // PlayClip's fade: from the last pose before it.
    std::vector<Anim::BoneTransform> m_lastPose, m_poseFadeFrom;
    float                     m_pendingPoseFade = 0.0f, m_poseFadeDuration = 0.0f, m_poseFadeElapsed = 0.0f;

    int  Param(const std::string& name) const;
    void Reset();
    void StartTransition(LayerRuntime& lr, int layer, int to, float seconds, float offset);
};
