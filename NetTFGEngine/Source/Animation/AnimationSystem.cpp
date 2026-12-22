#include "AnimationSystem.hpp"
#include "AnimationComponents.hpp"
#include "ClipBinding.hpp"
#include "ecs/ecs_common.hpp"
#include "Render/MeshComponent.hpp"
#include "Render/Sprites/SpriteComponent.hpp"
#include "Utils/SceneFreeze.hpp"
#include "Utils/Debug/Debug.hpp"
#include <algorithm>

using namespace Anim;

// ---- SkeletonComponent ---------------------------------------------------------------------------------------------
bool SkeletonComponent::Load(const std::string& file)
{
    set = Library::Set(file);
    if (!set || !set->skeleton) {
        if (set) Debug::Error("Animation") << "'" << file << "' has no skeleton (not a glTF?)\n";
        skeleton.reset();
        return false;
    }
    SetSkeleton(set->skeleton);
    morphWeights.assign(set->morphNames.size(), 0.0f);
    return true;
}

void SkeletonComponent::SetSkeleton(std::shared_ptr<const Skeleton> s)
{
    m_ownSkeleton.reset();
    skeleton = std::move(s);
    ResetPose();
}

int SkeletonComponent::FindMorph(const std::string& name) const
{
    const auto* names = MorphNames();
    if (!names) return -1;
    for (size_t i = 0; i < names->size(); ++i) if ((*names)[i] == name) return static_cast<int>(i);
    return -1;
}

void SkeletonComponent::SetMorphWeight(const std::string& name, float w)
{
    const int i = FindMorph(name);
    if (i >= 0 && i < static_cast<int>(morphWeights.size())) morphWeights[i] = w;
}

bool SkeletonComponent::MapHumanBone(HumanBone h, const std::string& boneName)
{
    if (!skeleton) return false;
    const int bone = skeleton->FindBone(boneName);
    if (bone < 0) { Debug::Warning("Animation") << "MapHumanBone: no bone '" << boneName << "'\n"; return false; }
    if (!m_ownSkeleton) {
        m_ownSkeleton = std::make_shared<Skeleton>(*skeleton);
        skeleton = m_ownSkeleton;
    }
    m_ownSkeleton->SetHumanBone(h, bone);
    return true;
}

void SkeletonComponent::ResetPose()
{
    localPose = skeleton ? skeleton->RestPose() : std::vector<BoneTransform>{};
    UpdateModelPose();
}

void SkeletonComponent::UpdateModelPose()
{
    finalPose = localPose;
    if (skeleton) skeleton->ModelMatrices(finalPose, modelPose);
    else modelPose.clear();
}

// ---- AnimationSystem -----------------------------------------------------------------------------------------------
namespace
{
    bool ResolveBone(EntityManager& em, Entity e, int bone, glm::mat4& out)
    {
        const SkeletonComponent* s = em.GetComponent<SkeletonComponent>(e);
        if (!s || bone < 0 || bone >= static_cast<int>(s->modelPose.size())) return false;
        out = s->modelPose[bone];
        return true;
    }

    void SetAxis(glm::vec3& v, char axis, float value)
    {
        if (axis == 'x') v.x = value;
        else if (axis == 'y') v.y = value;
        else if (axis == 'z') v.z = value;
    }

    void ApplyProperty(EntityManager& em, Entity e, const std::string& name, float value, AnimatorComponent& a)
    {
        auto is = [&](const char* prefix) { return name.rfind(prefix, 0) == 0; };
        const char last = name.empty() ? 0 : name.back();
        if (Transform* t = em.GetComponent<Transform>(e)) {
            if (is("position.")) { glm::vec3 v = t->getPosition(); SetAxis(v, last, value); t->setPosition(v); return; }
            if (is("rotation.")) { glm::vec3 v = t->getRotation(); SetAxis(v, last, value); t->setRotation(v); return; }
            if (name == "scale") { t->setScale(value); return; }
            if (is("scale.")) { glm::vec3 v = t->getScale(); SetAxis(v, last, value); t->setScale(v); return; }
        }
        if (SpriteComponent* s = em.GetComponent<SpriteComponent>(e)) {
            if (name == "color.r") { s->color.r = value; return; }
            if (name == "color.g") { s->color.g = value; return; }
            if (name == "color.b") { s->color.b = value; return; }
            if (name == "color.a") { s->color.a = value; return; }
            if (name == "flipX") { s->flipX = value > 0.5f; return; }
            if (name == "flipY") { s->flipY = value > 0.5f; return; }
            if (name == "frame") { s->frame = static_cast<int>(std::lround(value)); return; }
            if (name == "visible") { s->enabled = value > 0.5f; return; }
        }
        if (MeshComponent* m = em.GetComponent<MeshComponent>(e)) {
            if (name == "visible") { m->enabled = value > 0.5f; return; }
            if ((is("params0.") || is("params1.")) && name.size() == 9) {
                const int slot = name[6] - '0';
                const int c = last == 'x' ? 0 : last == 'y' ? 1 : last == 'z' ? 2 : last == 'w' ? 3 : -1;
                if (c >= 0) { m->instanceParams[slot][c] = value; return; }
            }
        }
        if (PointLightComponent* l = em.GetComponent<PointLightComponent>(e)) {
            if (name == "light.intensity") { l->intensity = value; return; }
            if (name == "light.radius") { l->radius = value; return; }
            if (name == "light.color.r") { l->color.r = value; return; }
            if (name == "light.color.g") { l->color.g = value; return; }
            if (name == "light.color.b") { l->color.b = value; return; }
        }
        if (is("morph."))
            if (SkeletonComponent* s = em.GetComponent<SkeletonComponent>(e)) { s->SetMorphWeight(name.substr(6), value); return; }
        if (a.onProperty) a.onProperty(e, name, value);
    }

    // A target's world position / rotation.
    void TargetWorld(EntityManager& em, const IKTarget& t, glm::vec3& pos, glm::quat& rot)
    {
        if (t.entity != NULL_ENTITY)
            if (Transform* x = em.GetComponent<Transform>(t.entity)) {
                const glm::mat4 m = x->getModelMatrix();
                pos = glm::vec3(m * glm::vec4(t.offset, 1.0f));
                rot = Decompose(m).r;
                return;
            }
        pos = t.position + t.offset;
        rot = t.rotation;
    }

    void SolveIK(EntityManager& em, IKComponent& ik, SkeletonComponent& sk, const glm::mat4& entityWorld)
    {
        const Skeleton& S = *sk.skeleton;
        IK::Pose P{ S, sk.finalPose, sk.modelPose };
        const glm::mat4 toModel = glm::inverse(entityWorld);
        const glm::quat toModelRot = glm::inverse(Decompose(entityWorld).r);
        auto model = [&](const IKTarget& t, glm::vec3& pos, glm::quat& rot) {
            glm::vec3 wp;
            glm::quat wr;
            TargetWorld(em, t, wp, wr);
            pos = glm::vec3(toModel * glm::vec4(wp, 1.0f));
            rot = glm::normalize(toModelRot * wr);
        };

        // Full body.
        if (ik.fullBody.enabled && ik.fullBody.weight > 0.0f) {
            FullBodyIK& fb = ik.fullBody;
            const FullBodyEffector* eff[6] = { &fb.hips, &fb.head, &fb.leftHand, &fb.rightHand, &fb.leftFoot, &fb.rightFoot };
            glm::vec3 pos[6], bend[6];
            glm::quat rot[6];
            IK::FullBodyGoals g;
            for (int i = 0; i < 6; ++i) {
                model(eff[i]->target, pos[i], rot[i]);
                if (eff[i]->positionWeight > 0.0f) g.position[i] = &pos[i];
                if (eff[i]->rotationWeight > 0.0f) g.rotation[i] = &rot[i];
                if (eff[i]->useBendGoal) { glm::quat unused; model(eff[i]->bendGoal, bend[i], unused); g.bendGoal[i] = &bend[i]; }
                g.positionWeight[i] = eff[i]->positionWeight;
                g.rotationWeight[i] = eff[i]->rotationWeight;
                g.pull[i] = eff[i]->pull;
            }
            IK::FullBody(P, g, fb.iterations, fb.spineStiffness, fb.weight, fb.softness);
        }

        // Chains.
        for (ChainIK& c : ik.chains) {
            if (!c.enabled || c.weight <= 0.0f) continue;
            if (c.resolvedFor != &S) {
                c.resolvedFor = &S;
                c.resolved.clear();
                if (!c.bones.empty()) for (const std::string& b : c.bones) c.resolved.push_back(S.FindBone(b));
                else {
                    const int root = S.FindBone(c.root);
                    for (int b = S.FindBone(c.tip); b >= 0; b = S.bones[b].parent) {
                        c.resolved.insert(c.resolved.begin(), b);
                        if (b == root) break;
                    }
                    if (c.resolved.empty() || c.resolved.front() != root) c.resolved.clear();
                }
                if (c.resolved.size() < 2) Debug::Warning("IK") << "chain " << c.root << " -> " << c.tip << ": bones not found\n";
            }
            glm::vec3 p;
            glm::quat r;
            model(c.target, p, r);
            IK::Chain(P, c.resolved, p, c.solver, c.iterations, c.tolerance, glm::radians(c.maxBend), c.weight);
        }

        // Two bones.
        for (TwoBoneIK& t : ik.twoBone) {
            if (!t.enabled || t.weight <= 0.0f) continue;
            if (t.resolvedFor != &S) {
                t.resolvedFor = &S;
                t.c = t.humanEnd != HumanBone::Count ? S.Human(t.humanEnd) : S.FindBone(t.end);
                t.b = !t.lower.empty() ? S.FindBone(t.lower) : (t.c >= 0 ? S.bones[t.c].parent : -1);
                t.a = !t.upper.empty() ? S.FindBone(t.upper) : (t.b >= 0 ? S.bones[t.b].parent : -1);
                if (t.a < 0 || t.b < 0 || t.c < 0) Debug::Warning("IK") << "two-bone '" << t.end << "': bones not found\n";
            }
            glm::vec3 p, pole;
            glm::quat r, unused;
            model(t.target, p, r);
            if (t.usePole) model(t.pole, pole, unused);
            IK::TwoBone(P, t.a, t.b, t.c, p, t.usePole ? &pole : nullptr, t.weight, &r, t.rotationWeight, t.softness, t.keepEndRotation);
        }

        // Look at.
        for (LookAtIK& l : ik.lookAt) {
            if (!l.enabled || l.weight <= 0.0f) continue;
            if (l.resolvedFor != &S) {
                l.resolvedFor = &S;
                l.resolved.clear();
                if (!l.bones.empty()) for (const auto& [name, share] : l.bones) l.resolved.push_back({ S.FindBone(name), share });
                else {
                    const std::pair<HumanBone, float> def[] = { { HumanBone::Spine, 0.15f }, { HumanBone::Chest, 0.2f },
                        { HumanBone::UpperChest, 0.2f }, { HumanBone::Neck, 0.35f }, { HumanBone::Head, 1.0f } };
                    for (const auto& [h, share] : def) if (S.Human(h) >= 0) l.resolved.push_back({ S.Human(h), share });
                }
                if (l.resolved.empty()) Debug::Warning("IK") << "look-at: no bones (not a humanoid? name them)\n";
            }
            glm::vec3 p;
            glm::quat r;
            model(l.target, p, r);
            IK::LookAt(P, l.resolved, p, l.forward, glm::radians(l.maxAngle), l.weight);
        }
    }
}

AnimationSystem::AnimationSystem()
{
    TransformHierarchy::SetBoneResolver(&ResolveBone);
}

void AnimationSystem::RegisterComponents(EntityManager& em)
{
    if (!em.IsComponentTypeRegistered<SkeletonComponent>()) em.RegisterComponentType<SkeletonComponent>();
    if (!em.IsComponentTypeRegistered<AnimatorComponent>()) em.RegisterComponentType<AnimatorComponent>();
    if (!em.IsComponentTypeRegistered<IKComponent>()) em.RegisterComponentType<IKComponent>();
    if (!em.IsComponentTypeRegistered<SpriteComponent>()) em.RegisterComponentType<SpriteComponent>();
}

void AnimationSystem::Update(EntityManager& em, std::vector<EventEntry>&, bool, float deltaTime)
{
    if (!em.IsComponentTypeRegistered<SkeletonComponent>()) return;
    const float dt = SceneFreeze::AnimDt(deltaTime);

    // 1. Animators.
    static AnimatorOutput out;   // render thread only; capacity reused
    auto animators = em.CreateQuery<AnimatorComponent>();
    for (auto [e, a] : animators) {
        SkeletonComponent* sk = em.GetComponent<SkeletonComponent>(e);
        const bool hasSkeleton = sk && sk->Valid();
        out.morphs = hasSkeleton ? sk->morphWeights : std::vector<float>{};
        a->Evaluate(dt, hasSkeleton ? sk->skeleton : nullptr, hasSkeleton ? sk->MorphNames() : nullptr, out, e);
        if (!a->enabled || !a->Controller()) continue;

        if (hasSkeleton) {
            if (out.pose.size() == sk->localPose.size()) sk->localPose = out.pose;
            for (size_t k = 0; k < out.morphs.size() && k < sk->morphWeights.size(); ++k)
                if (out.morphAnimated[k]) sk->morphWeights[k] = out.morphs[k];
        }
        if (out.frame >= 0)
            if (SpriteComponent* s = em.GetComponent<SpriteComponent>(e)) s->frame = out.frame;
        for (const auto& [name, value] : out.curves) ApplyProperty(em, e, name, value, *a);

        if (a->applyRootMotion && out.hasRootMotion)
            if (Transform* t = em.GetComponent<Transform>(e)) {
                const glm::mat4 world = t->getModelMatrix();
                glm::vec3 d = glm::mat3(world) * out.rootDeltaPosition;
                if (t->getParent() != NULL_ENTITY) {   // into the parent's space
                    glm::mat4 space;
                    if (TransformHierarchy::ParentSpace(em, t->getParent(), t->getParentBone(), space))
                        d = glm::inverse(glm::mat3(space)) * d;
                }
                t->translate(d);
                if (out.rootDeltaYaw != 0.0f) {
                    const glm::vec3 up = glm::normalize(glm::mat3(world) * glm::vec3(0.0f, 1.0f, 0.0f));
                    t->rotateAround(glm::degrees(out.rootDeltaYaw), up);
                }
            }
    }

    // 2. Hierarchy, for IK targets that hang from something.
    TransformHierarchy::Update(em);

    // 3. Model-space poses, then IK.
    auto skeletons = em.CreateQuery<SkeletonComponent>();
    for (auto [e, sk] : skeletons) {
        if (!sk->Valid()) continue;
        if (sk->localPose.size() != static_cast<size_t>(sk->skeleton->BoneCount())) sk->ResetPose();
        sk->UpdateModelPose();
        IKComponent* ik = em.GetComponent<IKComponent>(e);
        if (ik && ik->beforeSolve) ik->beforeSolve(e, *sk, *ik);
        if (ik && ik->enabled) {
            Transform* t = em.GetComponent<Transform>(e);
            SolveIK(em, *ik, *sk, t ? t->getModelMatrix() : glm::mat4(1.0f));
        }
    }

    // 4. What hangs from bones follows the final pose.
    TransformHierarchy::Update(em);

    if ((++m_frame % 600) == 0) TrimBindings();
}
