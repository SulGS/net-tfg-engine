#pragma once
// DEFORMABLE MESHES: what a MeshBuffer keeps to be skinned and morphed every frame (see RenderSystem::SkinningPass).
//
// A glb with skins, morph targets or animations is loaded as one: every primitive of every node in its scene, with
//   - skinned primitives: their JOINTS_0 / WEIGHTS_0, the joints named after the skeleton's bones (node names);
//   - other primitives: bound whole to their own node (weight 1), their vertices placed by the node's rest transform,
//     so a node animation (a rigid part) moves them too;
//   - morph targets: per vertex, the targets that move it (sparse), numbered like the skeleton's morph names.
// The vertices as loaded are the bind (rest) pose: drawn as they are without a SkeletonComponent.
// Each frame a compute pass applies the morph weights and the joint matrices (bone model matrix * inverse bind) into a
// buffer per Mesh, which every pass then draws instead of the shared one. Without compute shaders the same runs on the CPU.

#include "Render/RenderIncludes.hpp"
#include <glm/glm.hpp>
#include <cstdint>
#include <string>
#include <vector>

struct MeshDeformData {
    uint32_t                 vertexCount = 0;
    std::vector<std::string> jointNames;        // bone names
    std::vector<glm::mat4>   inverseBind;       // per joint
    std::vector<glm::vec3>   jointBindPosition; // where each joint is in the rest pose (inverse of inverseBind)
    std::vector<float>       jointRadius;       // farthest vertex it moves, from it, in the rest pose (bounds)
    uint32_t                 morphCount = 0;
    std::vector<std::string> morphNames;
    float                    maxMorphOffset = 0.0f;   // largest morph displacement of any vertex (bounds)
    bool                     skinned = false;    // has joints (else morphs only)

    // GPU (render thread): per vertex 2 words of joint indices (4 x 16 bit) + 4 float weights; per vertex the first
    // morph entry (vertexCount + 1); entries of 10 words: target index, position, normal and tangent deltas.
    rhi::Buffer skinBuffer, morphStartBuffer, morphDataBuffer;

    // CPU copies, kept only where there is no compute: the CPU skins from them.
    std::vector<float>    cpuBase;       // 12 floats per vertex (the Vertex layout)
    std::vector<uint32_t> cpuSkin;       // 6 words per vertex
    std::vector<uint32_t> cpuMorphStart;
    std::vector<float>    cpuMorphData;  // 10 per entry (the first is the target index's bits)
};
