#include "Animator.hpp"
#include "AnimationLibrary.hpp"
#include "ClipBinding.hpp"
#include "Utils/Debug/Debug.hpp"
#include <algorithm>
#include <cmath>

using namespace Anim;

namespace
{
    struct Leaf {
        ClipPtr clip;
        float   prevTime = 0.0f;   // clip seconds
        float   time = 0.0f;
        float   weight = 0.0f;
        bool    wrapped = false;   // looped back to the start between prevTime and time
    };

    float Phase(float nt, bool loop) { return loop ? nt - std::floor(nt) : std::clamp(nt, 0.0f, 1.0f); }

    float ParamValue(const std::vector<float>& params, int p) { return p >= 0 && p < static_cast<int>(params.size()) ? params[p] : 0.0f; }

    void ChildWeights(const Motion& m, const std::vector<float>& params, std::vector<float>& w)
    {
        const size_t n = m.children.size();
        w.assign(n, 0.0f);
        if (n == 0) return;
        if (n == 1) { w[0] = 1.0f; return; }
        if (m.kind == Motion::Kind::Blend1D) {
            const float x = ParamValue(params, m.parameterX);
            if (x <= m.children.front().threshold) { w.front() = 1.0f; return; }
            if (x >= m.children.back().threshold) { w.back() = 1.0f; return; }
            for (size_t i = 0; i + 1 < n; ++i) {
                const float a = m.children[i].threshold, b = m.children[i + 1].threshold;
                if (x >= a && x <= b) {
                    const float f = b > a ? (x - a) / (b - a) : 0.0f;
                    w[i] = 1.0f - f;
                    w[i + 1] = f;
                    return;
                }
            }
            return;
        }
        // 2D, freeform cartesian: gradient band interpolation (Johansen).
        const glm::vec2 p(ParamValue(params, m.parameterX), ParamValue(params, m.parameterY));
        float sum = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            const glm::vec2 pi = m.children[i].position;
            float wi = 1.0f;
            for (size_t j = 0; j < n; ++j) {
                if (j == i) continue;
                const glm::vec2 pij = m.children[j].position - pi;
                const float l2 = glm::dot(pij, pij);
                if (l2 < 1e-8f) continue;
                wi = std::min(wi, std::clamp(1.0f - glm::dot(p - pi, pij) / l2, 0.0f, 1.0f));
            }
            w[i] = wi;
            sum += wi;
        }
        if (sum > 1e-6f) { for (float& x : w) x /= sum; return; }
        size_t best = 0;
        for (size_t i = 1; i < n; ++i)
            if (glm::length(m.children[i].position - p) < glm::length(m.children[best].position - p)) best = i;
        w.assign(n, 0.0f);
        w[best] = 1.0f;
    }

    // Seconds one cycle of the motion lasts.
    float Duration(const Motion& m, const std::vector<float>& params)
    {
        const float sp = std::max(std::abs(m.speed), 1e-4f);
        if (m.kind == Motion::Kind::Clip) return m.clip ? m.clip->duration / sp : 0.0f;
        std::vector<float> w;
        ChildWeights(m, params, w);
        float d = 0.0f;
        for (size_t i = 0; i < w.size(); ++i)
            if (w[i] > 0.0f && m.children[i].motion) d += w[i] * Duration(*m.children[i].motion, params);
        return d / sp;
    }

    void CollectLeaves(const Motion& m, const std::vector<float>& params, float prevNt, float nt, float weight, bool loop,
        std::vector<Leaf>& out)
    {
        if (weight <= 1e-4f) return;
        if (m.kind == Motion::Kind::Clip) {
            if (!m.clip) return;
            const float d = m.clip->duration;
            Leaf l;
            l.clip = m.clip;
            l.prevTime = Phase(prevNt, loop) * d;
            l.time = Phase(nt, loop) * d;
            l.weight = weight;
            l.wrapped = loop && std::floor(nt) > std::floor(prevNt);
            out.push_back(l);
            return;
        }
        std::vector<float> w;
        ChildWeights(m, params, w);
        for (size_t i = 0; i < w.size(); ++i)
            if (m.children[i].motion) CollectLeaves(*m.children[i].motion, params, prevNt, nt, weight * w[i], loop, out);
    }

    // Yaw (about +Y) of a rotation.
    float YawOf(const glm::quat& q)
    {
        glm::quat swing, twist;
        SwingTwist(q, glm::vec3(0.0f, 1.0f, 0.0f), swing, twist);
        return 2.0f * std::atan2(twist.y, twist.w);
    }
    float WrapAngle(float a)
    {
        while (a > glm::pi<float>()) a -= 2.0f * glm::pi<float>();
        while (a < -glm::pi<float>()) a += 2.0f * glm::pi<float>();
        return a;
    }

    void FireEvents(const AnimationClip& clip, float from, float to, bool wrapped, Entity self, AnimatorComponent& a)
    {
        if (clip.events.empty()) return;
        auto fire = [&](float lo, float hi, bool includeLo) {
            for (const AnimationEvent& e : clip.events)
                if ((includeLo ? e.time >= lo : e.time > lo) && e.time <= hi) {
                    a.events.push_back(e);
                    if (a.onEvent) a.onEvent(self, e);
                }
        };
        if (!wrapped) { if (to > from) fire(from, to, false); }
        else { fire(from, clip.duration, false); fire(0.0f, to, true); }
    }
}

AnimatorComponent::AnimatorComponent(const std::string& controllerFile)
{
    SetController(AnimatorController::Load(controllerFile));
}

void AnimatorComponent::SetController(ControllerPtr c)
{
    m_controller = std::move(c);
    Reset();
}

void AnimatorComponent::Reset()
{
    m_params.clear();
    m_layers.clear();
    m_requests.clear();
    m_maskSkeleton = nullptr;
    m_masks.clear();
    if (!m_controller) return;
    for (const Parameter& p : m_controller->parameters) m_params.push_back(p.defaultValue);
    m_layers.resize(m_controller->layers.size());
    for (size_t i = 0; i < m_layers.size(); ++i) m_layers[i].weight = m_controller->layers[i].weight;
}

int AnimatorComponent::Param(const std::string& name) const
{
    const int p = m_controller ? m_controller->FindParameter(name) : -1;
    if (p < 0 && m_controller && !m_warned) {
        Debug::Warning("Animator") << m_controller->name << ": no parameter '" << name << "'\n";
        const_cast<AnimatorComponent*>(this)->m_warned = true;
    }
    return p;
}

void  AnimatorComponent::SetFloat(const std::string& n, float v) { const int p = Param(n); if (p >= 0) m_params[p] = v; }
void  AnimatorComponent::SetInt(const std::string& n, int v)     { const int p = Param(n); if (p >= 0) m_params[p] = static_cast<float>(v); }
void  AnimatorComponent::SetBool(const std::string& n, bool v)   { const int p = Param(n); if (p >= 0) m_params[p] = v ? 1.0f : 0.0f; }
void  AnimatorComponent::SetTrigger(const std::string& n)        { const int p = Param(n); if (p >= 0) m_params[p] = 1.0f; }
void  AnimatorComponent::ResetTrigger(const std::string& n)      { const int p = Param(n); if (p >= 0) m_params[p] = 0.0f; }
float AnimatorComponent::GetFloat(const std::string& n) const    { const int p = Param(n); return p >= 0 ? m_params[p] : 0.0f; }
int   AnimatorComponent::GetInt(const std::string& n) const      { return static_cast<int>(std::lround(GetFloat(n))); }
bool  AnimatorComponent::GetBool(const std::string& n) const     { return GetFloat(n) > 0.5f; }

void AnimatorComponent::Play(const std::string& state, int layer, float normalizedTime)
{
    const int s = m_controller ? m_controller->FindState(layer, state) : -1;
    if (s < 0) { Debug::Warning("Animator") << "Play: no state '" << state << "' in layer " << layer << "\n"; return; }
    m_requests.push_back({ layer, s, 0.0f, normalizedTime });
}

void AnimatorComponent::CrossFade(const std::string& state, float seconds, int layer, float normalizedTime)
{
    const int s = m_controller ? m_controller->FindState(layer, state) : -1;
    if (s < 0) { Debug::Warning("Animator") << "CrossFade: no state '" << state << "' in layer " << layer << "\n"; return; }
    m_requests.push_back({ layer, s, std::max(seconds, 0.0f), normalizedTime });
}

void AnimatorComponent::PlayClip(ClipPtr clip, float fadeSeconds, bool loop)
{
    if (!clip) return;
    // The new one-state controller replaces the old one; the old states can't fade into it (their indices mean
    // nothing to it), so the last pose itself is blended away over fadeSeconds (see the end of Evaluate).
    m_controller = AnimatorController::Single(std::move(clip), loop);
    m_params.clear();
    m_masks.clear();
    m_maskSkeleton = nullptr;
    m_requests.clear();
    m_layers.assign(1, LayerRuntime{});
    m_layers[0].started = true;
    m_layers[0].current = { 0, 0.0f, 0.0f, 1.0f, 0.0f };
    m_pendingPoseFade = fadeSeconds;
}

void AnimatorComponent::PlayClip(const std::string& reference, float fadeSeconds, bool loop)
{
    PlayClip(Library::Clip(reference), fadeSeconds, loop);
}

bool AnimatorComponent::IsInState(const std::string& state, int layer) const
{
    return CurrentState(layer) == state;
}

bool AnimatorComponent::IsInTransition(int layer) const
{
    return layer >= 0 && layer < static_cast<int>(m_layers.size()) && m_layers[layer].inTransition;
}

std::string AnimatorComponent::CurrentState(int layer) const
{
    if (!m_controller || layer < 0 || layer >= static_cast<int>(m_layers.size())) return {};
    const LayerRuntime& lr = m_layers[layer];
    const int s = lr.started ? lr.current.state : m_controller->layers[layer].defaultState;
    const auto& states = m_controller->layers[layer].states;
    return s >= 0 && s < static_cast<int>(states.size()) ? states[s].name : std::string();
}

float AnimatorComponent::NormalizedTime(int layer) const
{
    return layer >= 0 && layer < static_cast<int>(m_layers.size()) ? m_layers[layer].current.time : 0.0f;
}

void AnimatorComponent::SetLayerWeight(int layer, float weight)
{
    if (layer >= 0 && layer < static_cast<int>(m_layers.size())) m_layers[layer].weight = std::clamp(weight, 0.0f, 1.0f);
}

float AnimatorComponent::LayerWeight(int layer) const
{
    return layer >= 0 && layer < static_cast<int>(m_layers.size()) ? m_layers[layer].weight : 0.0f;
}

void AnimatorComponent::StartTransition(LayerRuntime& lr, int layer, int to, float seconds, float offset)
{
    (void)layer;
    if (seconds <= 1e-4f) {
        lr.current = { to, offset, offset, 1.0f, 0.0f };
        lr.fading.clear();
        lr.inTransition = false;
        return;
    }
    // Everything playing now fades out together, each keeping its share of the pose.
    std::vector<Playing> out = lr.fading;
    out.push_back(lr.current);
    float total = 0.0f;
    for (const Playing& p : out) total += p.weight;
    lr.fading.clear();
    for (Playing p : out) {
        p.share = total > 1e-6f ? p.weight / total : 0.0f;
        if (p.share > 1e-3f) lr.fading.push_back(p);
    }
    lr.current = { to, offset, offset, 0.0f, 0.0f };
    lr.inTransition = true;
    lr.fadeDuration = seconds;
    lr.fadeElapsed = 0.0f;
}

void AnimatorComponent::Evaluate(float dt, const std::shared_ptr<const Skeleton>& skeleton, const std::vector<std::string>* morphNames,
    AnimatorOutput& out, Entity self)
{
    events.clear();
    rootMotionPosition = glm::vec3(0.0f);
    rootMotionYaw = 0.0f;
    out.curves.clear();
    out.frame = -1;
    out.hasRootMotion = false;
    out.rootDeltaPosition = glm::vec3(0.0f);
    out.rootDeltaYaw = 0.0f;
    if (!m_controller || !enabled) return;
    const AnimatorController& C = *m_controller;
    if (m_params.size() != C.parameters.size() || m_layers.size() != C.layers.size()) Reset();

    const int boneCount = skeleton ? skeleton->BoneCount() : 0;
    const size_t morphCount = morphNames ? morphNames->size() : 0;

    // Rest pose and the bones' masks, once per skeleton.
    if (skeleton.get() != m_maskSkeleton) {
        m_maskSkeleton = skeleton.get();
        m_rest = skeleton ? skeleton->RestPose() : std::vector<BoneTransform>{};
        m_restModel = skeleton ? skeleton->RestModel() : std::vector<glm::mat4>{};
        m_masks.assign(C.layers.size(), {});
        for (size_t li = 0; li < C.layers.size(); ++li) {
            const Layer& L = C.layers[li];
            std::vector<float>& m = m_masks[li];
            m.assign(boneCount, L.mask.empty() ? 1.0f : 0.0f);
            if (L.mask.empty() || !skeleton) continue;
            for (const std::string& name : L.mask) {
                const int b = skeleton->FindBone(name);
                if (b >= 0) m[b] = 1.0f;
                else Debug::Warning("Animator") << C.name << ": mask bone '" << name << "' not in the skeleton\n";
            }
            if (L.maskIncludesChildren)
                for (int b = 0; b < boneCount; ++b) {
                    const int p = skeleton->bones[b].parent;
                    if (p >= 0 && m[p] > 0.0f) m[b] = 1.0f;
                }
        }
        m_rootBone = -1;
        if (skeleton) {
            m_rootBone = rootMotionBone.empty() ? skeleton->Human(HumanBone::Hips) : skeleton->FindBone(rootMotionBone);
        }
    }

    out.pose = m_rest;
    out.animated.assign(boneCount, 0);
    out.morphs.resize(morphCount, 0.0f);
    out.morphAnimated.assign(morphCount, 0);

    // Requested jumps / cross-fades.
    for (const Request& r : m_requests) {
        if (r.layer < 0 || r.layer >= static_cast<int>(m_layers.size())) continue;
        LayerRuntime& lr = m_layers[r.layer];
        if (!lr.started) { lr.started = true; lr.current = { r.state, r.time, r.time, 1.0f, 0.0f }; continue; }
        StartTransition(lr, r.layer, r.state, r.seconds, r.time);
    }
    m_requests.clear();

    auto stateLoops = [&](const Layer& L, int s) {
        const State& st = L.states[s];
        return st.loop >= 0 ? st.loop == 1 : st.motion.Loops();
    };
    auto holds = [&](const Transition& t) {
        for (const Condition& c : t.conditions) {
            const float v = ParamValue(m_params, c.parameter);
            bool ok = false;
            switch (c.mode) {
            case ConditionMode::If:       ok = v > 0.5f; break;
            case ConditionMode::IfNot:    ok = v <= 0.5f; break;
            case ConditionMode::Greater:  ok = v > c.threshold; break;
            case ConditionMode::Less:     ok = v < c.threshold; break;
            case ConditionMode::Equals:   ok = std::abs(v - c.threshold) < 1e-4f; break;
            case ConditionMode::NotEqual: ok = std::abs(v - c.threshold) >= 1e-4f; break;
            }
            if (!ok) return false;
        }
        return true;
    };
    auto consumeTriggers = [&](const Transition& t) {
        for (const Condition& c : t.conditions)
            if (c.parameter >= 0 && C.parameters[c.parameter].type == ParamType::Trigger) m_params[c.parameter] = 0.0f;
    };

    std::vector<Leaf> leaves;
    std::vector<BoneTransform> tmp, tmp2;
    std::vector<uint8_t> tmpAnimated;
    std::vector<float> tmpMorphs;
    static constexpr float kUnset = -1e30f;

    for (size_t li = 0; li < C.layers.size(); ++li) {
        const Layer& L = C.layers[li];
        LayerRuntime& lr = m_layers[li];
        if (L.states.empty()) continue;
        if (!lr.started) {
            lr.started = true;
            const int s = std::clamp(L.defaultState, 0, static_cast<int>(L.states.size()) - 1);
            lr.current = { s, L.states[s].cycleOffset, L.states[s].cycleOffset, 1.0f, 0.0f };
        }

        // Advance every playing state.
        auto advance = [&](Playing& p) {
            if (p.state < 0 || p.state >= static_cast<int>(L.states.size())) return;
            const State& s = L.states[p.state];
            const float sp = s.speed * speed * (s.speedParameter >= 0 ? ParamValue(m_params, s.speedParameter) : 1.0f);
            const float d = Duration(s.motion, m_params);
            p.prevTime = p.time;
            if (s.timeParameter >= 0) p.time = ParamValue(m_params, s.timeParameter);
            else if (d > 1e-6f) p.time += dt * sp / d;
        };
        advance(lr.current);
        for (Playing& p : lr.fading) advance(p);

        // Cross-fade progress.
        if (lr.inTransition) {
            lr.fadeElapsed += dt;
            const float w = lr.fadeDuration > 0.0f ? std::clamp(lr.fadeElapsed / lr.fadeDuration, 0.0f, 1.0f) : 1.0f;
            lr.current.weight = w;
            for (Playing& p : lr.fading) p.weight = p.share * (1.0f - w);
            if (w >= 1.0f) { lr.fading.clear(); lr.inTransition = false; }
        }
        else lr.current.weight = 1.0f;

        // Transitions: any-state ones may interrupt a cross-fade, a state's own wait for it to finish.
        auto exitReached = [&](const Transition& t, const Playing& p) {
            if (!t.hasExitTime) return true;
            if (stateLoops(L, p.state)) return std::floor(p.time - t.exitTime) > std::floor(p.prevTime - t.exitTime);
            return p.time >= t.exitTime;
        };
        const Transition* fire = nullptr;
        for (const Transition& t : L.anyState) {
            if (t.to < 0 || (t.to == lr.current.state && !t.canTransitionToSelf)) continue;
            if (exitReached(t, lr.current) && holds(t)) { fire = &t; break; }
        }
        if (!fire && !lr.inTransition && lr.current.state >= 0)
            for (const Transition& t : L.states[lr.current.state].transitions)
                if (t.to >= 0 && exitReached(t, lr.current) && holds(t)) { fire = &t; break; }
        if (fire) {
            consumeTriggers(*fire);
            const float source = Duration(L.states[lr.current.state].motion, m_params);
            StartTransition(lr, static_cast<int>(li), fire->to, fire->fixedDuration ? fire->duration : fire->duration * source, fire->offset);
            if (!lr.inTransition) lr.current.weight = 1.0f;
        }

        // The layer's leaves: the clips playing, each at its time and weight.
        leaves.clear();
        size_t currentLeaves = 0;
        auto collect = [&](const Playing& p) {
            if (p.state < 0 || p.weight <= 1e-4f) return;
            CollectLeaves(L.states[p.state].motion, m_params, p.prevTime, p.time, p.weight, stateLoops(L, p.state), leaves);
        };
        collect(lr.current);
        currentLeaves = leaves.size();
        for (const Playing& p : lr.fading) collect(p);
        if (leaves.empty()) continue;

        // Events: the clip that weighs most in the current state.
        {
            int best = -1;
            for (size_t i = 0; i < currentLeaves; ++i)
                if (best < 0 || leaves[i].weight > leaves[best].weight) best = static_cast<int>(i);
            if (best >= 0) FireEvents(*leaves[best].clip, leaves[best].prevTime, leaves[best].time, leaves[best].wrapped, self, *this);
        }

        const float layerWeight = li == 0 ? 1.0f : lr.weight;
        const bool additive = L.blending == Layer::Blending::Additive && li > 0;
        if (layerWeight <= 1e-4f) continue;
        float total = 0.0f;
        for (const Leaf& l : leaves) total += l.weight;
        if (total <= 1e-6f) continue;

        // ---- Bones and morphs ----
        std::vector<glm::vec3> accT(boneCount, glm::vec3(0.0f)), accS(boneCount, glm::vec3(0.0f));
        std::vector<glm::quat> accR(boneCount, glm::quat(0.0f, 0.0f, 0.0f, 0.0f));
        std::vector<uint8_t> layerAnimated(boneCount, 0);
        std::vector<float> accM(morphCount, 0.0f), accMW(morphCount, 0.0f);
        glm::vec3 rootDelta(0.0f);
        float rootYaw = 0.0f;
        bool  rootFound = false;

        for (const Leaf& l : leaves) {
            const float w = l.weight / total;
            const ClipBinding& binding = Bind(l.clip, skeleton, morphNames);
            if (boneCount > 0 || morphCount > 0) {
                tmp = m_rest;
                tmpAnimated.assign(boneCount, 0);
                tmpMorphs.assign(morphCount, kUnset);
                SampleBones(*l.clip, binding, l.time, tmp, morphCount ? &tmpMorphs : nullptr, &tmpAnimated);

                // Root motion (base layer): the root's travel since last frame, taken out of the pose.
                if (li == 0 && m_rootBone >= 0 && tmpAnimated[m_rootBone]) {
                    const int rb = m_rootBone;
                    const int parent = skeleton->bones[rb].parent;
                    const glm::mat4 parentRest = parent >= 0 ? m_restModel[parent] : glm::mat4(1.0f);
                    auto rootAt = [&](float t, glm::vec3& pos, float& yaw) {
                        tmp2 = m_rest;
                        SampleBones(*l.clip, binding, t, tmp2, nullptr, nullptr);
                        const glm::mat4 m = parentRest * tmp2[rb].Matrix();
                        pos = glm::vec3(m[3]);
                        yaw = YawOf(Decompose(m).r);
                    };
                    glm::vec3 p0, p1;
                    float y0, y1;
                    rootAt(l.prevTime, p0, y0);
                    const glm::mat4 now = parentRest * tmp[rb].Matrix();
                    p1 = glm::vec3(now[3]);
                    y1 = YawOf(Decompose(now).r);
                    glm::vec3 d = p1 - p0;
                    float dy = WrapAngle(y1 - y0);
                    if (l.wrapped) {
                        glm::vec3 pe, ps;
                        float ye, ys;
                        rootAt(l.clip->duration, pe, ye);
                        rootAt(0.0f, ps, ys);
                        d = (pe - p0) + (p1 - ps);
                        dy = WrapAngle(ye - y0) + WrapAngle(y1 - ys);
                    }
                    rootDelta += w * glm::vec3(d.x, 0.0f, d.z);
                    rootYaw += w * dy;
                    rootFound = true;

                    if (applyRootMotion) {
                        // Keep the root over the entity: its rest position across the ground, its height from the clip.
                        BoneTransform m = Decompose(now);
                        const glm::vec3 rest = glm::vec3(m_restModel[rb][3]);
                        m.t.x = rest.x;
                        m.t.z = rest.z;
                        if (rootMotionTurns)
                            m.r = glm::normalize(glm::angleAxis(YawOf(Decompose(m_restModel[rb]).r) - y1, glm::vec3(0, 1, 0)) * m.r);
                        tmp[rb] = Decompose(glm::inverse(parentRest) * m.Matrix());
                    }
                }

                if (additive) {
                    // Difference from the clip's first frame.
                    tmp2 = m_rest;
                    SampleBones(*l.clip, binding, 0.0f, tmp2, nullptr, nullptr);
                    for (int b = 0; b < boneCount; ++b)
                        if (tmpAnimated[b]) tmp[b] = MakeAdditive(tmp[b], tmp2[b]);
                        else tmp[b] = BoneTransform{};
                }
                for (int b = 0; b < boneCount; ++b) {
                    accT[b] += w * tmp[b].t;
                    accS[b] += w * tmp[b].s;
                    const glm::quat ref = additive ? glm::quat(1, 0, 0, 0) : m_rest[b].r;
                    const glm::quat q = glm::dot(tmp[b].r, ref) < 0.0f ? -tmp[b].r : tmp[b].r;
                    accR[b] += w * q;
                    layerAnimated[b] |= tmpAnimated[b];
                }
                for (size_t k = 0; k < morphCount; ++k)
                    if (tmpMorphs[k] != kUnset) { accM[k] += w * tmpMorphs[k]; accMW[k] += w; }
            }

            // Property curves and sprite frames.
            for (const FloatCurve& c : l.clip->curves) {
                const float v = c.track.Sample(l.time);
                bool found = false;
                for (auto& [name, value] : m_curveAcc)
                    if (name == c.property) { value.x += w * v; value.y += w; found = true; break; }
                if (!found) m_curveAcc.push_back({ c.property, glm::vec2(w * v, w) });
            }
        }

        // Frame: the heaviest leaf that has frames.
        {
            int best = -1;
            for (size_t i = 0; i < leaves.size(); ++i)
                if (!leaves[i].clip->frames.Empty() && (best < 0 || leaves[i].weight > leaves[best].weight)) best = static_cast<int>(i);
            if (best >= 0 && (li == 0 || layerWeight >= 0.5f)) out.frame = leaves[best].clip->frames.Sample(leaves[best].time);
        }

        // Combine with what the layers below left.
        const std::vector<float>* mask = li < m_masks.size() ? &m_masks[li] : nullptr;
        for (int b = 0; b < boneCount; ++b) {
            if (!layerAnimated[b]) continue;
            const float m = mask && b < static_cast<int>(mask->size()) ? (*mask)[b] : 1.0f;
            const float f = layerWeight * m;
            if (f <= 1e-4f) continue;
            BoneTransform res;
            res.t = accT[b];
            res.s = accS[b];
            const float len = glm::length(accR[b]);
            res.r = len > 1e-6f ? accR[b] / len : (additive ? glm::quat(1, 0, 0, 0) : m_rest[b].r);
            if (additive) out.pose[b] = ApplyAdditive(out.pose[b], res, f);
            else out.pose[b] = f >= 0.9999f ? res : Blend(out.pose[b], res, f);
            out.animated[b] = 1;
        }
        for (size_t k = 0; k < morphCount; ++k) {
            if (accMW[k] <= 0.0f) continue;
            const float v = accM[k] / accMW[k];
            out.morphs[k] = additive ? out.morphs[k] + v * layerWeight : glm::mix(out.morphs[k], v, out.morphAnimated[k] ? layerWeight : 1.0f);
            out.morphAnimated[k] = 1;
        }
        for (const auto& [name, acc] : m_curveAcc) {
            if (acc.y <= 0.0f) continue;
            const float v = acc.x / acc.y;
            bool found = false;
            for (auto& [n, value] : out.curves)
                if (n == name) { value = additive ? value + v * layerWeight : glm::mix(value, v, layerWeight); found = true; break; }
            if (!found) out.curves.push_back({ name, v });
        }
        m_curveAcc.clear();

        if (li == 0 && rootFound) {
            out.hasRootMotion = true;
            out.rootDeltaPosition = rootDelta;
            out.rootDeltaYaw = rootMotionTurns ? rootYaw : 0.0f;
            rootMotionPosition = rootDelta;
            rootMotionYaw = rootYaw;
        }
    }

    // A PlayClip with a fade: blend from the pose before it over the fade time.
    if (m_pendingPoseFade > 0.0f && !m_lastPose.empty()) {
        m_poseFadeFrom = m_lastPose;
        m_poseFadeDuration = m_pendingPoseFade;
        m_poseFadeElapsed = 0.0f;
    }
    m_pendingPoseFade = 0.0f;
    if (m_poseFadeDuration > 0.0f && m_poseFadeFrom.size() == out.pose.size()) {
        m_poseFadeElapsed += dt;
        const float w = std::clamp(m_poseFadeElapsed / m_poseFadeDuration, 0.0f, 1.0f);
        for (size_t b = 0; b < out.pose.size(); ++b) out.pose[b] = Blend(m_poseFadeFrom[b], out.pose[b], w);
        if (w >= 1.0f) { m_poseFadeDuration = 0.0f; m_poseFadeFrom.clear(); }
    }
    m_lastPose = out.pose;
}
