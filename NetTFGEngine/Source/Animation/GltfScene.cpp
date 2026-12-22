#include "GltfScene.hpp"
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <cstring>
#include <functional>
#include <unordered_set>

namespace Anim::Gltf
{
bool Unwrap(const uint8_t* data, size_t size, const uint8_t*& glb, size_t& glbSize)
{
    glb = data;
    glbSize = size;
    if (size < 16 || std::memcmp(data, "NTMB", 4) != 0) return true;
    uint64_t g = 0;
    std::memcpy(&g, data + 8, 8);
    if (g > size - 16) return false;
    glb = data + 16;
    glbSize = static_cast<size_t>(g);
    return true;
}

bool LoadWithoutImages(const uint8_t* data, size_t size, tinygltf::Model& model, std::string& err)
{
    const uint8_t* glb;
    size_t glbSize;
    if (!Unwrap(data, size, glb, glbSize)) { err = "malformed NTMB container"; return false; }
    tinygltf::TinyGLTF loader;
    loader.SetImageLoader([](tinygltf::Image*, const int, std::string*, std::string*, int, int, const unsigned char*, int, void*) { return true; }, nullptr);
    std::string warn;
    return loader.LoadBinaryFromMemory(&model, &err, &warn, glb, static_cast<unsigned int>(glbSize), "");
}

namespace
{
    glm::mat4 NodeLocal(const tinygltf::Node& n)
    {
        if (n.matrix.size() == 16) {
            glm::mat4 m;
            for (int i = 0; i < 16; ++i) glm::value_ptr(m)[i] = static_cast<float>(n.matrix[i]);
            return m;
        }
        glm::mat4 m(1.0f);
        if (n.translation.size() == 3) m = glm::translate(m, glm::vec3(n.translation[0], n.translation[1], n.translation[2]));
        if (n.rotation.size() == 4) m *= glm::mat4_cast(glm::quat(static_cast<float>(n.rotation[3]), static_cast<float>(n.rotation[0]),
                                                                  static_cast<float>(n.rotation[1]), static_cast<float>(n.rotation[2])));
        if (n.scale.size() == 3) m = glm::scale(m, glm::vec3(n.scale[0], n.scale[1], n.scale[2]));
        return m;
    }
}

SceneInfo Analyze(const tinygltf::Model& model)
{
    SceneInfo s;
    const size_t nodeCount = model.nodes.size();
    s.nodeBone.assign(nodeCount, -1);
    s.nodeLocal.resize(nodeCount);
    s.nodeGlobal.assign(nodeCount, glm::mat4(1.0f));
    for (size_t i = 0; i < nodeCount; ++i) s.nodeLocal[i] = NodeLocal(model.nodes[i]);

    // The scene's roots; a file without scenes: every node nobody has as a child.
    std::vector<int> roots;
    const int scene = model.defaultScene >= 0 ? model.defaultScene : 0;
    if (scene < static_cast<int>(model.scenes.size())) roots = model.scenes[scene].nodes;
    if (roots.empty()) {
        std::vector<bool> isChild(nodeCount, false);
        for (const auto& n : model.nodes) for (int c : n.children) if (c >= 0 && c < static_cast<int>(nodeCount)) isChild[c] = true;
        for (size_t i = 0; i < nodeCount; ++i) if (!isChild[i]) roots.push_back(static_cast<int>(i));
    }

    // Depth first, parents before children.
    std::unordered_set<std::string> used;
    std::function<void(int, int, const glm::mat4&)> visit = [&](int node, int parentBone, const glm::mat4& parentGlobal) {
        if (node < 0 || node >= static_cast<int>(nodeCount) || s.nodeBone[node] >= 0) return;
        const int bone = static_cast<int>(s.boneNode.size());
        s.nodeBone[node] = bone;
        s.boneNode.push_back(node);
        s.boneParent.push_back(parentBone);
        std::string name = model.nodes[node].name.empty() ? "node" + std::to_string(node) : model.nodes[node].name;
        if (!used.insert(name).second) { name += "_" + std::to_string(node); used.insert(name); }
        s.boneNames.push_back(name);
        s.nodeGlobal[node] = parentGlobal * s.nodeLocal[node];
        for (int c : model.nodes[node].children) visit(c, bone, s.nodeGlobal[node]);
    };
    for (int r : roots) visit(r, -1, glm::mat4(1.0f));

    // Morph targets, numbered mesh after mesh.
    s.morphOffsets.resize(model.meshes.size());
    s.morphCounts.resize(model.meshes.size());
    for (size_t m = 0; m < model.meshes.size(); ++m) {
        const tinygltf::Mesh& mesh = model.meshes[m];
        const int count = mesh.primitives.empty() ? 0 : static_cast<int>(mesh.primitives[0].targets.size());
        s.morphOffsets[m] = static_cast<int>(s.morphNames.size());
        s.morphCounts[m] = count;
        std::vector<std::string> names;
        if (mesh.extras.IsObject() && mesh.extras.Has("targetNames")) {
            const tinygltf::Value& tn = mesh.extras.Get("targetNames");
            for (size_t k = 0; tn.IsArray() && k < tn.ArrayLen(); ++k)
                if (tn.Get(static_cast<int>(k)).IsString()) names.push_back(tn.Get(static_cast<int>(k)).Get<std::string>());
        }
        const std::string meshName = mesh.name.empty() ? "mesh" + std::to_string(m) : mesh.name;
        for (int k = 0; k < count; ++k)
            s.morphNames.push_back(k < static_cast<int>(names.size()) && !names[k].empty() ? names[k] : meshName + "_" + std::to_string(k));
    }

    s.deformable = !model.skins.empty() || !model.animations.empty() || !s.morphNames.empty();
    return s;
}

std::vector<float> ReadFloats(const tinygltf::Model& model, int accessor, int& components)
{
    std::vector<float> out;
    components = 0;
    if (accessor < 0 || accessor >= static_cast<int>(model.accessors.size())) return out;
    const tinygltf::Accessor& acc = model.accessors[accessor];
    components = tinygltf::GetNumComponentsInType(static_cast<uint32_t>(acc.type));
    if (components <= 0) { components = 0; return out; }
    out.assign(acc.count * static_cast<size_t>(components), 0.0f);
    if (acc.bufferView < 0) return out;   // all zeros (sparse-only accessors are not supported)
    const tinygltf::BufferView& view = model.bufferViews[acc.bufferView];
    const tinygltf::Buffer& buf = model.buffers[view.buffer];
    const size_t compSize = static_cast<size_t>(tinygltf::GetComponentSizeInBytes(static_cast<uint32_t>(acc.componentType)));
    const size_t stride = view.byteStride ? view.byteStride : compSize * components;
    const uint8_t* base = buf.data.data() + view.byteOffset + acc.byteOffset;
    const size_t end = view.byteOffset + acc.byteOffset + (acc.count ? (acc.count - 1) * stride + compSize * components : 0);
    if (end > buf.data.size()) { out.clear(); components = 0; return out; }
    for (size_t i = 0; i < acc.count; ++i) {
        const uint8_t* e = base + i * stride;
        for (int c = 0; c < components; ++c) {
            const uint8_t* p = e + c * compSize;
            float v = 0.0f;
            switch (acc.componentType) {
            case TINYGLTF_COMPONENT_TYPE_FLOAT:          { float f; std::memcpy(&f, p, 4); v = f; break; }
            case TINYGLTF_COMPONENT_TYPE_BYTE:           { int8_t x; std::memcpy(&x, p, 1); v = acc.normalized ? std::max(x / 127.0f, -1.0f) : x; break; }
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  { uint8_t x = *p; v = acc.normalized ? x / 255.0f : x; break; }
            case TINYGLTF_COMPONENT_TYPE_SHORT:          { int16_t x; std::memcpy(&x, p, 2); v = acc.normalized ? std::max(x / 32767.0f, -1.0f) : x; break; }
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: { uint16_t x; std::memcpy(&x, p, 2); v = acc.normalized ? x / 65535.0f : x; break; }
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:   { uint32_t x; std::memcpy(&x, p, 4); v = static_cast<float>(x); break; }
            default: break;
            }
            out[i * components + c] = v;
        }
    }
    return out;
}
}
