#include "SkinningPass.hpp"
#include "Render/MeshComponent.hpp"
#include "Animation/AnimationComponents.hpp"
#include "ecs/ecs_common.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace
{
    const char* const kSkinning = R"GLSL(
        #version 450
        layout(local_size_x = 64) in;
        layout(set = 1, binding = 0, std430) readonly buffer BaseVertices { float uBase[]; };   // 12 floats per vertex
        layout(set = 1, binding = 1, std430) readonly buffer Skin { uint uSkin[]; };            // 6 words per vertex
        layout(set = 1, binding = 2, std430) readonly buffer MorphStart { uint uMorphStart[]; };
        layout(set = 1, binding = 3, std430) readonly buffer MorphData { float uMorphData[]; }; // 10 per entry
        layout(set = 1, binding = 4, std430) readonly buffer Joints { mat4 uJoints[]; };
        layout(set = 1, binding = 5, std430) readonly buffer MorphWeights { float uMorphWeights[]; };
        layout(set = 1, binding = 6, std430) writeonly buffer Out { float uOut[]; };
        layout(set = 2, binding = 0, std140) uniform Pass {
            uint uVertexCount;
            uint uSkinned;
            uint uMorphed;
            uint uPad;
        };

        void main()
        {
            uint v = gl_GlobalInvocationID.x;
            if (v >= uVertexCount) return;
            uint b = v * 12u;
            vec3 p = vec3(uBase[b], uBase[b + 1u], uBase[b + 2u]);
            vec3 n = vec3(uBase[b + 3u], uBase[b + 4u], uBase[b + 5u]);
            vec2 uv = vec2(uBase[b + 6u], uBase[b + 7u]);
            vec4 t = vec4(uBase[b + 8u], uBase[b + 9u], uBase[b + 10u], uBase[b + 11u]);

            if (uMorphed != 0u) {
                for (uint i = uMorphStart[v]; i < uMorphStart[v + 1u]; ++i) {
                    uint o = i * 10u;
                    float w = uMorphWeights[floatBitsToUint(uMorphData[o])];
                    if (w == 0.0) continue;
                    p     += w * vec3(uMorphData[o + 1u], uMorphData[o + 2u], uMorphData[o + 3u]);
                    n     += w * vec3(uMorphData[o + 4u], uMorphData[o + 5u], uMorphData[o + 6u]);
                    t.xyz += w * vec3(uMorphData[o + 7u], uMorphData[o + 8u], uMorphData[o + 9u]);
                }
            }
            if (uSkinned != 0u) {
                uint s = v * 6u;
                uvec4 j = uvec4(uSkin[s] & 0xFFFFu, uSkin[s] >> 16, uSkin[s + 1u] & 0xFFFFu, uSkin[s + 1u] >> 16);
                vec4 w = uintBitsToFloat(uvec4(uSkin[s + 2u], uSkin[s + 3u], uSkin[s + 4u], uSkin[s + 5u]));
                mat4 m = w.x * uJoints[j.x] + w.y * uJoints[j.y] + w.z * uJoints[j.z] + w.w * uJoints[j.w];
                p = (m * vec4(p, 1.0)).xyz;
                mat3 r = mat3(m);
                // Normals through the inverse transpose: right also for scaled joints.
                mat3 nm = transpose(inverse(r));
                n = nm * n;
                t.xyz = r * t.xyz;
            }
            float ln = length(n), lt = length(t.xyz);
            n = ln > 1e-12 ? n / ln : vec3(0.0, 1.0, 0.0);
            t.xyz = lt > 1e-12 ? t.xyz / lt : vec3(1.0, 0.0, 0.0);

            uOut[b] = p.x;  uOut[b + 1u] = p.y;  uOut[b + 2u] = p.z;
            uOut[b + 3u] = n.x;  uOut[b + 4u] = n.y;  uOut[b + 5u] = n.z;
            uOut[b + 6u] = uv.x; uOut[b + 7u] = uv.y;
            uOut[b + 8u] = t.x;  uOut[b + 9u] = t.y;  uOut[b + 10u] = t.z;  uOut[b + 11u] = t.w;
        }
    )GLSL";

    struct Constants { uint32_t vertexCount, skinned, morphed, pad; };

    struct Job {
        Mesh*                 mesh;
        const MeshDeformData* deform;
        rhi::Buffer           target;
        std::vector<glm::mat4> joints;
        std::vector<float>    weights;
        bool                  morphed = false;
    };

    // The same as the shader, for devices without compute.
    void SkinOnCpu(const Job& job, std::vector<float>& out)
    {
        const MeshDeformData& df = *job.deform;
        const uint32_t n = df.vertexCount;
        out.resize(static_cast<size_t>(n) * 12);
        if (df.cpuBase.size() < out.size()) return;
        for (uint32_t v = 0; v < n; ++v) {
            const float* b = &df.cpuBase[static_cast<size_t>(v) * 12];
            glm::vec3 p(b[0], b[1], b[2]), nrm(b[3], b[4], b[5]);
            glm::vec4 t(b[8], b[9], b[10], b[11]);
            if (job.morphed && df.cpuMorphStart.size() > v + 1)
                for (uint32_t i = df.cpuMorphStart[v]; i < df.cpuMorphStart[v + 1]; ++i) {
                    const float* m = &df.cpuMorphData[static_cast<size_t>(i) * 10];
                    uint32_t target;
                    std::memcpy(&target, &m[0], 4);
                    const float w = target < job.weights.size() ? job.weights[target] : 0.0f;
                    if (w == 0.0f) continue;
                    p += w * glm::vec3(m[1], m[2], m[3]);
                    nrm += w * glm::vec3(m[4], m[5], m[6]);
                    t += glm::vec4(w * glm::vec3(m[7], m[8], m[9]), 0.0f);
                }
            if (df.skinned && df.cpuSkin.size() >= (static_cast<size_t>(v) + 1) * 6) {
                const uint32_t* s = &df.cpuSkin[static_cast<size_t>(v) * 6];
                const uint32_t j[4] = { s[0] & 0xFFFFu, s[0] >> 16, s[1] & 0xFFFFu, s[1] >> 16 };
                float w[4];
                std::memcpy(w, &s[2], 16);
                glm::mat4 m(0.0f);
                for (int k = 0; k < 4; ++k) if (w[k] != 0.0f && j[k] < job.joints.size()) m += w[k] * job.joints[j[k]];
                p = glm::vec3(m * glm::vec4(p, 1.0f));
                const glm::mat3 r(m);
                nrm = glm::transpose(glm::inverse(r)) * nrm;
                t = glm::vec4(r * glm::vec3(t), t.w);
            }
            const float ln = glm::length(nrm), lt = glm::length(glm::vec3(t));
            nrm = ln > 1e-12f ? nrm / ln : glm::vec3(0, 1, 0);
            const glm::vec3 tt = lt > 1e-12f ? glm::vec3(t) / lt : glm::vec3(1, 0, 0);
            float* o = &out[static_cast<size_t>(v) * 12];
            o[0] = p.x; o[1] = p.y; o[2] = p.z;
            o[3] = nrm.x; o[4] = nrm.y; o[5] = nrm.z;
            o[6] = b[6]; o[7] = b[7];
            o[8] = tt.x; o[9] = tt.y; o[10] = tt.z; o[11] = t.w;
        }
    }
}

void SkinningPass::Init()
{
    // NETTFG_CPU_SKINNING=1: the CPU path even where there is compute (to test it; MeshBufferLoader keeps the CPU data).
    if (!std::getenv("NETTFG_CPU_SKINNING")) m_pipe = PassUtils::BuildCompute("skinning", kSkinning);
}

void SkinningPass::Release()
{
    rhi::Release(m_pipe);
}

void SkinningPass::Execute(EntityManager& em)
{
    m_count = 0;
    if (!em.IsComponentTypeRegistered<SkeletonComponent>()) return;
    static std::vector<Job> jobs;   // render thread only; capacity reused
    jobs.clear();
    const bool gpu = static_cast<bool>(m_pipe);

    auto query = em.CreateQuery<MeshComponent, Transform>();
    for (auto [entity, meshC, transform] : query) {
        Mesh* mesh = meshC->mesh.get();
        if (!meshC->enabled || !mesh) continue;
        const MeshDeformData* df = mesh->deformData();
        if (!df || df->vertexCount == 0) continue;
        const SkeletonComponent* sk = em.GetComponent<SkeletonComponent>(meshC->skeleton != NULL_ENTITY ? meshC->skeleton : entity);
        if (!sk || !sk->Valid()) continue;   // no skeleton: drawn in its rest pose

        Job job;
        job.mesh = mesh;
        job.deform = df;

        // Joints -> bones by name, cached per skeleton.
        if (mesh->jointBonesFor != sk->skeleton.get()) {
            mesh->jointBones.resize(df->jointNames.size());
            for (size_t j = 0; j < df->jointNames.size(); ++j) mesh->jointBones[j] = sk->skeleton->FindBone(df->jointNames[j]);
            mesh->jointBonesFor = sk->skeleton.get();
        }
        const std::vector<std::string>* morphNames = sk->MorphNames();
        if (mesh->morphSlotsFor != morphNames) {
            mesh->morphSlots.assign(df->morphNames.size(), -1);
            if (morphNames)
                for (size_t i = 0; i < df->morphNames.size(); ++i)
                    for (size_t k = 0; k < morphNames->size(); ++k)
                        if ((*morphNames)[k] == df->morphNames[i]) { mesh->morphSlots[i] = static_cast<int>(k); break; }
            mesh->morphSlotsFor = morphNames;
        }

        // Joint matrices, and the bounds they give: each joint's sphere where the joint is now.
        glm::vec3 lo(1e30f), hi(-1e30f);
        job.joints.resize(df->jointNames.size());
        for (size_t j = 0; j < job.joints.size(); ++j) {
            const int bone = mesh->jointBones[j];
            const bool posed = bone >= 0 && bone < static_cast<int>(sk->modelPose.size());
            job.joints[j] = posed ? sk->modelPose[bone] * df->inverseBind[j] : glm::mat4(1.0f);
            if (df->jointRadius[j] <= 0.0f) continue;
            const glm::mat4& m = job.joints[j];
            const glm::vec3 c = glm::vec3(m * glm::vec4(df->jointBindPosition[j], 1.0f));
            const float scale = std::max({ glm::length(glm::vec3(m[0])), glm::length(glm::vec3(m[1])), glm::length(glm::vec3(m[2])) });
            const float r = df->jointRadius[j] * scale;
            lo = glm::min(lo, c - glm::vec3(r));
            hi = glm::max(hi, c + glm::vec3(r));
        }
        job.weights.assign(std::max<size_t>(df->morphNames.size(), 1), 0.0f);
        for (size_t i = 0; i < df->morphNames.size(); ++i) {
            const int slot = mesh->morphSlots[i];
            if (slot >= 0 && slot < static_cast<int>(sk->morphWeights.size())) job.weights[i] = sk->morphWeights[slot];
            if (job.weights[i] != 0.0f) job.morphed = true;
        }
        glm::vec3 center;
        float radius;
        if (hi.x >= lo.x) {
            center = 0.5f * (lo + hi);
            radius = 0.5f * glm::length(hi - lo);
        }
        else {   // no joint moves a vertex (morphs only): the rest bounds
            glm::vec3 c;
            float r;
            mesh->worldBoundingSphere(glm::mat4(1.0f), c, r);
            center = c;
            radius = r;
        }
        radius += df->maxMorphOffset;

        job.target = mesh->beginDeform(!gpu);
        if (!job.target) continue;
        mesh->endDeform(center, radius);
        jobs.push_back(std::move(job));
    }
    if (jobs.empty()) return;
    m_count = static_cast<int>(jobs.size());

    rhi::Device& d = rhi::D();
    if (!gpu) {
        for (const Job& job : jobs) {
            SkinOnCpu(job, job.mesh->cpuDeformed);
            d.UpdateBuffer(job.target, 0, job.mesh->cpuDeformed.size() * sizeof(float), job.mesh->cpuDeformed.data());
        }
        return;
    }

    rhi::ComputePassDesc pass;
    pass.name = "Skinning";
    for (const Job& job : jobs) pass.bufferWrites.push_back(job.target);
    d.BeginComputePass(pass);
    d.SetPipeline(m_pipe);
    using E = rhi::BindEntry;
    for (const Job& job : jobs) {
        const MeshDeformData& df = *job.deform;
        static const glm::mat4 identity(1.0f);
        const rhi::BufferSlice joints = job.joints.empty() ? d.AllocTransient(&identity, sizeof(identity))
                                                           : d.AllocTransient(job.joints.data(), job.joints.size() * sizeof(glm::mat4));
        const rhi::BufferSlice weights = d.AllocTransient(job.weights.data(), job.weights.size() * sizeof(float));
        d.SetResources(rhi::kSetResources, {
            E::Ssbo(0, job.mesh->baseVertices()), E::Ssbo(1, df.skinBuffer), E::Ssbo(2, df.morphStartBuffer),
            E::Ssbo(3, df.morphDataBuffer), E::Ssbo(4, joints), E::Ssbo(5, weights), E::Ssbo(6, job.target) });
        const Constants c{ df.vertexCount, df.skinned && !job.joints.empty() ? 1u : 0u, job.morphed ? 1u : 0u, 0u };
        d.SetConstants(rhi::ConstantSlot::Draw, c);
        d.Dispatch((df.vertexCount + 63) / 64, 1, 1);
    }
    d.EndComputePass();
}
