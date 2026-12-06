#pragma once

// glTF -> MeshBuffer in two phases, so the slow CPU half can run off the render thread (AssetManager::prefetch):
//   PrepareMeshBuffer: parse the .glb (tinygltf decodes the embedded PNG/JPG with stb_image), build the vertex/index
//                      arrays and tangents, and every texture's upload data (RGBA padding, the baseMip downsample and,
//                      for compressed textures, the CPU mip chain). Any thread, no GL.
//   FinishMeshBuffer:  create the GL buffers and textures from that. Render thread only.
// Included from NetTFG_Engine.hpp after tiny_gltf.h (which carries TINYGLTF_IMPLEMENTATION there).

#include <vector>
#include <unordered_map>
#include <cstdint>
#include <string>
#include <glm/glm.hpp>

#include "OpenGL/OpenGLIncludes.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include "OpenGL/Render pipeline/RenderSettings.hpp"
#include "OpenGL/Render pipeline/InstancedVariant.hpp"
#include "OpenGL/Render pipeline/MaterialFactors.hpp"

struct PreparedTexture {
    int width = 0;
    int height = 0;
    GLint internalFormat = 0;
    GLenum uploadFormat = 0;
    bool isNormalMap = false;
    bool compressed = false;                    // true: every level is in `levels`; false: level 0 + glGenerateMipmap
    bool precompressed = false;                 // `levels` are BC7 blocks from the packager: glCompressedTexImage2D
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
            // BC7/BPTC: the driver compresses at upload time
            out.internalFormat = sRGB ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM : GL_COMPRESSED_RGBA_BPTC_UNORM;
            out.uploadFormat = GL_RGBA; // BC7 requires RGBA input
        }
        else if (img.component == 4) {
            out.internalFormat = sRGB ? GL_SRGB8_ALPHA8 : GL_RGBA8;
            out.uploadFormat = GL_RGBA;
        }
        else {
            out.internalFormat = sRGB ? GL_SRGB8 : GL_RGB8;
            out.uploadFormat = GL_RGB;
        }

        // If compression is on or the source is RGB, pad to RGBA (BC7 always needs 4 channels).
        std::vector<uint8_t> paddedRGBA;
        const uint8_t* uploadData = img.image.data();
        if ((useCompression || out.uploadFormat == GL_RGBA) && img.component == 3) {
            paddedRGBA.resize(static_cast<size_t>(img.width) * img.height * 4);
            for (int i = 0; i < img.width * img.height; ++i) {
                paddedRGBA[i * 4 + 0] = img.image[i * 3 + 0];
                paddedRGBA[i * 4 + 1] = img.image[i * 3 + 1];
                paddedRGBA[i * 4 + 2] = img.image[i * 3 + 2];
                paddedRGBA[i * 4 + 3] = 255;
            }
            uploadData = paddedRGBA.data();
        }

        const int components = (out.uploadFormat == GL_RGBA) ? 4 : 3;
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
            // BC7 is not color-renderable, so glGenerateMipmap on it is INVALID_OPERATION per spec; drivers that accept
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
        out.internalFormat = sRGB ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM : GL_COMPRESSED_RGBA_BPTC_UNORM;
        out.uploadFormat = GL_RGBA;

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

        // Keyed by (imageSource << 1 | sRGB) so the same image used sRGB and linear gets two separate GL textures.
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

        // Pack all primitives into a single VBO/EBO
        for (const auto& mesh : model.meshes) {
            for (const auto& prim : mesh.primitives) {
                auto getPos = getAccessor(prim, "POSITION");
                auto getNorm = getAccessor(prim, "NORMAL");
                auto getUV = getAccessor(prim, "TEXCOORD_0");
                auto getTan = getAccessor(prim, "TANGENT");

                if (!getPos) continue;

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
            }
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

    // Uploads one prepared texture into `id` (new, or an existing one being re-specified by ReloadMeshTextures). Its
    // level bytes are freed as they go up. Render thread only.
    inline void UploadPreparedTexture(PreparedTexture& tex, GLuint id, float anisotropy)
    {
        auto chainLength = [](int cw, int ch) { int n = 1; while (cw > 1 || ch > 1) { cw = std::max(1, cw / 2); ch = std::max(1, ch / 2); ++n; } return n; };

        glBindTexture(GL_TEXTURE_2D, id);

        // Re-specified texture: how many levels it had, so the ones the new chain doesn't reach are freed below.
        GLint oldW = 0, oldH = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &oldW);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &oldH);
        const int oldLevels = (oldW > 0 && oldH > 0) ? chainLength(oldW, oldH) : 0;

        {
            int w = tex.width, h = tex.height;
            for (size_t level = 0; level < tex.levels.size(); ++level) {
                if (tex.precompressed)
                    glCompressedTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(level), tex.internalFormat, w, h, 0,
                        static_cast<GLsizei>(tex.levels[level].size()), tex.levels[level].data());
                else
                    glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(level), tex.internalFormat, w, h, 0,
                        tex.uploadFormat, GL_UNSIGNED_BYTE, tex.levels[level].data());
                w = std::max(1, w / 2);
                h = std::max(1, h / 2);
                // Each level's bytes are only needed for its upload: free them as we go, not at the end.
                std::vector<uint8_t>().swap(tex.levels[level]);
            }
        }

        const int newLevels = tex.compressed ? static_cast<int>(tex.levels.size()) : chainLength(tex.width, tex.height);
        if (tex.compressed)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, newLevels - 1);
        else
            glGenerateMipmap(GL_TEXTURE_2D);

        // Smaller than before: the old chain's extra levels would stay allocated (ignored, past the chain). Zero-sized
        // images release them.
        for (int level = newLevels; level < oldLevels; ++level)
            glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, anisotropy);

        // At large world scale the GPU otherwise always picks mip 0 on normal maps, producing a specular dot.
        if (tex.isNormalMap)
            glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, 0.0f);

        glBindTexture(GL_TEXTURE_2D, 0);
    }

    // GL half: render thread only.
    inline MeshBuffer FinishMeshBuffer(PreparedMesh& prepared)
    {
        MeshBuffer buffer{};
        if (!prepared.ok)
            return buffer;

        const float anisotropy = RenderSettings::instance().getAnisotropy();

        std::vector<GLuint> textureIds(prepared.textures.size(), 0);
        for (size_t t = 0; t < prepared.textures.size(); ++t) {
            GLuint id = 0;
            glGenTextures(1, &id);
            UploadPreparedTexture(prepared.textures[t], id, anisotropy);
            textureIds[t] = id;
        }

        auto texId = [&](int index) -> GLuint { return index >= 0 ? textureIds[index] : 0; };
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
            glGenBuffers(1, &smr.factorsUBO);
            glBindBuffer(GL_UNIFORM_BUFFER, smr.factorsUBO);
            glBufferData(GL_UNIFORM_BUFFER, sizeof(MaterialFactors::Block), &sm.factors, GL_STATIC_DRAW);
            buffer.hasMaskedSubMesh |= smr.alphaMode == MaterialFactors::Mask;
            buffer.hasBlendSubMesh |= smr.alphaMode == MaterialFactors::Blend;
            buffer.subMeshes.push_back(smr);
        }
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        buffer.boundsCenter = prepared.boundsCenter;
        buffer.boundsRadius = prepared.boundsRadius;

        glGenVertexArrays(1, &buffer.VAO);
        glGenBuffers(1, &buffer.VBO);
        glGenBuffers(1, &buffer.EBO);

        glBindVertexArray(buffer.VAO);

        glBindBuffer(GL_ARRAY_BUFFER, buffer.VBO);
        glBufferData(GL_ARRAY_BUFFER, prepared.vertices.size() * sizeof(Vertex), prepared.vertices.data(), GL_STATIC_DRAW);

        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer.EBO);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, prepared.indices.size() * sizeof(uint32_t), prepared.indices.data(), GL_STATIC_DRAW);

        // location 0 — position
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, position));
        glEnableVertexAttribArray(0);
        // location 1 — normal
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, normal));
        glEnableVertexAttribArray(1);
        // location 2 — uv
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, uv));
        glEnableVertexAttribArray(2);
        // location 3 — tangent (vec4, w = bitangent handedness)
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, tangent));
        glEnableVertexAttribArray(3);
        // locations 8-13 — per-instance model + params (RenderSystem's instanced batches)
        InstancedVariant::SetupVertexArray();
        buffer.instanceAttribs = true;

        glBindVertexArray(0);

        return buffer;
    }

    // Re-uploads a loaded mesh's textures at the current settings (base mip, compression, anisotropy) into the GL
    // textures it already has: every copy of the MeshBuffer (one per Mesh) keeps naming the right ones. Geometry is left
    // as it is (no setting changes it). Render thread only. AssetManager::reloadLoaded<MeshBuffer>() drives it.
    inline bool ReloadMeshTextures(MeshBuffer& buffer, const uint8_t* data, size_t size)
    {
        PreparedMesh prepared = PrepareMeshBuffer(data, size);
        if (!prepared.ok || prepared.subMeshes.size() != buffer.subMeshes.size())
            return false;

        // Prepared texture index -> the GL texture the same slot of the same submesh got at load (same file, same order).
        std::vector<GLuint> ids(prepared.textures.size(), 0);
        auto pair = [&](int index, GLuint id) {
            if (index >= 0 && index < static_cast<int>(ids.size()) && id != 0) ids[index] = id;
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
            if (ids[t] != 0) UploadPreparedTexture(prepared.textures[t], ids[t], anisotropy);
        return true;
    }
}
