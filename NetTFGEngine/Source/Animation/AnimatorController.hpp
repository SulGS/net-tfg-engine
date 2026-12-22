#pragma once
// ANIMATOR CONTROLLER: the state machines an Animator runs, shared by every entity that uses them (immutable once built).
//
//   PARAMETERS   float, int, bool and trigger (a bool that a transition consumes), set by the game on each Animator.
//   LAYERS       evaluated in order, each on top of the previous: OVERRIDE replaces what is below with its weight (only on
//                the bones it animates, within its mask), ADDITIVE adds its difference from each clip's first frame
//                (breathing, recoil, leaning). A MASK limits a layer to some bones (and their children).
//   STATES       play a MOTION: a clip, or a BLEND TREE mixing clips by parameters: 1D (by thresholds, e.g. idle / walk /
//                run by speed) or 2D (by positions, freeform cartesian, e.g. strafing by velocity x/y). Children of a
//                blend tree play in sync (same normalised time), and may be blend trees themselves.
//   TRANSITIONS  from a state (or from ANY state) to another when all their conditions hold and, with an exit time,
//                once the state has played that far (normalised: 0.9 = 90% of the clip). They cross-fade over a
//                duration (seconds, or normalised to the source state with fixedDuration false).
//
// Built in code (the public members, or the Add* helpers) or loaded from a .controller.json asset (format in
// AnimatorController.cpp), where clips are named "file#clip" (AnimationLibrary.hpp).

#include "AnimationClip.hpp"
#include <memory>
#include <string>
#include <vector>

namespace Anim
{
    enum class ParamType : uint8_t { Float, Int, Bool, Trigger };
    struct Parameter {
        std::string name;
        ParamType   type = ParamType::Float;
        float       defaultValue = 0.0f;
    };

    enum class ConditionMode : uint8_t { If, IfNot, Greater, Less, Equals, NotEqual };
    struct Condition {
        int           parameter = -1;
        ConditionMode mode = ConditionMode::If;
        float         threshold = 0.0f;
    };

    struct Motion {
        enum class Kind : uint8_t { None, Clip, Blend1D, Blend2D } kind = Kind::None;
        ClipPtr     clip;
        std::string clipReference;      // as written in the asset ("file#clip"), for messages
        float       speed = 1.0f;       // this motion's own time scale (a child of a blend tree may play faster)
        int         parameterX = -1, parameterY = -1;
        struct Child {
            std::shared_ptr<Motion> motion;
            float     threshold = 0.0f; // 1D
            glm::vec2 position{ 0.0f }; // 2D
        };
        std::vector<Child> children;

        static Motion FromClip(ClipPtr c, float speed = 1.0f) { Motion m; m.kind = Kind::Clip; m.clip = std::move(c); m.speed = speed; return m; }
        // Seconds one cycle lasts at these child weights (see Animator).
        bool Loops() const;
    };

    struct Transition {
        int   to = -1;                  // state index in the layer
        float duration = 0.25f;
        bool  fixedDuration = true;     // duration in seconds; false: normalised to the source state
        bool  hasExitTime = false;
        float exitTime = 1.0f;          // normalised time of the source state
        float offset = 0.0f;            // normalised time the destination starts at
        bool  canTransitionToSelf = false;   // any-state transitions only
        std::vector<Condition> conditions;
    };

    struct State {
        std::string name;
        Motion      motion;
        float       speed = 1.0f;
        int         speedParameter = -1;    // multiplies speed
        int         timeParameter = -1;     // drives the normalised time instead of the clock (aiming, scrubbing)
        int         loop = -1;              // -1: as the motion's clips say; 0 / 1: force
        float       cycleOffset = 0.0f;     // normalised time it starts at
        std::string tag;
        std::vector<Transition> transitions;
    };

    struct Layer {
        std::string name;
        std::vector<State> states;
        int         defaultState = 0;
        std::vector<Transition> anyState;
        float       weight = 1.0f;
        enum class Blending : uint8_t { Override, Additive } blending = Blending::Override;
        std::vector<std::string> mask;      // bone names; empty = every bone
        bool        maskIncludesChildren = true;
    };

    class AnimatorController {
    public:
        std::string             name;
        std::vector<Parameter>  parameters;
        std::vector<Layer>      layers;

        int FindParameter(const std::string& name) const;
        int FindState(int layer, const std::string& name) const;

        // Builders. Each returns the index of what it added.
        int AddParameter(const std::string& name, ParamType type, float defaultValue = 0.0f);
        int AddLayer(const std::string& name, float weight = 1.0f, Layer::Blending blending = Layer::Blending::Override);
        int AddState(int layer, const std::string& name, Motion motion);
        // Condition on a parameter by name; unknown names are logged and skipped.
        Condition MakeCondition(const std::string& parameter, ConditionMode mode, float threshold = 0.0f) const;

        // A controller that only plays `clip` (looping or not): Animator::PlayClip.
        static std::shared_ptr<AnimatorController> Single(ClipPtr clip, bool loop);

        // Parses a .controller.json; null (logged) on errors.
        static std::shared_ptr<const AnimatorController> FromJson(const uint8_t* data, size_t size, const std::string& name);
        // From the bins (the file listed in the scene's .ntfg), cached while in use.
        static std::shared_ptr<const AnimatorController> Load(const std::string& file);
    };
    using ControllerPtr = std::shared_ptr<const AnimatorController>;
}
