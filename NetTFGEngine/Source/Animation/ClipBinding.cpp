#include "ClipBinding.hpp"
#include <map>
#include <mutex>

namespace Anim
{
namespace
{
    struct Key {
        const AnimationClip* clip;
        const Skeleton* skeleton;
        const std::vector<std::string>* morphs;
        bool operator<(const Key& o) const
        {
            if (clip != o.clip) return clip < o.clip;
            if (skeleton != o.skeleton) return skeleton < o.skeleton;
            return morphs < o.morphs;
        }
    };
    // The weak pointers tell a live entry from one whose clip or skeleton was freed (and whose address may be reused).
    struct Entry {
        std::weak_ptr<const AnimationClip> clip;
        std::weak_ptr<const Skeleton>      target;
        bool                               hasTarget = false;
        ClipBinding binding;
        bool Alive() const { return !clip.expired() && (!hasTarget || !target.expired()); }
    };
    std::mutex g_mutex;
    std::map<Key, Entry> g_bindings;

    glm::quat RotationOf(const glm::mat4& m)
    {
        return glm::normalize(glm::quat_cast(glm::mat3(glm::normalize(glm::vec3(m[0])), glm::normalize(glm::vec3(m[1])), glm::normalize(glm::vec3(m[2])))));
    }

    // Same rig: every bone the clip animates exists in the target with (nearly) the same rest transform.
    bool SameRig(const Skeleton& s, const Skeleton& t, const AnimationClip& clip)
    {
        for (const BoneTrack& tr : clip.bones) {
            const int sb = s.FindBone(tr.bone), tb = t.FindBone(tr.bone);
            if (sb < 0) continue;
            if (tb < 0) return false;
            const BoneTransform& a = s.bones[sb].rest;
            const BoneTransform& b = t.bones[tb].rest;
            if (std::abs(glm::dot(a.r, b.r)) < 0.9999f) return false;
            const float len = std::max(glm::length(a.t), 1e-4f);
            if (glm::length(a.t - b.t) > 0.01f * len + 1e-5f) return false;
        }
        return true;
    }

    float LegLength(const Skeleton& s, const std::vector<glm::mat4>& model)
    {
        const int hips = s.Human(HumanBone::Hips);
        for (HumanBone foot : { HumanBone::LeftFoot, HumanBone::RightFoot }) {
            const int f = s.Human(foot);
            if (hips >= 0 && f >= 0) return glm::length(glm::vec3(model[hips][3]) - glm::vec3(model[f][3]));
        }
        return hips >= 0 ? std::abs(model[hips][3].y) : 0.0f;
    }

    ClipBinding Build(const AnimationClip& clip, const Skeleton* target, const std::vector<std::string>* targetMorphs)
    {
        ClipBinding b;
        const Skeleton* source = clip.sourceSkeleton.get();

        if (target) {
            const bool retarget = source && source != target && !SameRig(*source, *target, clip);
            b.retargeted = retarget;
            std::vector<glm::mat4> sModel, tModel;
            float scale = 1.0f;
            if (retarget) {
                sModel = source->RestModel();
                tModel = target->RestModel();
                const float ls = LegLength(*source, sModel), lt = LegLength(*target, tModel);
                if (ls > 1e-6f && lt > 1e-6f) scale = lt / ls;
            }
            for (int i = 0; i < static_cast<int>(clip.bones.size()); ++i) {
                ClipBinding::Bone bb;
                bb.track = i;
                if (!retarget) {
                    bb.bone = target->FindBone(clip.bones[i].bone);
                    if (bb.bone >= 0) b.bones.push_back(bb);
                    continue;
                }
                const int sb = source->FindBone(clip.bones[i].bone);
                if (sb < 0) continue;
                // Humanoid first, then the name.
                int tb = -1;
                for (int h = 0; h < kHumanBoneCount && tb < 0; ++h)
                    if (source->Human(static_cast<HumanBone>(h)) == sb) tb = target->Human(static_cast<HumanBone>(h));
                if (tb < 0) tb = target->FindBone(clip.bones[i].bone);
                if (tb < 0) continue;
                bb.bone = tb;
                bb.retarget = true;
                const int sp = source->bones[sb].parent, tp = target->bones[tb].parent;
                const glm::quat Sp = sp >= 0 ? RotationOf(sModel[sp]) : glm::quat(1, 0, 0, 0);
                const glm::quat Tp = tp >= 0 ? RotationOf(tModel[tp]) : glm::quat(1, 0, 0, 0);
                const glm::quat Sr = source->bones[sb].rest.r, Tr = target->bones[tb].rest.r;
                bb.pre = glm::normalize(glm::inverse(Tp) * Sp);
                bb.post = glm::normalize(glm::inverse(Sr) * glm::inverse(Sp) * Tp * Tr);
                const bool isHips = sb == source->Human(HumanBone::Hips) || (source->Human(HumanBone::Hips) < 0 && sp < 0);
                if (isHips) {
                    bb.rootTranslation = true;
                    bb.sourceParentRest = sp >= 0 ? sModel[sp] : glm::mat4(1.0f);
                    bb.targetParentRestInverse = tp >= 0 ? glm::inverse(tModel[tp]) : glm::mat4(1.0f);
                    bb.sourceRestModel = glm::vec3(sModel[sb][3]);
                    bb.targetRestModel = glm::vec3(tModel[tb][3]);
                    bb.scale = scale;
                }
                b.bones.push_back(bb);
            }
        }

        // Morphs by name (identity when the clip comes from the model's own file).
        if (targetMorphs) {
            b.morphTarget.assign(clip.morphNames.size(), -1);
            for (size_t i = 0; i < clip.morphNames.size(); ++i)
                for (size_t j = 0; j < targetMorphs->size(); ++j)
                    if ((*targetMorphs)[j] == clip.morphNames[i]) { b.morphTarget[i] = static_cast<int>(j); break; }
        }
        return b;
    }
}

const ClipBinding& Bind(const ClipPtr& clip, const std::shared_ptr<const Skeleton>& target,
    const std::vector<std::string>* targetMorphs)
{
    static const ClipBinding empty;
    if (!clip) return empty;
    std::lock_guard<std::mutex> lock(g_mutex);
    const Key key{ clip.get(), target.get(), targetMorphs };
    auto it = g_bindings.find(key);
    if (it != g_bindings.end() && it->second.Alive()) return it->second.binding;
    Entry e;
    e.clip = clip;
    e.target = target;
    e.hasTarget = target != nullptr;
    e.binding = Build(*clip, target.get(), targetMorphs);
    if (it != g_bindings.end()) { it->second = std::move(e); return it->second.binding; }
    return g_bindings.emplace(key, std::move(e)).first->second.binding;
}

void TrimBindings()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_bindings.begin(); it != g_bindings.end();) {
        if (!it->second.Alive()) it = g_bindings.erase(it);
        else ++it;
    }
}

void SampleBones(const AnimationClip& clip, const ClipBinding& binding, float time, std::vector<BoneTransform>& pose,
    std::vector<float>* morphs, std::vector<uint8_t>* animated)
{
    for (const ClipBinding::Bone& b : binding.bones) {
        if (b.bone < 0 || b.bone >= static_cast<int>(pose.size())) continue;
        const BoneTrack& tr = clip.bones[b.track];
        BoneTransform& out = pose[b.bone];
        if (!b.retarget) {
            if (!tr.translation.Empty()) out.t = tr.translation.Sample(time);
            if (!tr.rotation.Empty()) out.r = glm::normalize(tr.rotation.Sample(time));
            if (!tr.scale.Empty()) out.s = tr.scale.Sample(time);
        }
        else {
            if (!tr.rotation.Empty()) out.r = glm::normalize(b.pre * glm::normalize(tr.rotation.Sample(time)) * b.post);
            if (b.rootTranslation && !tr.translation.Empty()) {
                const glm::vec3 sModel = glm::vec3(b.sourceParentRest * glm::vec4(tr.translation.Sample(time), 1.0f));
                const glm::vec3 tModel = b.targetRestModel + (sModel - b.sourceRestModel) * b.scale;
                out.t = glm::vec3(b.targetParentRestInverse * glm::vec4(tModel, 1.0f));
            }
        }
        if (animated && b.bone < static_cast<int>(animated->size())) (*animated)[b.bone] = 1;
    }

    if (morphs && !clip.morphs.empty()) {
        float tmp[256];
        for (const WeightsTrack& w : clip.morphs) {
            if (w.count <= 0 || w.count > 256 || w.mesh < 0 || w.mesh >= static_cast<int>(clip.morphOffsets.size())) continue;
            w.Sample(time, tmp);
            const int base = clip.morphOffsets[w.mesh];
            for (int k = 0; k < w.count; ++k) {
                const int src = base + k;
                const int dst = src < static_cast<int>(binding.morphTarget.size()) ? binding.morphTarget[src] : -1;
                if (dst >= 0 && dst < static_cast<int>(morphs->size())) (*morphs)[dst] = tmp[k];
            }
        }
    }
}
}
