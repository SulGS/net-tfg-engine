#pragma once
// What the mesh loader (MeshBufferLoader.hpp) and the animation loader (AnimationSet.cpp) must agree on about a glTF:
// which node is which bone, their names, the rest transforms, and how the morph targets of all meshes are numbered.
//
// Include only from .cpp files and from MeshBufferLoader.hpp: tiny_gltf.h must come after NetTFG_Engine.hpp's
// TINYGLTF_IMPLEMENTATION in the translation unit that has it.

// Not again in the translation unit that already has it: its implementation half has no include guard of its own.
// The same options as NetTFG_Engine.hpp, where the implementation is compiled (the inline parts must agree).
#ifndef TINY_GLTF_H_
#ifndef TINYGLTF_NO_STB_IMAGE_WRITE
#define TINYGLTF_NO_STB_IMAGE_WRITE
#endif
#include <tiny_gltf.h>
#endif
#include <glm/glm.hpp>
#include <cstdint>
#include <string>
#include <vector>

namespace Anim::Gltf
{
    // The glb inside an engine container ("NTMB", see AssetsPackager.py), or the data itself. False if it's a container
    // that doesn't add up.
    bool Unwrap(const uint8_t* data, size_t size, const uint8_t*& glb, size_t& glbSize);

    // Parses a glb without decoding its images (animation and skin data don't need them).
    bool LoadWithoutImages(const uint8_t* data, size_t size, tinygltf::Model& model, std::string& err);

    struct SceneInfo {
        // Every node of the default scene is a bone, in this order (parents first). bone index -> node, node -> bone.
        std::vector<int>         boneNode;
        std::vector<int>         nodeBone;      // -1: not in the scene
        std::vector<int>         boneParent;
        std::vector<std::string> boneNames;     // node names, made unique
        std::vector<glm::mat4>   nodeLocal;     // per node
        std::vector<glm::mat4>   nodeGlobal;    // per node, rest
        // Morph targets of all meshes in one list: mesh m's start at morphOffsets[m].
        std::vector<int>         morphOffsets;
        std::vector<int>         morphCounts;
        std::vector<std::string> morphNames;
        // Has skins, morph targets or animations: its meshes are drawn deformed (skinned) instead of as one rigid piece.
        bool                     deformable = false;
    };
    SceneInfo Analyze(const tinygltf::Model& model);

    // An accessor as floats (normalized integers to 0..1 / -1..1), `components` per element.
    std::vector<float> ReadFloats(const tinygltf::Model& model, int accessor, int& components);
}
