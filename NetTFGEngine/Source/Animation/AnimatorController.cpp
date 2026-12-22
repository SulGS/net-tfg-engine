#include "AnimatorController.hpp"
#include "AnimationLibrary.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <mutex>
#include <unordered_map>

// .controller.json:
// {
//   "parameters": [ { "name": "speed", "type": "float", "default": 0 },        types: float, int, bool, trigger
//                   { "name": "jump",  "type": "trigger" } ],
//   "layers": [ {
//     "name": "Base", "weight": 1, "blending": "override" | "additive",
//     "mask": [ "Spine" ], "maskIncludesChildren": true,
//     "defaultState": "Locomotion",
//     "states": [
//       { "name": "Locomotion", "speed": 1, "speedParameter": "animSpeed", "timeParameter": "", "loop": true,
//         "cycleOffset": 0, "tag": "",
//         "motion": { "blend1D": { "parameter": "speed", "children": [
//                        { "clip": "fox.glb#Survey", "threshold": 0 },
//                        { "clip": "fox.glb#Walk",   "threshold": 1 },
//                        { "motion": { ... nested ... }, "threshold": 3 } ] } },
//         "transitions": [ { "to": "Jump", "duration": 0.1, "fixedDuration": true, "hasExitTime": false,
//                            "exitTime": 0.9, "offset": 0,
//                            "conditions": [ { "parameter": "jump", "mode": "if" } ] } ] },
//       { "name": "Jump", "motion": "hero.glb#Jump",                             a motion can be just the clip
//         "transitions": [ { "to": "Locomotion", "hasExitTime": true, "exitTime": 0.9, "duration": 0.2 } ] } ],
//     "anyState": [ { "to": "Die", "conditions": [ { "parameter": "dead", "mode": "if" } ] } ]
//   } ]
// }
// Motions: "file#clip" | { "clip": "file#clip", "speed": 1 } | { "blend1D": { "parameter", "children": [...] } }
//        | { "blend2D": { "parameterX", "parameterY", "children": [ { "clip" | "motion", "position": [x, y] } ] } }
// Condition modes: if, ifNot (bools and triggers), greater, less, equals, notEqual (floats and ints).

namespace Anim
{
using json = nlohmann::json;

bool Motion::Loops() const
{
    if (kind == Kind::Clip) return clip && clip->loop;
    for (const Child& c : children) if (c.motion && c.motion->Loops()) return true;
    return false;
}

int AnimatorController::FindParameter(const std::string& n) const
{
    for (size_t i = 0; i < parameters.size(); ++i) if (parameters[i].name == n) return static_cast<int>(i);
    return -1;
}

int AnimatorController::FindState(int layer, const std::string& n) const
{
    if (layer < 0 || layer >= static_cast<int>(layers.size())) return -1;
    const auto& states = layers[layer].states;
    for (size_t i = 0; i < states.size(); ++i) if (states[i].name == n) return static_cast<int>(i);
    return -1;
}

int AnimatorController::AddParameter(const std::string& n, ParamType type, float defaultValue)
{
    const int existing = FindParameter(n);
    if (existing >= 0) return existing;
    parameters.push_back({ n, type, defaultValue });
    return static_cast<int>(parameters.size()) - 1;
}

int AnimatorController::AddLayer(const std::string& n, float weight, Layer::Blending blending)
{
    Layer l;
    l.name = n;
    l.weight = weight;
    l.blending = blending;
    layers.push_back(std::move(l));
    return static_cast<int>(layers.size()) - 1;
}

int AnimatorController::AddState(int layer, const std::string& n, Motion motion)
{
    if (layer < 0 || layer >= static_cast<int>(layers.size())) return -1;
    State s;
    s.name = n;
    s.motion = std::move(motion);
    layers[layer].states.push_back(std::move(s));
    return static_cast<int>(layers[layer].states.size()) - 1;
}

Condition AnimatorController::MakeCondition(const std::string& parameter, ConditionMode mode, float threshold) const
{
    Condition c;
    c.parameter = FindParameter(parameter);
    c.mode = mode;
    c.threshold = threshold;
    if (c.parameter < 0) Debug::Warning("Animator") << name << ": no parameter '" << parameter << "'\n";
    return c;
}

std::shared_ptr<AnimatorController> AnimatorController::Single(ClipPtr clip, bool loop)
{
    auto c = std::make_shared<AnimatorController>();
    c->name = clip ? clip->name : "";
    c->AddLayer("Base");
    c->AddState(0, clip ? clip->name : "clip", Motion::FromClip(std::move(clip)));
    c->layers[0].states[0].loop = loop ? 1 : 0;
    return c;
}

namespace
{
    struct Parser {
        std::string file;
        AnimatorController* c = nullptr;
        bool ok = true;

        void Fail(const std::string& what) { Debug::Error("Animator") << file << ": " << what << "\n"; ok = false; }

        int Param(const json& j, const char* key)
        {
            if (!j.contains(key) || !j[key].is_string() || j[key].get<std::string>().empty()) return -1;
            const std::string n = j[key].get<std::string>();
            const int p = c->FindParameter(n);
            if (p < 0) Fail(std::string("unknown parameter '") + n + "'");
            return p;
        }

        std::shared_ptr<Motion> ParseMotion(const json& j)
        {
            auto m = std::make_shared<Motion>();
            if (j.is_string()) {
                m->kind = Motion::Kind::Clip;
                m->clipReference = j.get<std::string>();
                m->clip = Library::Clip(m->clipReference);
                if (!m->clip) Fail("clip '" + m->clipReference + "' not found");
                return m;
            }
            if (!j.is_object()) { Fail("a motion must be a clip name or an object"); return m; }
            m->speed = j.value("speed", 1.0f);
            if (j.contains("clip")) {
                m->kind = Motion::Kind::Clip;
                m->clipReference = j["clip"].get<std::string>();
                m->clip = Library::Clip(m->clipReference);
                if (!m->clip) Fail("clip '" + m->clipReference + "' not found");
                return m;
            }
            const bool is1D = j.contains("blend1D"), is2D = j.contains("blend2D");
            if (!is1D && !is2D) { Fail("motion without clip, blend1D or blend2D"); return m; }
            const json& b = is1D ? j["blend1D"] : j["blend2D"];
            m->kind = is1D ? Motion::Kind::Blend1D : Motion::Kind::Blend2D;
            m->parameterX = Param(b, is1D ? "parameter" : "parameterX");
            if (!is1D) m->parameterY = Param(b, "parameterY");
            if (b.contains("children"))
                for (const json& cj : b["children"]) {
                    Motion::Child child;
                    if (cj.contains("motion")) child.motion = ParseMotion(cj["motion"]);
                    else if (cj.contains("clip")) child.motion = ParseMotion(json{ { "clip", cj["clip"] }, { "speed", cj.value("speed", 1.0f) } });
                    else { Fail("blend tree child without clip or motion"); continue; }
                    child.threshold = cj.value("threshold", 0.0f);
                    if (cj.contains("position") && cj["position"].is_array() && cj["position"].size() >= 2)
                        child.position = { cj["position"][0].get<float>(), cj["position"][1].get<float>() };
                    m->children.push_back(child);
                }
            if (is1D)
                std::stable_sort(m->children.begin(), m->children.end(), [](const Motion::Child& a, const Motion::Child& b) { return a.threshold < b.threshold; });
            if (m->children.empty()) Fail("blend tree without children");
            return m;
        }

        Transition ParseTransition(const json& t, int layer)
        {
            Transition tr;
            const std::string to = t.value("to", "");
            tr.to = c->FindState(layer, to);
            if (tr.to < 0) Fail("transition to unknown state '" + to + "'");
            tr.duration = t.value("duration", 0.25f);
            tr.fixedDuration = t.value("fixedDuration", true);
            tr.hasExitTime = t.value("hasExitTime", false);
            tr.exitTime = t.value("exitTime", 1.0f);
            tr.offset = t.value("offset", 0.0f);
            tr.canTransitionToSelf = t.value("canTransitionToSelf", false);
            if (t.contains("conditions"))
                for (const json& cj : t["conditions"]) {
                    Condition cond;
                    cond.parameter = Param(cj, "parameter");
                    std::string mode = cj.value("mode", "if");
                    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    cond.mode = mode == "ifnot" ? ConditionMode::IfNot : mode == "greater" ? ConditionMode::Greater
                              : mode == "less" ? ConditionMode::Less : mode == "equals" ? ConditionMode::Equals
                              : mode == "notequal" ? ConditionMode::NotEqual : ConditionMode::If;
                    cond.threshold = cj.value("threshold", 0.0f);
                    if (cond.parameter >= 0) tr.conditions.push_back(cond);
                }
            if (!tr.hasExitTime && tr.conditions.empty()) Fail("transition to '" + to + "' has neither conditions nor exit time");
            return tr;
        }
    };
}

std::shared_ptr<const AnimatorController> AnimatorController::FromJson(const uint8_t* data, size_t size, const std::string& name)
{
    json j = json::parse(data, data + size, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        Debug::Error("Animator") << name << ": not valid JSON\n";
        return nullptr;
    }
    auto c = std::make_shared<AnimatorController>();
    c->name = name;
    Parser p{ name, c.get() };

    if (j.contains("parameters"))
        for (const json& pj : j["parameters"]) {
            const std::string type = pj.value("type", "float");
            const ParamType t = type == "int" ? ParamType::Int : type == "bool" ? ParamType::Bool
                              : type == "trigger" ? ParamType::Trigger : ParamType::Float;
            float def = 0.0f;
            if (pj.contains("default")) def = pj["default"].is_boolean() ? (pj["default"].get<bool>() ? 1.0f : 0.0f) : pj["default"].get<float>();
            c->AddParameter(pj.value("name", ""), t, def);
        }

    if (!j.contains("layers") || !j["layers"].is_array() || j["layers"].empty()) p.Fail("no layers");
    else
        for (const json& lj : j["layers"]) {
            const int li = c->AddLayer(lj.value("name", "Layer"), lj.value("weight", 1.0f),
                lj.value("blending", "override") == "additive" ? Layer::Blending::Additive : Layer::Blending::Override);
            Layer& layer = c->layers[li];
            if (lj.contains("mask")) for (const json& b : lj["mask"]) layer.mask.push_back(b.get<std::string>());
            layer.maskIncludesChildren = lj.value("maskIncludesChildren", true);
            // States first (transitions name them), then their transitions.
            if (lj.contains("states"))
                for (const json& sj : lj["states"]) {
                    State s;
                    s.name = sj.value("name", "");
                    if (sj.contains("motion")) s.motion = *p.ParseMotion(sj["motion"]);
                    s.speed = sj.value("speed", 1.0f);
                    s.speedParameter = p.Param(sj, "speedParameter");
                    s.timeParameter = p.Param(sj, "timeParameter");
                    if (sj.contains("loop")) s.loop = sj["loop"].get<bool>() ? 1 : 0;
                    s.cycleOffset = sj.value("cycleOffset", 0.0f);
                    s.tag = sj.value("tag", "");
                    layer.states.push_back(std::move(s));
                }
            if (lj.contains("states"))
                for (size_t si = 0; si < lj["states"].size(); ++si) {
                    const json& sj = lj["states"][si];
                    if (sj.contains("transitions"))
                        for (const json& tj : sj["transitions"]) layer.states[si].transitions.push_back(p.ParseTransition(tj, li));
                }
            if (lj.contains("anyState"))
                for (const json& tj : lj["anyState"]) layer.anyState.push_back(p.ParseTransition(tj, li));
            const std::string def = lj.value("defaultState", "");
            layer.defaultState = def.empty() ? 0 : c->FindState(li, def);
            if (layer.defaultState < 0) { p.Fail("unknown default state '" + def + "'"); layer.defaultState = 0; }
            if (layer.states.empty()) p.Fail("layer '" + layer.name + "' has no states");
        }

    if (!p.ok) return nullptr;
    return c;
}

std::shared_ptr<const AnimatorController> AnimatorController::Load(const std::string& file)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, std::weak_ptr<const AnimatorController>> cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto it = cache.find(file); it != cache.end())
            if (auto c = it->second.lock()) return c;
    }
    auto blob = AssetManager::instance().loadAsset<BlobData>(file);
    if (!blob || !blob->bytes || blob->bytes->empty()) {
        Debug::Error("Animator") << "'" << file << "' not found; is it listed in the scene's .ntfg?\n";
        if (blob) AssetManager::instance().unloadAsset<BlobData>(file);
        return nullptr;
    }
    const auto bytes = blob->bytes;
    AssetManager::instance().unloadAsset<BlobData>(file);
    auto c = FromJson(bytes->data(), bytes->size(), file);
    if (!c) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    cache[file] = c;
    return c;
}
}
