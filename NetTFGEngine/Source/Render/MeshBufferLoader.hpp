#pragma once

// glTF -> MeshBuffer in two phases, so the slow CPU half can run off the render thread (AssetManager::prefetch):
//   PrepareMeshBuffer: parse the .glb (tinygltf decodes the embedded PNG/JPG with stb_image), build the vertex/index
//                      arrays and tangents, and every texture's upload data (RGBA padding, the baseMip downsample and,
//                      for compressed textures, the CPU mip chain). Any thread, no GPU.
//   FinishMeshBuffer:  create the GPU buffers and textures from that (RHI). Render thread only.
// Included from NetTFG_Engine.hpp after tiny_gltf.h (which carries TINYGLTF_IMPLEMENTATION there).

#include <vector>
#include <unordered_map>
#include <cstdint>
#include <string>
#include <glm/glm.hpp>

#include "Render/RenderIncludes.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Render/Render pipeline/RenderSettings.hpp"
#include "Render/MeshSurfaces.hpp"
#include "Render/Render pipeline/MaterialFactors.hpp"
#include "Render/MeshDeform.hpp"
#include "Animation/GltfScene.hpp"
#include <memory>
#include <map>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

struct PreparedTexture {
    int width = 0;
    int height = 0;
    rhi::Format format = rhi::Format::RGBA8;
    rhi::PixelFormat uploadFormat = rhi::PixelFormat::RGBA8;
    bool isNormalMap = false;
    bool compressed = false;                    // true: every level is in `levels`; false: level 0 + GenerateMips
    bool precompressed = false;                 // `levels` are BC7 blocks from the packager: uploaded as they are
    std::vector<std::vector<uint8_t>> levels;   // level 0 first
};

struct PreparedSubMesh {
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
    int diffuseTex = -1;    // indices into PreparedMesh::textures, -1 = none
    int normalTex = -1;
    int mrTex = -1;
    int occlusionTex = -1;
    int emissiveTex = -1;
    MaterialFactors::Block factors;   // engine default (no material) unless the primitive has one, see PrepareMeshBuffer
};

struct PreparedMesh {
    bool ok = false;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<PreparedSubMesh> subMeshes;
    std::vector<PreparedTexture> textures;
    glm::vec3 boundsCenter{ 0.0f }; // see MeshBuffer::boundsRadius
    float     boundsRadius = -1.0f;
    std::shared_ptr<MeshDeformData> deform;   // deformable glbs (MeshDeform.hpp): CPU half filled here
};

namespace MeshBufferLoader
{
    inline float ToLinear(uint8_t v) { const float f = v / 255.0f; return f * f; }
    inline uint8_t ToSRGB(float v) { return static_cast<uint8_t>(sqrtf(glm::clamp(v, 0.0f, 1.0f)) * 255.0f + 0.5f); }

    inline PreparedTexture PrepareTexture(const tinygltf::Image& img, bool sRGB, bool isNormalMap, int baseMip, bool useCompression)
    {
        PreparedTexture out;
        out.isNormalMap = isNormalMap;
        out.compressed = useCompression;

        if (useCompression) {
            // BC7/BPTC: the driver compresses at upload time (TextureDesc::compressOnUpload; a backend that can't keeps
            // it uncompressed)
            out.format = sRGB ? rhi::Format::BC7_SRGB : rhi::Format::BC7;
            out.uploadFormat = rhi::PixelFormat::RGBA8; // BC7 requires RGBA input
        }
        else if (img.component == 4) {
            out.format = sRGB ? rhi::Format::SRGB8_A8 : rhi::Format::RGBA8;
            out.uploadFormat = rhi::PixelFormat::RGBA8;
        }
        else {
            out.format = sRGB ? rhi::Format::SRGB8 : rhi::Format::RGB8;
            out.uploadFormat = rhi::PixelFormat::RGB8;
        }

        // If compression is on or the source is RGB, pad to RGBA (BC7 always needs 4 channels).
        std::vector<uint8_t> paddedRGBA;
        const uint8_t* uploadData = img.image.data();
        if ((useCompression || out.uploadFormat == rhi::PixelFormat::RGBA8) && img.component == 3) {
            paddedRGBA.resize(static_cast<size_t>(img.width) * img.height * 4);
            for (int i = 0; i < img.width * img.height; ++i) {
                paddedRGBA[i * 4 + 0] = img.image[i * 3 + 0];
                paddedRGBA[i * 4 + 1] = img.image[i * 3 + 1];
                paddedRGBA[i * 4 + 2] = img.image[i * 3 + 2];
                paddedRGBA[i * 4 + 3] = 255;
            }
            uploadData = paddedRGBA.data();
        }

        const int components = (out.uploadFormat == rhi::PixelFormat::RGBA8) ? 4 : 3;
        int uploadW = img.width;
        int uploadH = img.height;

        // Resolution reduction: box-filter downsample on CPU by skipping `baseMip` mip levels.
        std::vector<uint8_t> level0;
        if (baseMip > 0) {
            uploadW = std::max(1, img.width >> baseMip);
            uploadH = std::max(1, img.height >> baseMip);
            const int scale = 1 << baseMip;
            const int sampleArea = scale * scale;
            level0.resize(static_cast<size_t>(uploadW) * uploadH * components);

            for (int y = 0; y < uploadH; ++y)
                for (int x = 0; x < uploadW; ++x)
                    for (int c = 0; c < components; ++c) {
                        const bool doGamma = sRGB && c != 3;
                        if (doGamma) {
                            float sum = 0.0f;
                            for (int dy = 0; dy < scale; ++dy)
                                for (int dx = 0; dx < scale; ++dx) {
                                    const int sx = std::min(x * scale + dx, img.width - 1);
                                    const int sy = std::min(y * scale + dy, img.height - 1);
                                    sum += ToLinear(uploadData[(static_cast<size_t>(sy) * img.width + sx) * components + c]);
                                }
                            level0[(static_cast<size_t>(y) * uploadW + x) * components + c] = ToSRGB(sum / sampleArea);
                        }
                        else {
                            uint32_t sum = 0;
                            for (int dy = 0; dy < scale; ++dy)
                                for (int dx = 0; dx < scale; ++dx) {
                                    const int sx = std::min(x * scale + dx, img.width - 1);
                                    const int sy = std::min(y * scale + dy, img.height - 1);
                                    sum += uploadData[(static_cast<size_t>(sy) * img.width + sx) * components + c];
                                }
                            level0[(static_cast<size_t>(y) * uploadW + x) * components + c] = static_cast<uint8_t>(sum / sampleArea);
                        }
                    }
        }
        else {
            level0.assign(uploadData, uploadData + static_cast<size_t>(uploadW) * uploadH * components);
        }

        out.width = uploadW;
        out.height = uploadH;
        out.levels.push_back(std::move(level0));

        if (useCompression) {
            // BC7 is not color-renderable, so generating its mips on the GPU is INVALID_OPERATION per spec; drivers that accept
            // it decompress/recompress internally, and the Radeon 520's 21.19 driver crashed inside itself in the first
            // draw after a match's textures were freed. Build the chain on the CPU (2x2 box, gamma-aware for sRGB
            // colour) and let the driver compress each level instead.
            int w = uploadW, h = uploadH;
            while (w > 1 || h > 1) {
                const std::vector<uint8_t>& prev = out.levels.back();
                const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
                std::vector<uint8_t> next(static_cast<size_t>(nw) * nh * 4);
                for (int y = 0; y < nh; ++y)
                    for (int x = 0; x < nw; ++x)
                        for (int c = 0; c < 4; ++c) {
                            const int x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1);
                            const int y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
                            const uint8_t s[4] = {
                                prev[(static_cast<size_t>(y0) * w + x0) * 4 + c], prev[(static_cast<size_t>(y0) * w + x1) * 4 + c],
                                prev[(static_cast<size_t>(y1) * w + x0) * 4 + c], prev[(static_cast<size_t>(y1) * w + x1) * 4 + c] };
                            uint8_t v;
                            if (sRGB && c != 3)
                                v = ToSRGB((ToLinear(s[0]) + ToLinear(s[1]) + ToLinear(s[2]) + ToLinear(s[3])) * 0.25f);
                            else
                                v = static_cast<uint8_t>((s[0] + s[1] + s[2] + s[3] + 2) / 4);
                            next[(static_cast<size_t>(y) * nw + x) * 4 + c] = v;
                        }
                out.levels.push_back(std::move(next));
                w = nw;
                h = nh;
            }
        }

        return out;
    }

    // One image of an NTMB container (see AssetsPackager.py): its BC7 mip chain, pointing into the asset's bytes.
    struct PrecompressedImage {
        int sourceWidth = 0, sourceHeight = 0;    // the image in the glb, before the packager's size cap
        std::vector<std::pair<const uint8_t*, uint32_t>> levels;   // level 0 = largest stored, down to 1x1
    };

    // "NTMB" container: the glb plus its images BC7-encoded offline. False (and glb = the whole asset) for a plain glb
    // or a malformed container.
    inline bool ParseNTMB(const uint8_t* data, size_t size, const uint8_t*& glb, size_t& glbSize,
        std::unordered_map<int, PrecompressedImage>& images)
    {
        glb = data;
        glbSize = size;
        images.clear();
        if (size < 16 || std::memcmp(data, "NTMB", 4) != 0) return false;

        size_t off = 4;
        auto readU32 = [&](uint32_t& v) { if (off + 4 > size) return false; std::memcpy(&v, data + off, 4); off += 4; return true; };
        uint32_t version = 0;
        uint64_t gSize = 0;
        if (!readU32(version) || version != 1 || off + 8 > size) return false;
        std::memcpy(&gSize, data + off, 8);
        off += 8;
        if (gSize > size - off) return false;
        const uint8_t* g = data + off;
        off += static_cast<size_t>(gSize);

        uint32_t count = 0;
        if (!readU32(count)) return false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t index = 0, sw = 0, sh = 0, levels = 0;
            if (!readU32(index) || !readU32(sw) || !readU32(sh) || !readU32(levels) || levels == 0 || levels > 32)
                return false;
            PrecompressedImage img;
            img.sourceWidth = static_cast<int>(sw);
            img.sourceHeight = static_cast<int>(sh);
            for (uint32_t l = 0; l < levels; ++l) {
                uint32_t bytes = 0;
                if (!readU32(bytes) || bytes > size - off) return false;
                img.levels.emplace_back(data + off, bytes);
                off += bytes;
            }
            images[static_cast<int>(index)] = std::move(img);
        }

        glb = g;
        glbSize = static_cast<size_t>(gSize);
        return true;
    }

    // BC7 bytes of a w x h level.
    inline size_t BC7LevelSize(int w, int h) { return static_cast<size_t>((w + 3) / 4) * ((h + 3) / 4) * 16; }

    // The packager's BC7 chain as a PreparedTexture, skipping levels for the base-mip setting. baseMip counts from the
    // source image (as in PrepareTexture), and the stored chain may already start smaller (size cap). Empty (width 0)
    // if the data doesn't add up.
    inline PreparedTexture PreparePrecompressedTexture(const PrecompressedImage& img, bool sRGB, bool isNormalMap, int baseMip)
    {
        PreparedTexture out;
        out.isNormalMap = isNormalMap;
        out.compressed = true;
        out.precompressed = true;
        out.format = sRGB ? rhi::Format::BC7_SRGB : rhi::Format::BC7;
        out.uploadFormat = rhi::PixelFormat::RGBA8;

        // Level 0's size, from the source and the number of levels (the chain always ends at 1x1).
        int w = img.sourceWidth, h = img.sourceHeight, reduction = 0;
        auto chainLength = [](int cw, int ch) { int n = 1; while (cw > 1 || ch > 1) { cw = std::max(1, cw / 2); ch = std::max(1, ch / 2); ++n; } return n; };
        while (chainLength(w, h) > static_cast<int>(img.levels.size()) && (w > 1 || h > 1)) {
            w = std::max(1, w / 2);
            h = std::max(1, h / 2);
            ++reduction;
        }

        const int skip = std::clamp(baseMip - reduction, 0, static_cast<int>(img.levels.size()) - 1);
        for (int i = 0; i < skip; ++i) { w = std::max(1, w / 2); h = std::max(1, h / 2); }
        out.width = w;
        out.height = h;

        int lw = w, lh = h;
        for (size_t l = static_cast<size_t>(skip); l < img.levels.size(); ++l) {
            if (img.levels[l].second != BC7LevelSize(lw, lh)) {
                Debug::Error("GLTF") << "Precompressed texture level " << l << " has " << img.levels[l].second
                    << " bytes, expected " << BC7LevelSize(lw, lh) << " for " << lw << "x" << lh << "\n";
                return PreparedTexture{};
            }
            out.levels.emplace_back(img.levels[l].first, img.levels[l].first + img.levels[l].second);
            lw = std::max(1, lw / 2);
            lh = std::max(1, lh / 2);
        }
        return out;
    }

    // A deformable glb (MeshDeform.hpp): every primitive of every node in the scene, with its skin (or its node as the one
    // joint) and morph targets. `addPrimitive` appends the primitive's geometry and submesh as for a static mesh.
    template <typename AddPrimitive>
    void PrepareDeformable(const tinygltf::Model& model, const Anim::Gltf::SceneInfo& scene, PreparedMesh& out,
        AddPrimitive& addPrimitive)
    {
        auto deform = std::make_shared<MeshDeformData>();
        std::vector<glm::uvec4> joints;     // per vertex, global joint indices
        std::vector<glm::vec4>  weights;
        // Morph entries per vertex: (vertex, target, dpos, dnormal, dtangent).
        struct MorphEntry { uint32_t vertex; uint32_t target; glm::vec3 dp, dn, dt; };
        std::vector<MorphEntry> morphs;

        // Global joints: one per (skin, joint) and one per rigid node.
        std::map<std::pair<int, int>, uint32_t> jointOf;
        auto addJoint = [&](int skin, int index, const std::string& bone, const glm::mat4& ibm) -> uint32_t {
            auto it = jointOf.find({ skin, index });
            if (it != jointOf.end()) return it->second;
            const uint32_t j = static_cast<uint32_t>(deform->jointNames.size());
            deform->jointNames.push_back(bone);
            deform->inverseBind.push_back(ibm);
            jointOf.emplace(std::make_pair(skin, index), j);
            return j;
        };

        for (size_t bone = 0; bone < scene.boneNode.size(); ++bone) {
            const int nodeIndex = scene.boneNode[bone];
            const tinygltf::Node& node = model.nodes[nodeIndex];
            if (node.mesh < 0 || node.mesh >= static_cast<int>(model.meshes.size())) continue;
            const tinygltf::Mesh& mesh = model.meshes[node.mesh];
            const bool skinned = node.skin >= 0 && node.skin < static_cast<int>(model.skins.size());
            const glm::mat4 global = scene.nodeGlobal[nodeIndex];
            const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(global)));

            // Joint list of this node's skin (global indices), or the node itself.
            std::vector<uint32_t> skinJoints;
            if (skinned) {
                const tinygltf::Skin& skin = model.skins[node.skin];
                int comps = 0;
                const std::vector<float> ibm = Anim::Gltf::ReadFloats(model, skin.inverseBindMatrices, comps);
                for (size_t j = 0; j < skin.joints.size(); ++j) {
                    glm::mat4 m(1.0f);
                    if (comps == 16 && (j + 1) * 16 <= ibm.size())
                        for (int k = 0; k < 16; ++k) glm::value_ptr(m)[k] = ibm[j * 16 + k];
                    const int jn = skin.joints[j];
                    const int jb = jn >= 0 && jn < static_cast<int>(scene.nodeBone.size()) ? scene.nodeBone[jn] : -1;
                    skinJoints.push_back(addJoint(node.skin, static_cast<int>(j), jb >= 0 ? scene.boneNames[jb] : std::string(), m));
                }
                deform->skinned = true;
            }
            else {
                skinJoints.push_back(addJoint(-1, nodeIndex, scene.boneNames[bone], glm::inverse(global)));
                deform->skinned = true;   // rigid parts move with their node
            }

            for (const tinygltf::Primitive& prim : mesh.primitives) {
                size_t first = 0, count = 0;
                if (!addPrimitive(prim, first, count)) continue;
                joints.resize(first + count, glm::uvec4(0));
                weights.resize(first + count, glm::vec4(0.0f));

                if (skinned) {
                    int jc = 0, wc = 0;
                    const auto jIt = prim.attributes.find("JOINTS_0"), wIt = prim.attributes.find("WEIGHTS_0");
                    const std::vector<float> jv = jIt != prim.attributes.end() ? Anim::Gltf::ReadFloats(model, jIt->second, jc) : std::vector<float>{};
                    const std::vector<float> wv = wIt != prim.attributes.end() ? Anim::Gltf::ReadFloats(model, wIt->second, wc) : std::vector<float>{};
                    for (size_t i = 0; i < count; ++i) {
                        glm::uvec4 J(0);
                        glm::vec4 W(0.0f);
                        if (jc == 4 && wc == 4 && (i + 1) * 4 <= jv.size() && (i + 1) * 4 <= wv.size())
                            for (int k = 0; k < 4; ++k) {
                                const size_t local = static_cast<size_t>(jv[i * 4 + k]);
                                J[k] = local < skinJoints.size() ? skinJoints[local] : 0;
                                W[k] = wv[i * 4 + k];
                            }
                        const float sum = W.x + W.y + W.z + W.w;
                        if (sum > 1e-6f) W /= sum; else { W = glm::vec4(1, 0, 0, 0); J = glm::uvec4(skinJoints.empty() ? 0 : skinJoints[0]); }
                        joints[first + i] = J;
                        weights[first + i] = W;
                    }
                }
                else {
                    // Rigid: the rest pose is the node's place in the scene.
                    for (size_t i = 0; i < count; ++i) {
                        Vertex& v = out.vertices[first + i];
                        v.position = glm::vec3(global * glm::vec4(v.position, 1.0f));
                        v.normal = glm::normalize(normalMatrix * v.normal);
                        v.tangent = glm::vec4(glm::normalize(glm::mat3(global) * glm::vec3(v.tangent)), v.tangent.w);
                        joints[first + i] = glm::uvec4(skinJoints[0], 0, 0, 0);
                        weights[first + i] = glm::vec4(1, 0, 0, 0);
                    }
                }

                // Morph targets of this primitive: target k of the mesh is the global node.mesh offset + k.
                const int base = node.mesh < static_cast<int>(scene.morphOffsets.size()) ? scene.morphOffsets[node.mesh] : 0;
                for (size_t k = 0; k < prim.targets.size(); ++k) {
                    std::vector<float> dp, dn, dt;
                    int c = 0;
                    auto read = [&](const char* attr, std::vector<float>& dst) {
                        auto it = prim.targets[k].find(attr);
                        if (it != prim.targets[k].end()) { dst = Anim::Gltf::ReadFloats(model, it->second, c); if (c != 3) dst.clear(); }
                    };
                    read("POSITION", dp);
                    read("NORMAL", dn);
                    read("TANGENT", dt);
                    for (size_t i = 0; i < count; ++i) {
                        MorphEntry e;
                        e.vertex = static_cast<uint32_t>(first + i);
                        e.target = static_cast<uint32_t>(base + static_cast<int>(k));
                        e.dp = (i + 1) * 3 <= dp.size() ? glm::vec3(dp[i * 3], dp[i * 3 + 1], dp[i * 3 + 2]) : glm::vec3(0.0f);
                        e.dn = (i + 1) * 3 <= dn.size() ? glm::vec3(dn[i * 3], dn[i * 3 + 1], dn[i * 3 + 2]) : glm::vec3(0.0f);
                        e.dt = (i + 1) * 3 <= dt.size() ? glm::vec3(dt[i * 3], dt[i * 3 + 1], dt[i * 3 + 2]) : glm::vec3(0.0f);
                        if (!skinned) { e.dp = glm::mat3(global) * e.dp; e.dn = normalMatrix * e.dn; e.dt = glm::mat3(global) * e.dt; }
                        if (glm::dot(e.dp, e.dp) + glm::dot(e.dn, e.dn) + glm::dot(e.dt, e.dt) > 1e-14f) morphs.push_back(e);
                    }
                }
            }
        }

        const size_t n = out.vertices.size();
        joints.resize(n, glm::uvec4(0));
        weights.resize(n, glm::vec4(1, 0, 0, 0));
        deform->vertexCount = static_cast<uint32_t>(n);
        deform->morphCount = static_cast<uint32_t>(scene.morphNames.size());
        deform->morphNames = scene.morphNames;
        if (deform->jointNames.empty()) deform->skinned = false;

        // Bounds help: where each joint rests and how far its vertices reach.
        const size_t jointCount = deform->jointNames.size();
        deform->jointBindPosition.resize(jointCount);
        deform->jointRadius.assign(jointCount, 0.0f);
        for (size_t j = 0; j < jointCount; ++j) deform->jointBindPosition[j] = glm::vec3(glm::inverse(deform->inverseBind[j])[3]);
        for (size_t i = 0; i < n; ++i)
            for (int k = 0; k < 4; ++k)
                if (weights[i][k] > 0.01f && joints[i][k] < jointCount)
                    deform->jointRadius[joints[i][k]] = std::max(deform->jointRadius[joints[i][k]],
                        glm::length(out.vertices[i].position - deform->jointBindPosition[joints[i][k]]));

        // Packed for the GPU (and the CPU fallback).
        deform->cpuSkin.resize(n * 6);
        for (size_t i = 0; i < n; ++i) {
            deform->cpuSkin[i * 6 + 0] = (joints[i].x & 0xFFFFu) | ((joints[i].y & 0xFFFFu) << 16);
            deform->cpuSkin[i * 6 + 1] = (joints[i].z & 0xFFFFu) | ((joints[i].w & 0xFFFFu) << 16);
            for (int k = 0; k < 4; ++k) std::memcpy(&deform->cpuSkin[i * 6 + 2 + k], &weights[i][k], 4);
        }
        std::stable_sort(morphs.begin(), morphs.end(), [](const MorphEntry& a, const MorphEntry& b) { return a.vertex < b.vertex; });
        deform->cpuMorphStart.assign(n + 1, 0);
        deform->cpuMorphData.resize(morphs.size() * 10);
        std::vector<float> maxOffset(n, 0.0f);
        for (size_t m = 0; m < morphs.size(); ++m) {
            const MorphEntry& e = morphs[m];
            ++deform->cpuMorphStart[e.vertex + 1];
            float* d = &deform->cpuMorphData[m * 10];
            std::memcpy(&d[0], &e.target, 4);
            d[1] = e.dp.x; d[2] = e.dp.y; d[3] = e.dp.z;
            d[4] = e.dn.x; d[5] = e.dn.y; d[6] = e.dn.z;
            d[7] = e.dt.x; d[8] = e.dt.y; d[9] = e.dt.z;
            maxOffset[e.vertex] += glm::length(e.dp);
        }
        for (size_t i = 0; i < n; ++i) {
            deform->cpuMorphStart[i + 1] += deform->cpuMorphStart[i];
            deform->maxMorphOffset = std::max(deform->maxMorphOffset, maxOffset[i]);
        }
        deform->cpuBase.resize(n * 12);
        if (n) std::memcpy(deform->cpuBase.data(), out.vertices.data(), n * sizeof(Vertex));
        out.deform = deform;
    }

    // CPU half. Settings (texture base mip, compression) are read here, at prepare time.
    inline PreparedMesh PrepareMeshBuffer(const uint8_t* data, size_t size)
    {
        PreparedMesh out;

        const auto& rs = RenderSettings::instance();
        const int  baseMip = rs.texBaseMip();
        const bool useCompression = rs.texCompression();

        // Packed by AssetsPackager as an NTMB container: its BC7 chains (source resolution) are uploaded as they are, in
        // every preset. The glb inside has no image bytes (they'd be the same textures twice), so there is nothing to
        // decode. The packager wraps every glb that has images, so the plain-glb path below (and with it the compression
        // setting) only serves meshes without textures and glbs loaded from outside the packer.
        const uint8_t* glb = data;
        size_t glbSize = size;
        std::unordered_map<int, PrecompressedImage> precompressed;
        const bool usePrecompressed = ParseNTMB(data, size, glb, glbSize, precompressed);

        tinygltf::TinyGLTF loader;
        tinygltf::Model    model;
        std::string        err, warn;

        if (usePrecompressed) {
            // Leave the images empty: the container's glb carries 1-byte stand-ins for them (the BC7 data replaces them).
            loader.SetImageLoader([](tinygltf::Image*, const int, std::string*, std::string*, int, int,
                const unsigned char*, int, void*) { return true; }, nullptr);
        }

        if (!loader.LoadBinaryFromMemory(&model, &err, &warn, glb, static_cast<unsigned int>(glbSize), "")) {
            Debug::Error("GLTF") << err << "\n";
            return out;
        }
        if (!warn.empty())
            Debug::Warning("GLTF") << warn << "\n";

        // Keyed by (imageSource << 1 | sRGB) so the same image used sRGB and linear gets two separate textures.
        std::unordered_map<uint64_t, int> texIndexByKey;

        // isNormalMap: see FinishMeshBuffer (LOD bias).
        auto prepareTex = [&](int texIndex, bool sRGB, bool isNormalMap = false) -> int {
            if (texIndex < 0 || texIndex >= (int)model.textures.size())
                return -1;
            const auto& tex = model.textures[texIndex];
            if (tex.source < 0 || tex.source >= (int)model.images.size())
                return -1;

            const uint64_t key = ((uint64_t)tex.source << 1) | (sRGB ? 1u : 0u);
            auto it = texIndexByKey.find(key);
            if (it != texIndexByKey.end())
                return it->second;

            if (usePrecompressed) {
                auto pre = precompressed.find(tex.source);
                if (pre == precompressed.end())
                    return -1;   // not in the container (the packager encodes every image, so it shouldn't happen)
                PreparedTexture t = PreparePrecompressedTexture(pre->second, sRGB, isNormalMap, baseMip);
                if (t.width == 0)
                    return -1;
                out.textures.push_back(std::move(t));
            }
            else {
                out.textures.push_back(PrepareTexture(model.images[tex.source], sRGB, isNormalMap, baseMip, useCompression));
            }
            const int index = static_cast<int>(out.textures.size()) - 1;
            texIndexByKey[key] = index;
            return index;
        };

        // Stride-aware accessor helper.
        auto getAccessor = [&](const tinygltf::Primitive& prim, const std::string& name) -> std::function<const float* (size_t)> {
            auto it = prim.attributes.find(name);
            if (it == prim.attributes.end())
                return nullptr;

            const auto& acc = model.accessors[it->second];
            const auto& view = model.bufferViews[acc.bufferView];
            const auto& buf = model.buffers[view.buffer];
            const uint8_t* base = buf.data.data() + view.byteOffset + acc.byteOffset;

            const size_t componentSize = tinygltf::GetComponentSizeInBytes(acc.componentType);
            const size_t numComponents = tinygltf::GetNumComponentsInType(acc.type);
            const size_t stride = (view.byteStride != 0) ? view.byteStride : componentSize * numComponents;

            return [base, stride](size_t i) -> const float* {
                return reinterpret_cast<const float*>(base + i * stride);
            };
        };

        std::vector<Vertex>& vertices = out.vertices;
        std::vector<uint32_t>& indices = out.indices;

        // Appends one primitive (vertices, tangents, indices, submesh); returns its first vertex and vertex count.
        auto addPrimitive = [&](const tinygltf::Primitive& prim, size_t& firstVertex, size_t& vertexCount) -> bool {
                auto getPos = getAccessor(prim, "POSITION");
                auto getNorm = getAccessor(prim, "NORMAL");
                auto getUV = getAccessor(prim, "TEXCOORD_0");
                auto getTan = getAccessor(prim, "TANGENT");

                if (!getPos) return false;

                const auto& posAcc = model.accessors[prim.attributes.at("POSITION")];
                const size_t vertOffset = vertices.size();
                vertices.resize(vertOffset + posAcc.count);

                for (size_t i = 0; i < posAcc.count; ++i) {
                    Vertex& v = vertices[vertOffset + i];

                    const float* p = getPos(i);
                    v.position = glm::vec3(p[0], p[1], p[2]);

                    if (getNorm) {
                        const float* n = getNorm(i);
                        v.normal = glm::vec3(n[0], n[1], n[2]);
                    }
                    else {
                        v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
                    }

                    if (getUV) {
                        const float* u = getUV(i);
                        v.uv = glm::vec2(u[0], u[1]);
                    }
                    else {
                        v.uv = glm::vec2(0.0f);
                    }

                    if (getTan) {
                        const float* t = getTan(i);
                        v.tangent = glm::vec4(t[0], t[1], t[2], t[3]);
                    }
                }

                // The primitive's triangle list: its index accessor, or 0..count-1 when it has none (glTF allows
                // non-indexed primitives; they used to get no indices and so were never drawn).
                std::vector<uint32_t> primIndices;
                if (prim.indices >= 0) {
                    const auto& idxAcc = model.accessors[prim.indices];
                    const auto& idxView = model.bufferViews[idxAcc.bufferView];
                    const auto& idxBuf = model.buffers[idxView.buffer];
                    const uint8_t* idxBase = idxBuf.data.data() + idxView.byteOffset + idxAcc.byteOffset;
                    primIndices.resize(idxAcc.count);
                    for (size_t i = 0; i < idxAcc.count; ++i) {
                        if (idxAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE)
                            primIndices[i] = idxBase[i];
                        else if (idxAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT)
                            primIndices[i] = reinterpret_cast<const uint16_t*>(idxBase)[i];
                        else
                            primIndices[i] = reinterpret_cast<const uint32_t*>(idxBase)[i];
                    }
                }
                else {
                    primIndices.resize(posAcc.count);
                    for (size_t i = 0; i < posAcc.count; ++i) primIndices[i] = static_cast<uint32_t>(i);
                }

                // Generate tangents if the mesh didn't provide them: per-triangle dP/du and dP/dv accumulated per
                // vertex. w is the handedness glTF expects (bitangent = cross(N, T) * w): -1 where the UVs are mirrored,
                // which a fixed +1 got wrong (the normal map's relief came out inverted on one half of a symmetric
                // model). glTF's v runs down the image while the normal map's +Y is up, so the bitangent the map wants is
                // -dP/dv.
                if (!getTan) {
                    std::vector<glm::vec3> tangentAccum(posAcc.count, glm::vec3(0.0f));
                    std::vector<glm::vec3> bitangentAccum(posAcc.count, glm::vec3(0.0f));

                    for (size_t i = 0; i + 2 < primIndices.size(); i += 3) {
                        const uint32_t i0 = primIndices[i], i1 = primIndices[i + 1], i2 = primIndices[i + 2];
                        if (i0 >= posAcc.count || i1 >= posAcc.count || i2 >= posAcc.count) continue;

                        const Vertex& v0 = vertices[vertOffset + i0];
                        const Vertex& v1 = vertices[vertOffset + i1];
                        const Vertex& v2 = vertices[vertOffset + i2];

                        const glm::vec3 edge1 = v1.position - v0.position;
                        const glm::vec3 edge2 = v2.position - v0.position;
                        const glm::vec2 dUV1 = v1.uv - v0.uv;
                        const glm::vec2 dUV2 = v2.uv - v0.uv;

                        const float det = dUV1.x * dUV2.y - dUV2.x * dUV1.y;
                        if (glm::abs(det) < 1e-6f) continue;

                        const float f = 1.0f / det;
                        const glm::vec3 T = f * (dUV2.y * edge1 - dUV1.y * edge2);    // dP/du
                        const glm::vec3 B = f * (dUV1.x * edge2 - dUV2.x * edge1);    // dP/dv

                        tangentAccum[i0] += T;
                        tangentAccum[i1] += T;
                        tangentAccum[i2] += T;
                        bitangentAccum[i0] += B;
                        bitangentAccum[i1] += B;
                        bitangentAccum[i2] += B;
                    }

                    for (size_t i = 0; i < posAcc.count; ++i) {
                        Vertex& v = vertices[vertOffset + i];
                        const glm::vec3 N = v.normal;
                        glm::vec3 T = tangentAccum[i];
                        float w = 1.0f;

                        if (glm::length(T) < 1e-6f) {
                            if (glm::abs(N.x) > 0.9f)
                                T = glm::normalize(glm::cross(N, glm::vec3(0.0f, 1.0f, 0.0f)));
                            else
                                T = glm::normalize(glm::cross(N, glm::vec3(1.0f, 0.0f, 0.0f)));
                        }
                        else {
                            T = glm::normalize(T - glm::dot(T, N) * N);
                            if (glm::dot(glm::cross(N, T), -bitangentAccum[i]) < 0.0f) w = -1.0f;
                        }

                        v.tangent = glm::vec4(T, w);
                    }
                }

                const size_t primIndexCount = primIndices.size();
                indices.reserve(indices.size() + primIndexCount);
                for (uint32_t index : primIndices)
                    indices.push_back(index + static_cast<uint32_t>(vertOffset));

                PreparedSubMesh smr{};
                smr.indexOffset = static_cast<uint32_t>(indices.size() - primIndexCount);
                smr.indexCount = static_cast<uint32_t>(primIndexCount);

                if (prim.material >= 0 && prim.material < (int)model.materials.size()) {
                    const auto& mat = model.materials[prim.material];
                    const auto& pbr = mat.pbrMetallicRoughness;

                    smr.diffuseTex = prepareTex(pbr.baseColorTexture.index, true);          // sRGB
                    smr.normalTex = prepareTex(mat.normalTexture.index, false, true);      // linear, isNormalMap
                    smr.mrTex = prepareTex(pbr.metallicRoughnessTexture.index, false);     // linear
                    smr.occlusionTex = prepareTex(mat.occlusionTexture.index, false);      // linear
                    smr.emissiveTex = prepareTex(mat.emissiveTexture.index, true);         // sRGB (glTF 2.0, 3.9.3)

                    // Constant factors, glTF defaults where the file leaves them out (tinygltf fills those in).
                    MaterialFactors::Block& f = smr.factors;
                    auto vec4At = [](const std::vector<double>& v, glm::vec4 def) {
                        for (int c = 0; c < 4 && c < static_cast<int>(v.size()); ++c) def[c] = static_cast<float>(v[c]);
                        return def;
                    };
                    f.baseColor = vec4At(pbr.baseColorFactor, glm::vec4(1.0f));
                    const glm::vec4 emissive = vec4At(mat.emissiveFactor, glm::vec4(0.0f));
                    f.emissive = glm::vec4(glm::vec3(emissive), static_cast<float>(mat.normalTexture.scale));
                    f.metallic = static_cast<float>(pbr.metallicFactor);
                    f.roughness = static_cast<float>(pbr.roughnessFactor);
                    f.occlusionStrength = static_cast<float>(mat.occlusionTexture.strength);
                    f.alphaCutoff = static_cast<float>(mat.alphaCutoff);
                    f.alphaMode = mat.alphaMode == "MASK" ? MaterialFactors::Mask
                                : mat.alphaMode == "BLEND" ? MaterialFactors::Blend
                                : MaterialFactors::Opaque;
                }
                else {
                    // No material: the engine's default surface, not glTF's default material (which is a full metal).
                    smr.factors.metallic = 0.0f;
                }

                out.subMeshes.push_back(smr);
                firstVertex = vertOffset;
                vertexCount = posAcc.count;
                return true;
        };

        const Anim::Gltf::SceneInfo scene = Anim::Gltf::Analyze(model);
        if (!scene.deformable) {
            // Pack all primitives into a single VBO/EBO (node transforms ignored, as always for static meshes)
            size_t first, count;
            for (const auto& mesh : model.meshes)
                for (const auto& prim : mesh.primitives)
                    addPrimitive(prim, first, count);
        }
        else {
            PrepareDeformable(model, scene, out, addPrimitive);
        }

        // Bounding sphere: centre of the AABB, radius to the farthest vertex (tighter than the AABB's half-diagonal).
        if (!vertices.empty()) {
            glm::vec3 mn = vertices[0].position, mx = vertices[0].position;
            for (const Vertex& v : vertices) {
                mn = glm::min(mn, v.position);
                mx = glm::max(mx, v.position);
            }
            const glm::vec3 c = 0.5f * (mn + mx);
            float r2 = 0.0f;
            for (const Vertex& v : vertices) {
                const glm::vec3 d = v.position - c;
                r2 = std::max(r2, glm::dot(d, d));
            }
            out.boundsCenter = c;
            out.boundsRadius = std::sqrt(r2);
        }

        out.ok = true;
        return out;
    }

    inline int MipChainLength(int w, int h) { int n = 1; while (w > 1 || h > 1) { w = std::max(1, w / 2); h = std::max(1, h / 2); ++n; } return n; }

    // Uploads one prepared texture into `id` (an existing texture being re-specified by ReloadMeshTextures), or into a
    // new one when `id` is null; returns it. Its level bytes are freed as they go up. Render thread only.
    inline rhi::Texture UploadPreparedTexture(PreparedTexture& tex, rhi::Texture id, float anisotropy)
    {
        rhi::TextureDesc desc;
        desc.type = rhi::TextureType::Tex2D;
        desc.format = tex.format;
        desc.width = tex.width;
        desc.height = tex.height;
        desc.mips = tex.compressed ? static_cast<int>(tex.levels.size()) : MipChainLength(tex.width, tex.height);
        desc.compressOnUpload = tex.compressed && !tex.precompressed;
        desc.sampler.wrapS = desc.sampler.wrapT = rhi::Wrap::Repeat;
        desc.sampler.minFilter = rhi::Filter::Linear;
        desc.sampler.mipFilter = rhi::MipFilter::Linear;
        desc.sampler.magFilter = rhi::Filter::Linear;
        desc.sampler.maxAnisotropy = anisotropy;
        // At large world scale the GPU otherwise always picks mip 0 on normal maps, producing a specular dot.
        desc.sampler.lodBias = 0.0f;
        desc.debugName = "MeshTexture";

        rhi::Device& d = rhi::D();
        if (id) d.ReallocateTexture(id, desc);   // a smaller chain than before frees the old extra levels
        else    id = d.CreateTexture(desc);

        int w = tex.width, h = tex.height;
        for (size_t level = 0; level < tex.levels.size(); ++level) {
            if (tex.precompressed)
                d.UploadCompressedTexture(id, static_cast<int>(level), 0, w, h, tex.levels[level].data(), tex.levels[level].size());
            else
                d.UploadTexture(id, static_cast<int>(level), 0, 0, 0, w, h, tex.uploadFormat, tex.levels[level].data());
            w = std::max(1, w / 2);
            h = std::max(1, h / 2);
            // Each level's bytes are only needed for its upload: free them as we go, not at the end.
            std::vector<uint8_t>().swap(tex.levels[level]);
        }
        if (!tex.compressed)
            d.GenerateMips(id);
        return id;
    }

    // GPU half: render thread only.
    inline MeshBuffer FinishMeshBuffer(PreparedMesh& prepared)
    {
        MeshBuffer buffer{};
        if (!prepared.ok)
            return buffer;

        const float anisotropy = RenderSettings::instance().getAnisotropy();
        rhi::Device& d = rhi::D();

        std::vector<rhi::Texture> textureIds(prepared.textures.size());
        for (size_t t = 0; t < prepared.textures.size(); ++t)
            textureIds[t] = UploadPreparedTexture(prepared.textures[t], {}, anisotropy);

        auto texId = [&](int index) -> rhi::Texture { return index >= 0 ? textureIds[index] : rhi::Texture{}; };
        for (const PreparedSubMesh& sm : prepared.subMeshes) {
            SubMeshRange smr{};
            smr.indexOffset = sm.indexOffset;
            smr.indexCount = sm.indexCount;
            smr.diffuseTex = texId(sm.diffuseTex);
            smr.normalTex = texId(sm.normalTex);
            smr.mrTex = texId(sm.mrTex);
            smr.occlusionTex = texId(sm.occlusionTex);
            smr.emissiveTex = texId(sm.emissiveTex);
            smr.alphaMode = sm.factors.alphaMode;
            smr.factorsUBO = d.CreateBuffer(sizeof(MaterialFactors::Block), rhi::BufferUniform, rhi::BufferMemory::Static,
                &sm.factors, "MaterialFactors");
            MeshSurfaces::Build(smr);
            buffer.hasMaskedSubMesh |= smr.alphaMode == MaterialFactors::Mask;
            buffer.hasBlendSubMesh |= smr.alphaMode == MaterialFactors::Blend;
            buffer.subMeshes.push_back(smr);
        }
        buffer.boundsCenter = prepared.boundsCenter;
        buffer.boundsRadius = prepared.boundsRadius;

        // A deformable mesh's vertices are also read by the skinning compute shader.
        // (NETTFG_CPU_SKINNING=1 forces the CPU path, to test it on a GPU that has compute.)
        const bool skinOnGpu = prepared.deform && d.Info().compute && !std::getenv("NETTFG_CPU_SKINNING");
        buffer.VBO = d.CreateBuffer(prepared.vertices.size() * sizeof(Vertex),
            rhi::BufferVertex | (skinOnGpu ? rhi::BufferStorage : 0u), rhi::BufferMemory::Static,
            prepared.vertices.data(), "MeshVertices");
        if (prepared.deform) {
            MeshDeformData& df = *prepared.deform;
            if (skinOnGpu) {
                // Never empty: a storage binding needs a buffer.
                auto make = [&](const void* data, size_t bytes, const char* name) {
                    static const uint32_t zero[16] = {};
                    return d.CreateBuffer(std::max<size_t>(bytes, sizeof(zero)), rhi::BufferStorage, rhi::BufferMemory::Static,
                        bytes ? data : zero, name);
                };
                df.skinBuffer = make(df.cpuSkin.data(), df.cpuSkin.size() * 4, "MeshSkin");
                df.morphStartBuffer = make(df.cpuMorphStart.data(), df.cpuMorphStart.size() * 4, "MeshMorphStart");
                df.morphDataBuffer = make(df.cpuMorphData.data(), df.cpuMorphData.size() * 4, "MeshMorphData");
                // The GPU has them: the CPU copies would only take memory.
                std::vector<float>().swap(df.cpuBase);
                std::vector<uint32_t>().swap(df.cpuSkin);
                std::vector<uint32_t>().swap(df.cpuMorphStart);
                std::vector<float>().swap(df.cpuMorphData);
            }
            buffer.deform = prepared.deform;
        }
        buffer.EBO = d.CreateBuffer(prepared.indices.size() * sizeof(uint32_t), rhi::BufferIndex, rhi::BufferMemory::Static,
            prepared.indices.data(), "MeshIndices");

        return buffer;
    }

    // Frees what FinishMeshBuffer created (the AssetManager destroyer). Render thread only.
    inline void DestroyMeshBuffer(MeshBuffer& buffer)
    {
        for (auto& sm : buffer.subMeshes) {
            rhi::Release(sm.surface);
            rhi::Release(sm.diffuseTex);
            rhi::Release(sm.normalTex);
            rhi::Release(sm.mrTex);
            rhi::Release(sm.occlusionTex);
            rhi::Release(sm.emissiveTex);
            rhi::Release(sm.factorsUBO);
        }
        rhi::Release(buffer.EBO);
        rhi::Release(buffer.VBO);
        if (buffer.deform) {
            rhi::Release(buffer.deform->skinBuffer);
            rhi::Release(buffer.deform->morphStartBuffer);
            rhi::Release(buffer.deform->morphDataBuffer);
            buffer.deform.reset();
        }
    }

    // Re-uploads a loaded mesh's textures at the current settings (base mip, compression, anisotropy) into the
    // textures it already has: every copy of the MeshBuffer (one per Mesh) keeps naming the right ones. Geometry is left
    // as it is (no setting changes it). Render thread only. AssetManager::reloadLoaded<MeshBuffer>() drives it.
    inline bool ReloadMeshTextures(MeshBuffer& buffer, const uint8_t* data, size_t size)
    {
        PreparedMesh prepared = PrepareMeshBuffer(data, size);
        if (!prepared.ok || prepared.subMeshes.size() != buffer.subMeshes.size())
            return false;

        // Prepared texture index -> the texture the same slot of the same submesh got at load (same file, same order).
        std::vector<rhi::Texture> ids(prepared.textures.size());
        auto pair = [&](int index, rhi::Texture id) {
            if (index >= 0 && index < static_cast<int>(ids.size()) && id) ids[index] = id;
        };
        for (size_t s = 0; s < prepared.subMeshes.size(); ++s) {
            const PreparedSubMesh& p = prepared.subMeshes[s];
            const SubMeshRange& b = buffer.subMeshes[s];
            pair(p.diffuseTex, b.diffuseTex);
            pair(p.normalTex, b.normalTex);
            pair(p.mrTex, b.mrTex);
            pair(p.occlusionTex, b.occlusionTex);
            pair(p.emissiveTex, b.emissiveTex);
        }

        const float anisotropy = RenderSettings::instance().getAnisotropy();
        for (size_t t = 0; t < prepared.textures.size(); ++t)
            if (ids[t]) UploadPreparedTexture(prepared.textures[t], ids[t], anisotropy);
        for (SubMeshRange& sm : buffer.subMeshes) MeshSurfaces::Build(sm);   // the groups hold views of the old storage
        return true;
    }
}
