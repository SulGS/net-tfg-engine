#include "Skeleton.hpp"
#include <algorithm>
#include <cctype>

namespace Anim
{
namespace
{
    const char* const kHumanNames[kHumanBoneCount] = {
        "Hips", "Spine", "Chest", "UpperChest", "Neck", "Head",
        "LeftShoulder", "LeftUpperArm", "LeftLowerArm", "LeftHand",
        "RightShoulder", "RightUpperArm", "RightLowerArm", "RightHand",
        "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "LeftToes",
        "RightUpperLeg", "RightLowerLeg", "RightFoot", "RightToes",
    };

    std::string Lower(std::string s)
    {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    // Every way to read a loose name as side + base: "leftupleg", "lhand", "handl", "thighr"... ('l' / 'r').
    void SidedReadings(const std::string& loose, std::vector<std::pair<char, std::string>>& out)
    {
        out.clear();
        static const std::pair<const char*, char> marks[] = { { "left", 'l' }, { "right", 'r' }, { "l", 'l' }, { "r", 'r' } };
        for (const auto& [mark, side] : marks) {
            const std::string m(mark);
            if (m.size() >= loose.size()) continue;
            if (loose.compare(0, m.size(), m) == 0) out.emplace_back(side, loose.substr(m.size()));
            if (loose.compare(loose.size() - m.size(), m.size(), m) == 0) out.emplace_back(side, loose.substr(0, loose.size() - m.size()));
        }
    }
}

const char* HumanBoneName(HumanBone b)
{
    const int i = static_cast<int>(b);
    return i >= 0 && i < kHumanBoneCount ? kHumanNames[i] : "?";
}

HumanBone HumanBoneFromName(const std::string& name)
{
    const std::string l = Lower(name);
    for (int i = 0; i < kHumanBoneCount; ++i)
        if (Lower(kHumanNames[i]) == l) return static_cast<HumanBone>(i);
    return HumanBone::Count;
}

std::string LooseBoneName(const std::string& name)
{
    std::string s = Lower(name);
    // Namespaces and rig prefixes: "mixamorig:Hips", "Armature|Hips", "rig/DEF-spine"...
    for (char sep : { ':', '|', '/' }) {
        const size_t p = s.rfind(sep);
        if (p != std::string::npos) s = s.substr(p + 1);
    }
    for (const char* prefix : { "mixamorig", "armature_", "armature", "def-", "def_", "org-", "bip01", "bip001", "b_", "j_", "bone_" })
        if (s.rfind(prefix, 0) == 0 && s.size() > std::string(prefix).size()) s = s.substr(std::string(prefix).size());
    std::string out;
    for (char c : s) if (std::isalnum(static_cast<unsigned char>(c))) out += c;
    return out;
}

int Skeleton::FindBone(const std::string& name) const
{
    if (auto it = m_byName.find(name); it != m_byName.end()) return it->second;
    if (auto it = m_byLooseName.find(LooseBoneName(name)); it != m_byLooseName.end()) return it->second;
    return -1;
}

bool Skeleton::IsHumanoid() const
{
    for (HumanBone b : { HumanBone::Hips, HumanBone::Spine, HumanBone::Head,
                         HumanBone::LeftUpperArm, HumanBone::LeftLowerArm, HumanBone::LeftHand,
                         HumanBone::RightUpperArm, HumanBone::RightLowerArm, HumanBone::RightHand,
                         HumanBone::LeftUpperLeg, HumanBone::LeftLowerLeg, HumanBone::LeftFoot,
                         HumanBone::RightUpperLeg, HumanBone::RightLowerLeg, HumanBone::RightFoot })
        if (Human(b) < 0) return false;
    return true;
}

void Skeleton::DetectHumanoid()
{
    // Loose names (no side marker) per human bone, most specific first. Sided bones list the base; the side comes from
    // the marker ("left", "l" as prefix or suffix).
    struct Pattern { HumanBone left, right; std::vector<const char*> bases; };
    static const std::vector<Pattern> sided = {
        { HumanBone::LeftShoulder,  HumanBone::RightShoulder,  { "shoulder", "clavicle", "collar", "clav" } },
        { HumanBone::LeftUpperArm,  HumanBone::RightUpperArm,  { "upperarm", "arm", "uparm", "armupper" } },
        { HumanBone::LeftLowerArm,  HumanBone::RightLowerArm,  { "forearm", "lowerarm", "elbow", "armlower" } },
        { HumanBone::LeftHand,      HumanBone::RightHand,      { "hand", "wrist" } },
        { HumanBone::LeftUpperLeg,  HumanBone::RightUpperLeg,  { "upleg", "upperleg", "thigh", "legupper", "hip" } },
        { HumanBone::LeftLowerLeg,  HumanBone::RightLowerLeg,  { "leg", "lowerleg", "calf", "shin", "knee", "leglower" } },
        { HumanBone::LeftFoot,      HumanBone::RightFoot,      { "foot", "ankle" } },
        { HumanBone::LeftToes,      HumanBone::RightToes,      { "toebase", "toe", "toes", "ball" } },
    };
    struct Single { HumanBone bone; std::vector<const char*> names; };
    static const std::vector<Single> center = {
        { HumanBone::Hips,       { "hips", "pelvis", "hip" } },
        { HumanBone::Spine,      { "spine", "spine0", "spine01", "torso", "abdomen", "spinelower" } },
        { HumanBone::Chest,      { "spine1", "spine02", "chest", "spinemid", "spine001" } },
        { HumanBone::UpperChest, { "spine2", "spine03", "upperchest", "spineupper", "spine002" } },
        { HumanBone::Neck,       { "neck", "neck1", "neck01" } },
        { HumanBone::Head,       { "head" } },
    };

    for (int i = 0; i < BoneCount(); ++i) {
        const std::string loose = LooseBoneName(bones[i].name);
        for (const Single& c : center)
            for (const char* n : c.names)
                if (loose == n && m_human[static_cast<int>(c.bone)] < 0) m_human[static_cast<int>(c.bone)] = i;

        static thread_local std::vector<std::pair<char, std::string>> readings;
        SidedReadings(loose, readings);
        bool matched = false;
        for (const auto& [side, base] : readings) {
            for (const Pattern& p : sided) {
                for (const char* n : p.bases)
                    if (base == n) {
                        int& slot = m_human[static_cast<int>(side == 'l' ? p.left : p.right)];
                        if (slot < 0) slot = i;
                        matched = true;
                        break;
                    }
                if (matched) break;
            }
            if (matched) break;
        }
    }

    // Rigs without a separate "Hips" (the root of the legs and spine): the common parent of both upper legs.
    if (Human(HumanBone::Hips) < 0 && Human(HumanBone::LeftUpperLeg) >= 0 && Human(HumanBone::RightUpperLeg) >= 0) {
        const int pl = bones[Human(HumanBone::LeftUpperLeg)].parent;
        if (pl >= 0 && pl == bones[Human(HumanBone::RightUpperLeg)].parent) m_human[static_cast<int>(HumanBone::Hips)] = pl;
    }
    // "hip" can name the hips bone or an upper leg: an upper leg found as "hip" whose child is "thigh" is wrong; keep it
    // simple: an upper leg must be a descendant of the hips.
    auto isDescendant = [&](int bone, int ancestor) {
        for (int b = bone; b >= 0; b = bones[b].parent) if (b == ancestor) return true;
        return false;
    };
    const int hips = Human(HumanBone::Hips);
    for (HumanBone leg : { HumanBone::LeftUpperLeg, HumanBone::RightUpperLeg, HumanBone::Spine })
        if (hips >= 0 && Human(leg) >= 0 && (Human(leg) == hips || !isDescendant(Human(leg), hips)))
            m_human[static_cast<int>(leg)] = -1;
    // A chest that isn't under the spine is someone else's.
    if (Human(HumanBone::Chest) >= 0 && Human(HumanBone::Spine) >= 0 && !isDescendant(Human(HumanBone::Chest), Human(HumanBone::Spine)))
        m_human[static_cast<int>(HumanBone::Chest)] = -1;
}

std::vector<BoneTransform> Skeleton::RestPose() const
{
    std::vector<BoneTransform> p(bones.size());
    for (size_t i = 0; i < bones.size(); ++i) p[i] = bones[i].rest;
    return p;
}

void Skeleton::ModelMatrices(const std::vector<BoneTransform>& local, std::vector<glm::mat4>& model) const
{
    model.resize(bones.size());
    for (size_t i = 0; i < bones.size(); ++i) {
        const glm::mat4 l = (i < local.size() ? local[i] : bones[i].rest).Matrix();
        model[i] = bones[i].parent >= 0 ? model[bones[i].parent] * l : l;
    }
}

std::vector<glm::mat4> Skeleton::RestModel() const
{
    std::vector<glm::mat4> m;
    ModelMatrices(RestPose(), m);
    return m;
}

void Skeleton::Finalize()
{
    m_byName.clear();
    m_byLooseName.clear();
    for (int i = 0; i < BoneCount(); ++i) {
        m_byName.emplace(bones[i].name, i);
        m_byLooseName.emplace(LooseBoneName(bones[i].name), i);
    }
    m_human.fill(-1);
    DetectHumanoid();
}
}
