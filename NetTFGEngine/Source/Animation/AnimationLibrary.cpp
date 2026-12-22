#include "AnimationLibrary.hpp"
#include "GltfScene.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include <nlohmann/json.hpp>
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include <limits>
#include <mutex>
#include <unordered_map>

// .anim.json, clips written by hand or by a tool:
//   { "clips": [ {                              (or the one clip object itself)
//       "name": "bob", "loop": true, "duration": 1.0,           (duration: the last key if left out)
//       "curves": [ { "property": "position.y", "interpolation": "linear" | "step" | "cubic",
//                     "keys": [ [0, 0], [0.5, 1], [1, 0] ] } ],  (cubic: [t, value, inTangent, outTangent])
//       "frames": [ [0, 0], [0.1, 1], [0.2, 2] ],              (sprite frame index from that time on)
//       "bones": [ { "bone": "Head", "interpolation": "linear",
//                    "translation": [ [t, [x, y, z]] ], "rotation": [ [t, [x, y, z, w]] ],
//                    "rotationEuler": [ [t, [xDeg, yDeg, zDeg]] ], "scale": [ [t, [x, y, z]] ] } ],
//       "events": [ { "time": 0.5, "name": "step", "string": "", "float": 0, "int": 0 } ]
//   } ] }

namespace Anim
{
using json = nlohmann::json;

ClipPtr AnimationSet::FindClip(const std::string& name) const
{
    for (const ClipPtr& c : clips) if (c && c->name == name) return c;
    return nullptr;
}

namespace Library
{
namespace
{
    std::mutex g_mutex;
    std::unordered_map<std::string, std::weak_ptr<const AnimationSet>> g_cache;
    std::unordered_map<std::string, AnimationSetPtr> g_provided;
    std::unordered_map<std::string, std::vector<std::pair<HumanBone, std::string>>> g_humanMaps;

    bool EndsWith(const std::string& s, const char* suffix)
    {
        const std::string x(suffix);
        if (s.size() < x.size()) return false;
        std::string tail = s.substr(s.size() - x.size());
        std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return tail == x;
    }

    Interpolation ParseInterpolation(const std::string& s)
    {
        if (s == "STEP" || s == "step") return Interpolation::Step;
        if (s == "CUBICSPLINE" || s == "cubic" || s == "cubicspline") return Interpolation::CubicSpline;
        return Interpolation::Linear;
    }
}

AnimationSetPtr FromGltf(const uint8_t* data, size_t size, const std::string& name)
{
    tinygltf::Model model;
    std::string err;
    if (!Gltf::LoadWithoutImages(data, size, model, err)) {
        Debug::Error("Animation") << name << ": " << err << "\n";
        return nullptr;
    }
    const Gltf::SceneInfo info = Gltf::Analyze(model);

    auto set = std::make_shared<AnimationSet>();
    set->source = name;
    set->morphNames = info.morphNames;

    auto skeleton = std::make_shared<Skeleton>();
    for (size_t b = 0; b < info.boneNode.size(); ++b) {
        Skeleton::Bone bone;
        bone.name = info.boneNames[b];
        bone.parent = info.boneParent[b];
        bone.rest = Decompose(info.nodeLocal[info.boneNode[b]]);
        skeleton->bones.push_back(bone);
    }
    skeleton->Finalize();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto it = g_humanMaps.find(name); it != g_humanMaps.end())
            for (const auto& [h, bone] : it->second) {
                const int b = skeleton->FindBone(bone);
                if (b >= 0) skeleton->SetHumanBone(h, b);
                else Debug::Warning("Animation") << name << ": humanoid " << HumanBoneName(h) << " -> no bone '" << bone << "'\n";
            }
    }
    set->skeleton = skeleton;

    for (size_t a = 0; a < model.animations.size(); ++a) {
        const tinygltf::Animation& anim = model.animations[a];
        auto clip = std::make_shared<AnimationClip>();
        clip->name = anim.name.empty() ? "Animation" + std::to_string(a) : anim.name;
        clip->sourceSkeleton = skeleton;
        clip->morphOffsets = info.morphOffsets;
        clip->morphNames = info.morphNames;
        std::unordered_map<int, size_t> trackOfBone;

        for (const tinygltf::AnimationChannel& ch : anim.channels) {
            if (ch.sampler < 0 || ch.sampler >= static_cast<int>(anim.samplers.size())) continue;
            const tinygltf::AnimationSampler& smp = anim.samplers[ch.sampler];
            int inC = 0, outC = 0;
            std::vector<float> times = Gltf::ReadFloats(model, smp.input, inC);
            std::vector<float> values = Gltf::ReadFloats(model, smp.output, outC);
            if (inC != 1 || times.empty() || values.empty()) continue;
            const Interpolation interp = ParseInterpolation(smp.interpolation);
            const int node = ch.target_node;
            if (node < 0 || node >= static_cast<int>(info.nodeBone.size())) continue;

            if (ch.target_path == "weights") {
                const int mesh = model.nodes[node].mesh;
                if (mesh < 0 || mesh >= static_cast<int>(info.morphCounts.size()) || info.morphCounts[mesh] == 0) continue;
                WeightsTrack w;
                w.mesh = mesh;
                w.count = info.morphCounts[mesh];
                w.times = std::move(times);
                w.values = std::move(values);
                w.interpolation = interp;
                clip->morphs.push_back(std::move(w));
                continue;
            }

            const int bone = info.nodeBone[node];
            if (bone < 0) continue;
            auto it = trackOfBone.find(bone);
            if (it == trackOfBone.end()) {
                BoneTrack t;
                t.bone = info.boneNames[bone];
                clip->bones.push_back(std::move(t));
                it = trackOfBone.emplace(bone, clip->bones.size() - 1).first;
            }
            BoneTrack& track = clip->bones[it->second];
            const size_t keys = values.size() / static_cast<size_t>(std::max(outC, 1));
            if (ch.target_path == "translation" || ch.target_path == "scale") {
                if (outC != 3) continue;
                Track<glm::vec3>& t = ch.target_path == "translation" ? track.translation : track.scale;
                t.times = times;
                t.interpolation = interp;
                for (size_t k = 0; k < keys; ++k) t.values.emplace_back(values[k * 3], values[k * 3 + 1], values[k * 3 + 2]);
            }
            else if (ch.target_path == "rotation") {
                if (outC != 4) continue;
                track.rotation.times = times;
                track.rotation.interpolation = interp;
                for (size_t k = 0; k < keys; ++k)
                    track.rotation.values.emplace_back(values[k * 4 + 3], values[k * 4], values[k * 4 + 1], values[k * 4 + 2]);
                // Neighbouring keys on the same hemisphere, so linear interpolation takes the short way.
                if (interp != Interpolation::CubicSpline)
                    for (size_t k = 1; k < track.rotation.values.size(); ++k)
                        if (glm::dot(track.rotation.values[k - 1], track.rotation.values[k]) < 0.0f) track.rotation.values[k] = -track.rotation.values[k];
            }
        }

        // Clips that start later than 0 (exported from a timeline): shifted to start at 0.
        float start = std::numeric_limits<float>::max();
        auto first = [&](const std::vector<float>& t) { if (!t.empty()) start = std::min(start, t.front()); };
        for (const BoneTrack& b : clip->bones) { first(b.translation.times); first(b.rotation.times); first(b.scale.times); }
        for (const WeightsTrack& w : clip->morphs) first(w.times);
        if (start > 0.0f && start != std::numeric_limits<float>::max()) {
            auto shift = [&](std::vector<float>& t) { for (float& x : t) x -= start; };
            for (BoneTrack& b : clip->bones) { shift(b.translation.times); shift(b.rotation.times); shift(b.scale.times); }
            for (WeightsTrack& w : clip->morphs) shift(w.times);
        }
        clip->ComputeDuration();
        set->clips.push_back(clip);
    }
    return set;
}

AnimationSetPtr FromAseprite(const uint8_t* data, size_t size, const std::string& name)
{
    std::string err;
    std::shared_ptr<SpriteSheetData> sheet = SpriteSheetData::Parse(data, size, err);
    if (!sheet) {
        Debug::Error("Animation") << name << ": " << err << "\n";
        return nullptr;
    }
    if (!err.empty()) Debug::Warning("Animation") << name << ": " << err << "\n";
    auto set = std::make_shared<AnimationSet>();
    set->source = name;
    set->sheet = sheet;
    set->clips = sheet->MakeClips();
    return set;
}

AnimationSetPtr FromAnimJson(const uint8_t* data, size_t size, const std::string& name)
{
    json j = json::parse(data, data + size, nullptr, false);
    if (j.is_discarded()) {
        Debug::Error("Animation") << name << ": not valid JSON\n";
        return nullptr;
    }
    auto set = std::make_shared<AnimationSet>();
    set->source = name;
    std::vector<json> clipsJson;
    if (j.is_object() && j.contains("clips") && j["clips"].is_array()) for (const json& c : j["clips"]) clipsJson.push_back(c);
    else if (j.is_object()) clipsJson.push_back(j);

    auto vec3Of = [](const json& v) { return v.is_array() && v.size() >= 3 ? glm::vec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>()) : glm::vec3(0.0f); };
    for (const json& cj : clipsJson) {
        auto clip = std::make_shared<AnimationClip>();
        clip->name = cj.value("name", "");
        clip->loop = cj.value("loop", true);
        clip->duration = cj.value("duration", 0.0f);
        if (cj.contains("curves"))
            for (const json& c : cj["curves"]) {
                FloatCurve curve;
                curve.property = c.value("property", "");
                curve.track.interpolation = ParseInterpolation(c.value("interpolation", "linear"));
                if (!c.contains("keys")) continue;
                for (const json& k : c["keys"]) {
                    if (!k.is_array() || k.size() < 2) continue;
                    curve.track.times.push_back(k[0].get<float>());
                    if (curve.track.interpolation == Interpolation::CubicSpline) {
                        curve.track.values.push_back(k.size() > 2 ? k[2].get<float>() : 0.0f);   // in
                        curve.track.values.push_back(k[1].get<float>());
                        curve.track.values.push_back(k.size() > 3 ? k[3].get<float>() : 0.0f);  // out
                    }
                    else curve.track.values.push_back(k[1].is_boolean() ? (k[1].get<bool>() ? 1.0f : 0.0f) : k[1].get<float>());
                }
                clip->curves.push_back(std::move(curve));
            }
        if (cj.contains("frames"))
            for (const json& k : cj["frames"]) {
                if (!k.is_array() || k.size() < 2) continue;
                clip->frames.times.push_back(k[0].get<float>());
                clip->frames.values.push_back(k[1].get<int>());
            }
        clip->frames.interpolation = Interpolation::Step;
        if (cj.contains("bones"))
            for (const json& b : cj["bones"]) {
                BoneTrack t;
                t.bone = b.value("bone", "");
                const Interpolation interp = ParseInterpolation(b.value("interpolation", "linear"));
                auto vecTrack = [&](const char* key, Track<glm::vec3>& out) {
                    if (!b.contains(key)) return;
                    out.interpolation = interp == Interpolation::CubicSpline ? Interpolation::Linear : interp;
                    for (const json& k : b[key]) { out.times.push_back(k[0].get<float>()); out.values.push_back(vec3Of(k[1])); }
                };
                vecTrack("translation", t.translation);
                vecTrack("scale", t.scale);
                t.rotation.interpolation = interp == Interpolation::CubicSpline ? Interpolation::Linear : interp;
                if (b.contains("rotation"))
                    for (const json& k : b["rotation"]) {
                        const json& q = k[1];
                        t.rotation.times.push_back(k[0].get<float>());
                        t.rotation.values.emplace_back(q[3].get<float>(), q[0].get<float>(), q[1].get<float>(), q[2].get<float>());
                    }
                else if (b.contains("rotationEuler"))
                    for (const json& k : b["rotationEuler"]) {
                        t.rotation.times.push_back(k[0].get<float>());
                        t.rotation.values.push_back(glm::quat(glm::radians(vec3Of(k[1]))));
                    }
                clip->bones.push_back(std::move(t));
            }
        if (cj.contains("events"))
            for (const json& e : cj["events"]) {
                AnimationEvent ev;
                ev.time = e.value("time", 0.0f);
                ev.name = e.value("name", "");
                ev.stringValue = e.value("string", "");
                ev.floatValue = e.value("float", 0.0f);
                ev.intValue = e.value("int", 0);
                clip->events.push_back(ev);
            }
        clip->SortEvents();
        clip->ComputeDuration();
        set->clips.push_back(clip);
    }
    return set;
}

AnimationSetPtr Set(const std::string& file)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto it = g_provided.find(file); it != g_provided.end()) return it->second;
        if (auto it = g_cache.find(file); it != g_cache.end())
            if (AnimationSetPtr s = it->second.lock()) return s;
    }

    // The file's bytes, not kept by the AssetManager: the set holds what it needs, and is freed with its last user.
    auto blob = AssetManager::instance().loadAsset<BlobData>(file);
    if (!blob || !blob->bytes || blob->bytes->empty()) {
        Debug::Error("Animation") << "'" << file << "' not found; is it listed in the scene's .ntfg?\n";
        if (blob) AssetManager::instance().unloadAsset<BlobData>(file);
        return nullptr;
    }
    const std::shared_ptr<const std::vector<uint8_t>> bytes = blob->bytes;
    AssetManager::instance().unloadAsset<BlobData>(file);

    AnimationSetPtr set;
    if (EndsWith(file, ".glb") || EndsWith(file, ".gltf")) set = FromGltf(bytes->data(), bytes->size(), file);
    else if (EndsWith(file, ".anim.json")) set = FromAnimJson(bytes->data(), bytes->size(), file);
    else if (EndsWith(file, ".json")) set = FromAseprite(bytes->data(), bytes->size(), file);
    else Debug::Error("Animation") << "'" << file << "': unknown kind (.glb, .json from Aseprite or .anim.json)\n";
    if (!set) return nullptr;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (auto it = g_cache.find(file); it != g_cache.end())
        if (AnimationSetPtr other = it->second.lock()) return other;   // another thread got there first
    g_cache[file] = set;
    return set;
}

ClipPtr Clip(const std::string& reference)
{
    const size_t hash = reference.find('#');
    const std::string file = hash == std::string::npos ? reference : reference.substr(0, hash);
    AnimationSetPtr set = Set(file);
    if (!set) return nullptr;
    if (hash == std::string::npos) {
        // The first clip; for a sprite sheet the first is "" (every frame).
        if (!set->clips.empty()) return set->clips.front();
        Debug::Error("Animation") << "'" << file << "' has no clips\n";
        return nullptr;
    }
    const std::string name = reference.substr(hash + 1);
    if (ClipPtr c = set->FindClip(name)) return c;
    Debug::Error("Animation") << "'" << file << "' has no clip '" << name << "'\n";
    return nullptr;
}

void MapHumanBones(const std::string& file, const std::vector<std::pair<HumanBone, std::string>>& bones)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_humanMaps[file] = bones;
    g_cache.erase(file);   // loaded again (with the map) by the next user
}

void Provide(const std::string& file, AnimationSetPtr set)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_provided[file] = std::move(set);
}

void Forget(const std::string& file)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_provided.erase(file);
    g_cache.erase(file);
}
}
}
