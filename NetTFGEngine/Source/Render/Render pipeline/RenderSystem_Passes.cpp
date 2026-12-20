#include "RenderSystem.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>

// FSR 1 SDK, CPU side: only for FsrEasuCon/FsrRcasCon (the shader constants). Its many unused static helpers would
// otherwise warn.
#if defined(_MSC_VER)
    #pragma warning(push, 0)
#elif defined(__GNUC__)
    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define A_CPU 1
#include "FSR_SDK/ffx_a.h"
#include "FSR_SDK/ffx_fsr1.h"
#undef A_CPU
#if defined(_MSC_VER)
    #pragma warning(pop)
#elif defined(__GNUC__)
    #pragma GCC diagnostic pop
#endif

// NIS SDK, CPU side: NISConfig / NVScalerUpdateConfig (the shader constants).
#include "NIS_SDK/NIS_Config.h"

#include <algorithm>
#include <limits>

namespace {
// Opaque meshes nearest-first, so early depth testing rejects what ends up hidden before its fragment shader runs.
// Drawn in any order the result is the same (opaque, depth test LESS, no blending), but the ground planes under the
// tiles (lava, water) were shaded in full, point light shadows (PCSS) and all, and then covered. Key = distance to
// the far side of the bounding sphere: large meshes such as those planes go last; no bounds = last.
// Meshes whose bounding sphere is outside the camera frustum are left out (GBufferPass and ShadingPass cull with the
// same frustum, so the depth reuse still sees the same set).
struct OpaqueDraw {
    Entity entity;
    MeshComponent* meshC;
    Transform* transform;
    float key;
};

void GatherOpaqueNearestFirst(EntityManager::Query<MeshComponent, Transform>& meshQuery, const glm::vec3& cameraPos,
    const ViewFrustum& frustum, std::vector<OpaqueDraw>& out)
{
    out.clear();
    for (auto [entity, meshC, transform] : meshQuery) {
        if (!meshC->enabled || !meshC->mesh || meshC->additive) continue;
        glm::vec3 c;
        float r;
        const bool bounded = meshC->mesh->worldBoundingSphere(transform->getModelMatrix(), c, r);
        if (bounded && !frustum.SphereVisible(c, r)) continue;
        const float key = bounded
            ? glm::length(c - cameraPos) + r
            : std::numeric_limits<float>::max();
        out.push_back(OpaqueDraw{ entity, meshC, transform, key });
    }
    std::stable_sort(out.begin(), out.end(), [](const OpaqueDraw& a, const OpaqueDraw& b) { return a.key < b.key; });
}
} // namespace

rhi::BufferSlice RenderSystem::UploadInstances(const std::vector<InstancedVariant::Instance>& instances, size_t first, size_t count)
{
    return rhi::D().AllocTransient(instances.data() + first, count * sizeof(InstancedVariant::Instance));
}

void RenderSystem::DrawFullscreen(rhi::Pipeline pipe, const std::vector<rhi::BindEntry>& inputs, const void* constants, size_t size)
{
    rhi::Device& d = rhi::D();
    d.SetPipeline(pipe);
    if (!inputs.empty()) d.SetResources(rhi::kSetResources, inputs);
    d.SetConstants(rhi::ConstantSlot::Draw, constants, size);
    d.SetVertexBuffer(0, m_quadVBO);
    d.Draw(0, 3);
}

rhi::RenderPassDesc RenderSystem::ScenePass(const char* name) const
{
    rhi::RenderPassDesc pass;
    pass.name = name;
    rhi::ColorTarget color;
    color.texture = m_hdrColorTex;
    pass.colors = { color };
    pass.depth.texture = m_hdrDepthTex;
    return pass;
}

namespace {
struct BatchKeyHash {
    size_t operator()(const std::pair<rhi::Buffer, const Material*>& k) const {
        return std::hash<const void*>()(k.second) ^ (static_cast<size_t>(k.first.id) * 0x9E3779B97F4A7C15ull);
    }
};

DrawUniforms::Block DrawBlock(const glm::mat4& model, const glm::mat4& view, const glm::mat4& projection,
    const glm::vec4* instanceParams = nullptr)
{
    DrawUniforms::Block b;
    b.model = model;
    b.view = view;
    b.projection = projection;
    if (instanceParams) { b.instanceParams0 = instanceParams[0]; b.instanceParams1 = instanceParams[1]; }
    return b;
}
}

void RenderSystem::DrawItemsBatched(const std::vector<DrawItem>& items, const glm::mat4& view,
    const glm::mat4& projection, const glm::vec3& cameraPos, int pass, bool additive)
{
    // Group by (MeshBuffer, Material), groups in order of their first item. Render thread only: the containers are
    // static to keep their capacity.
    static std::unordered_map<std::pair<rhi::Buffer, const Material*>, int, BatchKeyHash> groupOf;
    static std::vector<std::vector<int>> members;
    static std::vector<InstancedVariant::Instance> instances;
    groupOf.clear();
    int groupCount = 0;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const Mesh* mesh = items[i].meshC->mesh.get();
        const rhi::Buffer geometry = mesh->geometry();
        int g;
        auto key = std::make_pair(geometry, static_cast<const Material*>(mesh->getMaterial()));
        auto it = geometry ? groupOf.find(key) : groupOf.end();
        if (it != groupOf.end()) {
            g = it->second;
        } else {
            g = groupCount++;
            if (geometry) groupOf.emplace(key, g);
            if (static_cast<int>(members.size()) < groupCount) members.emplace_back();
            members[g].clear();
        }
        members[g].push_back(i);
    }

    // An additive mesh is light only: its glTF alpha modes mean nothing.
    const Mesh::SubMeshFilter filter = additive ? Mesh::SubMeshFilter::All : Mesh::SubMeshFilter::Opaque;
    for (int g = 0; g < groupCount; ++g) {
        const std::vector<int>& m = members[g];
        const Mesh* lead = items[m[0]].meshC->mesh.get();
        Material* mat = lead->getMaterial();
        if (!mat || !mat->getProgram()) continue;   // its shader failed to compile

        // Optional: an additive shader that never looks at the camera is fine too.
        if (additive) mat->setVec3IfPresent("uCameraPos", cameraPos);
        // Raymarched volumes need the camera in each mesh's local space: one by one.
        const bool perMeshCamera = additive && mat->hasUniform("uCameraPosLocal");

        if (m.size() >= 2 && !perMeshCamera && mat->hasInstancedProgram() && lead->geometry()) {
            instances.clear();
            for (int idx : m) {
                const DrawItem& d = items[idx];
                instances.push_back({ d.model, d.meshC->instanceParams[0], d.meshC->instanceParams[1] });
            }
            if (mat->bindInstanced(pass, DrawBlock(glm::mat4(1.0f), view, projection)))
                lead->drawInstanced(UploadInstances(instances, 0, instances.size()), static_cast<int>(m.size()), filter);
            continue;
        }

        for (int idx : m) {
            const DrawItem& d = items[idx];
            if (perMeshCamera) {
                // Inverted here in double rather than per vertex in the shader. A (near-)singular model (zero scale)
                // has no local space: its inverse is inf/NaN, which additive blending would write into the HDR scene.
                // Such a mesh covers no pixels anyway, so skip it.
                const glm::dmat4 md(d.model);
                const double det = glm::determinant(md);
                if (!std::isfinite(det) || std::abs(det) < 1e-12) continue;
                const glm::dvec4 camLocal = glm::inverse(md) * glm::dvec4(glm::dvec3(cameraPos), 1.0);
                mat->setVec3IfPresent("uCameraPosLocal", glm::vec3(camLocal));
            }
            if (mat->bind(pass, DrawBlock(d.model, view, projection, d.meshC->instanceParams)))
                d.meshC->mesh->draw(filter);
        }
    }
}

void RenderSystem::GBufferPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view, const glm::mat4& projection)
{
    rhi::Device& dev = rhi::D();
    const glm::mat4 viewProjection = projection * view;
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(view)[3]);

    PassUniforms::GBuffer pass{};
    pass.viewProjection = viewProjection;
    pass.view = view;
    // The default material adds the environment reflection while shading: SSR must then replace that share where it
    // hits instead of adding a second reflection on top (see the SSR trace's "replace" alpha).
    pass.hasEnvReflection = EnvironmentActive() ? 1.0f : 0.0f;

    rhi::RenderPassDesc desc;
    desc.name = "GBuffer";
    for (rhi::Texture t : { m_gbufferNormalTex, m_gbufferMaterialTex, m_gbufferAlbedoTex, m_gbufferVelocityTex })
        desc.colors.push_back({ t, rhi::LoadOp::Clear, glm::vec4(0.0f) });
    desc.depth.texture = m_gbufferDepthTex;
    desc.depth.load = rhi::LoadOp::Clear;
    dev.BeginRenderPass(desc);
    // GBuffer variants of lit materials may read the frame block (the camera). Nothing else of the group exists yet.
    const std::vector<rhi::BindEntry> frameGroup = {
        rhi::BindEntry::Ubo(RenderLayouts::kUboFrame, FrameUniformsFor(cameraPos, false)) };
    dev.SetResources(rhi::kSetFrame, frameGroup, RenderLayouts::Frame());

    // Last frame's model per entity, for the object velocity motion blur needs. Rebuilt every frame so destroyed
    // entities drop out; a new (or reused-id) entity starts with no motion.
    m_currModels.clear();

    // Meshes that did not move since last frame (no object velocity) and can be instanced: drawn at the end, one
    // instanced draw per MeshBuffer (the pillars and tiles).
    static std::vector<DrawItem> still;   // render thread only; capacity reused
    still.clear();

    static std::vector<OpaqueDraw> draws; // render thread only; kept to reuse its capacity
    GatherOpaqueNearestFirst(meshQuery, cameraPos, ViewFrustum(viewProjection), draws);
    for (const OpaqueDraw& d : draws) {
        const Entity entity = d.entity;
        MeshComponent* meshC = d.meshC;

        const glm::mat4 model = d.transform->getModelMatrix();
        m_currModels[entity] = model;

        glm::mat4 prevModel = model;
        if (auto it = m_prevModels.find(entity); it != m_prevModels.end()) {
            // A jump this big between two frames is a teleport (respawn, reused entity id), not motion to blur.
            const float kTeleportDistance = 5.0f;
            if (glm::length(glm::vec3(model[3]) - glm::vec3(it->second[3])) < kTeleportDistance)
                prevModel = it->second;
        }

        // Material with its own GBuffer variant (GBufferVariant.hpp): its vertex shader and surface evaluation, so
        // displacement / procedural normals / roughness reach SSAO and SSR.
        Material* mat = meshC->mesh->getMaterial();
        if (mat && mat->hasGBufferProgram()) {
            if (mat->bindGBuffer(m_passGBuffer, DrawBlock(model, view, projection))) meshC->mesh->draw();
            continue;
        }

        // An alpha-tested (MASK) submesh needs the discard, which only the masked pipeline has (see the shader): such
        // meshes go one by one, never into the instanced batch.
        const bool masked = meshC->mesh->hasMaskedSubMesh() && m_gbufferPipeMasked;
        if (!masked && prevModel == model && m_gbufferPipeInstanced && meshC->mesh->geometry()) {
            still.push_back({ meshC, model });
            continue;
        }

        pass.modelViewProjection = viewProjection * model;
        pass.prevModelViewProjection = viewProjection * prevModel;
        // Per mesh on the CPU instead of an inverse() per vertex in the shader.
        pass.SetNormalMatrix(glm::transpose(glm::inverse(glm::mat3(view * model))));
        dev.SetPipeline(masked ? m_gbufferPipeMasked : m_gbufferPipe);
        dev.SetConstants(rhi::ConstantSlot::Draw, pass);
        meshC->mesh->draw();
    }

    if (!still.empty()) {
        // Runs of the same MeshBuffer.
        std::stable_sort(still.begin(), still.end(), [](const DrawItem& a, const DrawItem& b) {
            return a.meshC->mesh->geometry() < b.meshC->mesh->geometry();
        });
        static std::vector<InstancedVariant::Instance> instances;
        instances.clear();
        for (const DrawItem& d : still)
            instances.push_back({ d.model, glm::vec4(0.0f), glm::vec4(0.0f) });

        dev.SetPipeline(m_gbufferPipeInstanced);
        dev.SetConstants(rhi::ConstantSlot::Draw, pass);
        for (size_t i = 0; i < still.size();) {
            size_t j = i + 1;
            const rhi::Buffer geometry = still[i].meshC->mesh->geometry();
            while (j < still.size() && still[j].meshC->mesh->geometry() == geometry) ++j;
            still[i].meshC->mesh->drawInstanced(UploadInstances(instances, i, j - i), static_cast<int>(j - i));
            i = j;
        }
    }

    m_prevModels.swap(m_currModels);
    dev.EndRenderPass();
}

// Reduced-res view-space Z for SSAO/SSR/motion blur (see the linear depth shader).
void RenderSystem::LinearDepthPass(const glm::mat4& projection, rhi::Texture target, int scale)
{
    PassUniforms::LinearDepth c{};
    c.invProjection = glm::inverse(projection);
    c.scale = scale;
    FullscreenPass("LinearDepth", target, m_linearDepthPipe, { rhi::BindEntry::Tex(0, m_gbufferDepthTex) }, c);
}

// What the materials multiply their ambient by with SSAO off: 1.0 everywhere. Without screen-space targets (all their
// effects off) the frame group has the 1x1 white texture instead.
void RenderSystem::ClearSSAO()
{
    if (!m_ssaoBlurTex) return;
    rhi::RenderPassDesc pass;
    pass.name = "ClearSSAO";
    pass.colors = { { m_ssaoBlurTex, rhi::LoadOp::Clear, glm::vec4(1.0f) } };
    rhi::D().BeginRenderPass(pass);
    rhi::D().EndRenderPass();
}

// Reduced-res raw AO into m_ssaoTex, then the depth-aware blur into m_ssaoBlurTex (what ShadingPass samples, bilinear).
void RenderSystem::SSAOPass(const glm::mat4& projection)
{
    const auto& rs = RenderSettings::instance();

    if (!rs.getSSAOEnabled()) {
        ClearSSAO();
        return;
    }

    using E = rhi::BindEntry;
    PassUniforms::Ssao c{};
    c.projection = projection;
    c.invProjection = glm::inverse(projection);
    c.scale = m_ssaoScale;
    c.kernelSize = std::min({ rs.getSSAOSamples(), (int)m_ssaoKernel.size(), 64 });
    // Offsets in view units, already scaled: the same for every pixel, so the shader doesn't redo it per sample.
    for (int i = 0; i < c.kernelSize; ++i) {
        // Denser near the pixel: close geometry is what produces contact shadows.
        const float s = float(i) / float(c.kernelSize);
        c.kernel[i] = glm::vec4(m_ssaoKernel[i] * (glm::mix(0.1f, 1.0f, s * s) * rs.getSSAORadius()), 0.0f);
    }
    // Nearest to the pixel first (on the tangent plane): the order doesn't change the sum, but consecutive samples then
    // land close together, which the texture cache likes when the radius covers many pixels (~10% of the pass up close).
    std::sort(c.kernel, c.kernel + c.kernelSize, [](const glm::vec4& a, const glm::vec4& b) {
        return a.x * a.x + a.y * a.y < b.x * b.x + b.y * b.y;
    });
    c.radius = rs.getSSAORadius();
    c.bias = rs.getSSAOBias();
    c.intensity = rs.getSSAOIntensity();
    FullscreenPass("SSAO", m_ssaoTex, m_ssaoPipe,
        { E::Tex(0, m_gbufferDepthTex), E::Tex(1, m_gbufferNormalTex), E::Tex(2, m_linearDepthTex) }, c);

    PassUniforms::SsaoBlur b{};
    b.radius = rs.getSSAORadius();
    FullscreenPass("SSAOBlur", m_ssaoBlurTex, m_ssaoBlurPipe, { E::Tex(0, m_ssaoTex), E::Tex(1, m_linearDepthTex) }, b);
}

// This frame's point lights and directional light (if any), for the frame group.
void RenderSystem::CollectLightsPass(EntityManager& em, const glm::vec3& cameraPos)
{
    // Point lights. Switched-off ones (intensity or radius 0: a laser wall that is down, a bolt ramping in) light
    // nothing, so they don't take a slot. Over MAX_LIGHTS, the nearest to the camera are kept: before, the first ones
    // in ECS order won, so dozens of always-present lights (laser walls) could crowd out the bolts and blasts the
    // player is looking at. castShadows is checked in ShadowPass; every light kept here reaches the shading pass.
    struct Lit { Entity entity; GPUPointLight gpu; float dist2; };
    static std::vector<Lit> lit;   // render thread only; kept to reuse its capacity
    lit.clear();

    auto lightQuery = em.CreateQuery<PointLightComponent, Transform>();
    for (auto [entity, light, xform] : lightQuery) {
        if (light->intensity <= 0.0f || light->radius <= 0.0f) continue;
        const glm::vec3 pos = xform->getPosition();
        Lit l;
        l.entity = entity;
        l.gpu.posRadius = glm::vec4(pos, light->radius);
        l.gpu.colorIntensity = glm::vec4(light->color, light->intensity);
        const glm::vec3 d = pos - cameraPos;
        l.dist2 = glm::dot(d, d);
        lit.push_back(l);
    }
    // Light groups (PointLightGroupComponent): entity 0 in m_lightBufEntities, as they never cast shadows.
    auto groupQuery = em.CreateQuery<PointLightGroupComponent, Transform>();
    for (auto [entity, group, xform] : groupQuery) {
        if (group->intensity <= 0.0f || group->radius <= 0.0f) continue;
        const glm::vec3 base = xform->getPosition();
        for (const glm::vec3& offset : group->offsets) {
            const glm::vec3 pos = base + offset;
            Lit l;
            l.entity = 0;
            l.gpu.posRadius = glm::vec4(pos, group->radius);
            l.gpu.colorIntensity = glm::vec4(group->color, group->intensity);
            const glm::vec3 d = pos - cameraPos;
            l.dist2 = glm::dot(d, d);
            lit.push_back(l);
        }
    }
    if ((int)lit.size() > MAX_LIGHTS) {
        std::nth_element(lit.begin(), lit.begin() + MAX_LIGHTS, lit.end(),
            [](const Lit& a, const Lit& b) { return a.dist2 < b.dist2; });
        lit.resize(MAX_LIGHTS);
    }

    std::vector<GPUPointLight> lightVec;
    lightVec.reserve(lit.size());
    m_lightBufEntities.clear();
    for (const Lit& l : lit) {
        lightVec.push_back(l.gpu);
        m_lightBufEntities.push_back(l.entity);
    }

    m_lightCount = (int)lightVec.size();
    m_cpuLights = lightVec;   // probe captures pick their nearest lights from it

    m_lightSlice = rhi::D().AllocTransient(lightVec.data(), sizeof(GPUPointLight) * lightVec.size());

    // Directional light.
    m_cpuDirLight = GPUDirLight{};  // clear each frame

    auto dirQuery = em.CreateQuery<DirectionalLightComponent>();
    bool foundDir = false;
    m_dirLightCastsShadows = false;
    for (auto [entity, dirLight] : dirQuery) {
        if (foundDir) break;
        foundDir = true;

        glm::vec3 dir = glm::normalize(dirLight->direction);
        m_cpuDirLight.directionIntensity = glm::vec4(dir, dirLight->intensity);
        m_cpuDirLight.colorEnabled = glm::vec4(dirLight->color, 1.0f);
        // Cascade count (params.x) stays 0 = unshadowed until DirShadowPass fills the cascades.
        m_cpuDirLight.params.y = std::tan(std::max(dirLight->angularRadius, 0.0f));
        m_dirLightCastsShadows = dirLight->castShadows;
    }
    // If no dir light found, colorEnabled.a stays 0 → shader skips the term.

    m_dirLightSlice = rhi::D().AllocTransient(&m_cpuDirLight, sizeof(GPUDirLight));
}

// Point light cubemap array; only lights with castShadows == true consume a shadow slot.
void RenderSystem::ShadowPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& viewProjection, const glm::vec3& cameraPos)
{
    const auto& rs = RenderSettings::instance();

    std::vector<GPUShadowData> shadowDataVec;
    m_shadowCount = 0;

    // The depth bias is part of the pipeline, and a setting.
    if (!m_shadowPipe || m_shadowBiasSlope != rs.getShadowBiasFactor() || m_shadowBiasConstant != rs.getShadowBiasUnits()) {
        m_shadowBiasSlope = rs.getShadowBiasFactor();
        m_shadowBiasConstant = rs.getShadowBiasUnits();
        rhi::Release(m_shadowPipe);
        rhi::GraphicsPipelineDesc d;
        d.program = m_shadowProgram;
        d.vertices = RenderLayouts::MeshInstanced();
        d.state = rhi::RenderState::Opaque();
        d.state.depthBiasSlope = m_shadowBiasSlope;
        d.state.depthBiasConstant = m_shadowBiasConstant;
        d.targets = rhi::TargetFormats::DepthOnly(rhi::Format::D32F);
        d.debugName = "pointShadow";
        m_shadowPipe = rhi::D().CreateGraphicsPipeline(d);
        if (!m_shadowPipe) return;
    }

    // Which lights get a shadow slot. Only ones that can light something on screen (sphere touching the camera
    // frustum), and of those the nearest to the camera first: before, the first MAX_SHADOW_LIGHTS in ECS order won,
    // so with many bolts in flight (12 players) the slots went to off-screen ones while visible ones went unshadowed,
    // and every slot costs its PCSS sampling in ShadingPass plus a 6-face render here.
    // Lights that opt out, or light nothing this frame (a bolt's light ramps in from 0), never get one; a light without
    // a slot is simply unshadowed (GetShadowFactor returns 1).
    const ViewFrustum frustum(viewProjection);
    auto sphereVisible = [&](const glm::vec3& c, float r) { return frustum.SphereVisible(c, r); };

    struct Candidate { int lightBufIdx; const PointLightComponent* light; glm::vec3 pos; float dist2; };
    std::vector<Candidate> candidates;
    {
        // Same indices as the light SSBO (CollectLightsPass).
        for (int idx = 0; idx < (int)m_lightBufEntities.size(); ++idx) {
            const Entity entity = m_lightBufEntities[idx];
            if (entity == 0) continue;   // a PointLightGroupComponent light: never shadowed
            const PointLightComponent* light = em.GetComponent<PointLightComponent>(entity);
            const Transform* xform = em.GetComponent<Transform>(entity);
            if (!light || !xform) continue;
            if (!light->castShadows || light->intensity <= 0.0f || light->radius <= 0.0f) continue;
            const glm::vec3 pos = xform->getPosition();
            if (!sphereVisible(pos, light->radius)) continue;
            const glm::vec3 d = pos - cameraPos;
            candidates.push_back(Candidate{ idx, light, pos, glm::dot(d, d) });
        }
    }
    const size_t slots = std::min(candidates.size(), (size_t)std::max(MAX_SHADOW_LIGHTS, 0));
    std::partial_sort(candidates.begin(), candidates.begin() + slots, candidates.end(),
        [](const Candidate& a, const Candidate& b) { return a.dist2 < b.dist2; });
    candidates.resize(slots);
    if (candidates.empty()) return;   // nothing samples the map with a shadow count of 0

    // Casters gathered once (model matrix + world bounding sphere), then each light draws only the ones that reach
    // into its radius: every shadowed light renders up to 6 faces, so drawing the whole scene
    // for a short-range light (e.g. a laser bolt's, radius 40, several alive at once) was most of the frame.
    struct Caster { const Mesh* mesh; glm::mat4 model; glm::vec3 center; float radius; bool bounded; };
    static std::vector<Caster> casters;   // render thread only; capacity reused
    casters.clear();
    for (auto [me, meshC, xf] : meshQuery) {
        if (!meshC->enabled || !meshC->mesh || !meshC->castShadows || meshC->additive || !meshC->mesh->geometry()) continue;
        Caster c{ meshC->mesh.get(), xf->getModelMatrix(), glm::vec3(0.0f), 0.0f, false };
        c.bounded = meshC->mesh->worldBoundingSphere(c.model, c.center, c.radius);
        casters.push_back(c);
    }
    // Sorted by MeshBuffer: the instances of each light come out in runs, one instanced draw per run.
    std::stable_sort(casters.begin(), casters.end(), [](const Caster& a, const Caster& b) {
        return a.mesh->geometry() < b.mesh->geometry();
    });

    // One pass over the layers given (kAllLayers: the whole array, the vertex shader picks), cleared when it starts.
    auto beginPass = [&](int layer) {
        rhi::RenderPassDesc pass;
        pass.name = "PointShadows";
        pass.depth.texture = m_shadowCubeArray;
        pass.depth.load = rhi::LoadOp::Clear;
        pass.depth.layer = layer;
        rhi::D().BeginRenderPass(pass);
        rhi::D().SetPipeline(m_shadowPipe);
    };

    // Draws `instances` (all of one light, in MeshBuffer runs matching `runMesh`).
    static std::vector<InstancedVariant::Instance> instances;   // render thread only
    static std::vector<const Mesh*> runMesh;                     // mesh of each instance
    PassUniforms::PointShadow light{};
    auto drawInstances = [&]() {
        if (instances.empty()) return;
        rhi::D().SetConstants(rhi::ConstantSlot::Draw, light);
        for (size_t i = 0; i < instances.size();) {
            size_t j = i + 1;
            const rhi::Buffer geometry = runMesh[i]->geometry();
            while (j < instances.size() && runMesh[j]->geometry() == geometry) ++j;
            // BLEND submeshes cast no shadow; the shader alpha-tests the MASK ones.
            runMesh[i]->drawInstanced(UploadInstances(instances, i, j - i), static_cast<int>(j - i));
            i = j;
        }
        m_shadowCasterDraws += static_cast<int>(instances.size());
    };

    if (m_shadowLayerFromVS) beginPass(rhi::kAllLayers);
    int shadowIdx = 0;
    for (const Candidate& cand : candidates) {
        const glm::vec3 pos = cand.pos;
        const float     farPlane = cand.light->radius;

        glm::mat4 shadowProj = glm::perspectiveRH_ZO(glm::radians(90.0f), 1.0f,
            rs.getShadowNearPlane(), farPlane);

        glm::mat4 views[6] = {
            shadowProj * glm::lookAt(pos, pos + glm::vec3(1, 0, 0), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(-1, 0, 0), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 1, 0), glm::vec3(0, 0, 1)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0,-1, 0), glm::vec3(0, 0,-1)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 0, 1), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 0,-1), glm::vec3(0,-1, 0)),
        };

        for (int f = 0; f < 6; f++) light.lightSpaceMatrices[f] = views[f];
        light.lightPos = pos;
        light.farPlane = farPlane;

        // Faces each caster can write to: its bounding sphere against the face's 90-degree frustum. Most casters of a
        // short-range light (a bolt flying over the tiles) fall in one or two faces, not six.
        const int layerBase = shadowIdx * 6;
        static std::vector<std::pair<const Caster*, uint8_t>> reached;   // caster, face mask
        reached.clear();
        {
            ViewFrustum faceFrustum[6] = { ViewFrustum(views[0]), ViewFrustum(views[1]), ViewFrustum(views[2]),
                                           ViewFrustum(views[3]), ViewFrustum(views[4]), ViewFrustum(views[5]) };
            for (const Caster& c : casters) {
                uint8_t mask = 0x3F;
                if (c.bounded) {
                    // Outside the light's sphere: beyond farPlane in every face, it can't write any depth.
                    const glm::vec3 d = c.center - pos;
                    const float reach = farPlane + c.radius;
                    if (glm::dot(d, d) > reach * reach) continue;
                    mask = 0;
                    for (int f = 0; f < 6; f++)
                        if (faceFrustum[f].SphereVisible(c.center, c.radius)) mask |= uint8_t(1u << f);
                }
                if (mask) reached.emplace_back(&c, mask);
            }
        }

        if (m_shadowLayerFromVS) {
            // All six faces at once: an instance per (caster, face it reaches), each writing its own layer.
            instances.clear();
            runMesh.clear();
            for (const auto& [c, mask] : reached)
                for (int f = 0; f < 6; f++)
                    if (mask & (1u << f)) {
                        instances.push_back({ c->model, glm::vec4(float(f), float(layerBase + f), 0.0f, 0.0f), glm::vec4(0.0f) });
                        runMesh.push_back(c->mesh);
                    }
            drawInstances();
        } else {
            // One pass per face, with what reaches it.
            for (int f = 0; f < 6; f++) {
                beginPass(layerBase + f);
                instances.clear();
                runMesh.clear();
                for (const auto& [c, mask] : reached)
                    if (mask & (1u << f)) {
                        instances.push_back({ c->model, glm::vec4(float(f), float(layerBase + f), 0.0f, 0.0f), glm::vec4(0.0f) });
                        runMesh.push_back(c->mesh);
                    }
                drawInstances();
                rhi::D().EndRenderPass();
            }
        }

        GPUShadowData sd;
        for (int f = 0; f < 6; f++) sd.lightSpaceMatrices[f] = views[f];
        sd.lightIndex = cand.lightBufIdx;
        sd.farPlane = farPlane;
        sd.sourceRadius = cand.light->sourceRadius;
        sd.pad = 0;
        shadowDataVec.push_back(sd);
        shadowIdx++;
    }

    if (m_shadowLayerFromVS) rhi::D().EndRenderPass();

    m_shadowCount = shadowIdx;
    m_shadowSlice = rhi::D().AllocTransient(shadowDataVec.data(), sizeof(GPUShadowData) * shadowDataVec.size());
}

// Cascaded shadow maps: the camera frustum from its near plane to the shadow distance is split into slices, and each
// gets an ortho map fitted to the slice's bounding sphere. A sphere keeps the map size constant however the camera
// turns, and snapping its centre to whole texels keeps edges from shimmering as the camera moves. No depth bias:
// it is receiver-side in the shader. The pipelines' depth clamp keeps casters in front of the near plane (outside the view).
void RenderSystem::DirShadowPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view, const glm::mat4& projection, float cameraNear, float cameraFar, bool probeCapture)
{
    // No dir light (or it doesn't cast) → params.x stays 0 and the shader treats it as unshadowed.
    if (m_cpuDirLight.colorEnabled.a < 0.5f || !m_dirLightCastsShadows || m_dirCascadeCount <= 0)
        return;

    const auto& rs = RenderSettings::instance();
    const int   res = m_dirShadowRes;
    // A probe capture (6 faces, low resolution) gets one cascade over the whole shadow distance: the full set for every
    // face multiplied the cost of a capture.
    const int   cascades = probeCapture ? 1 : m_dirCascadeCount;
    const float shadowFar = std::max(std::min(cameraFar, rs.getDirShadowDistance()), cameraNear + 1.0f);

    // How far beyond each cascade's sphere, toward the light, casters still get their real depth (past that they're
    // clamped to the near plane: still drawn, only their distance for the penumbra is off).
    constexpr float kCasterReach = 100.0f;
    // Split scheme blend: 0 = even slices, 1 = logarithmic (most resolution near the camera).
    constexpr float kSplitLambda = 0.5f;

    glm::vec3 lightDir = glm::normalize(glm::vec3(m_cpuDirLight.directionIntensity));
    glm::vec3 up = (glm::abs(lightDir.y) > 0.99f) ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);
    const glm::mat4 lightRot = glm::lookAt(glm::vec3(0.0f), lightDir, up);
    const glm::mat4 invLightRot = glm::inverse(lightRot);

    // Frustum edges in world space: corner ray i runs from nearC[i] (camera near) to farC[i] (camera far). View depth
    // is linear along each ray, so a slice [d0, d1] is a lerp between them.
    const glm::mat4 invVP = glm::inverse(projection * view);
    const glm::vec2 ndc[4] = { {-1, -1}, {1, -1}, {1, 1}, {-1, 1} };
    glm::vec3 nearC[4], farC[4];
    for (int i = 0; i < 4; i++) {
        glm::vec4 n = invVP * glm::vec4(ndc[i], 0.0f, 1.0f);
        glm::vec4 f = invVP * glm::vec4(ndc[i], 1.0f, 1.0f);
        nearC[i] = glm::vec3(n) / n.w;
        farC[i] = glm::vec3(f) / f.w;
    }

    rhi::Device& dev = rhi::D();
    // Casters gathered once (model + world bounding sphere); each cascade then draws only those inside its box.
    struct DirCaster { const Mesh* mesh; glm::mat4 model; glm::vec3 center; float radius; bool bounded; };
    static std::vector<DirCaster> casters;   // render thread only; capacity reused
    casters.clear();
    for (auto [entity, meshC, xf] : meshQuery) {
        if (!meshC->enabled || !meshC->mesh || !meshC->castShadows || meshC->additive) continue;
        if (probeCapture && !meshC->reflectionProbeVisible) continue;
        DirCaster c{ meshC->mesh.get(), xf->getModelMatrix(), glm::vec3(0.0f), 0.0f, false };
        c.bounded = meshC->mesh->worldBoundingSphere(c.model, c.center, c.radius);
        casters.push_back(c);
    }

    float sliceNear = cameraNear;
    for (int c = 0; c < cascades; c++) {
        const float t = float(c + 1) / float(cascades);
        const float logSplit = cameraNear * std::pow(shadowFar / cameraNear, t);
        const float evenSplit = cameraNear + (shadowFar - cameraNear) * t;
        const float sliceFar = glm::mix(evenSplit, logSplit, kSplitLambda);

        const float t0 = (sliceNear - cameraNear) / (cameraFar - cameraNear);
        const float t1 = (sliceFar - cameraNear) / (cameraFar - cameraNear);
        glm::vec3 corners[8];
        glm::vec3 center(0.0f);
        for (int i = 0; i < 4; i++) {
            corners[i] = glm::mix(nearC[i], farC[i], t0);
            corners[i + 4] = glm::mix(nearC[i], farC[i], t1);
            center += corners[i] + corners[i + 4];
        }
        center /= 8.0f;
        float radius = 0.0f;
        for (const glm::vec3& p : corners) radius = std::max(radius, glm::length(p - center));
        radius = std::ceil(radius * 16.0f) / 16.0f; // quantised: tiny per-frame changes would rescale the texel grid

        const float texelWorld = 2.0f * radius / float(res);
        glm::vec3 centerLS = glm::vec3(lightRot * glm::vec4(center, 1.0f));
        centerLS.x = std::floor(centerLS.x / texelWorld) * texelWorld;
        centerLS.y = std::floor(centerLS.y / texelWorld) * texelWorld;
        center = glm::vec3(invLightRot * glm::vec4(centerLS, 1.0f));

        const float depthRange = 2.0f * radius + kCasterReach;
        const glm::mat4 lightView = glm::lookAt(center - lightDir * (radius + kCasterReach), center, up);
        const glm::mat4 lightProj = glm::orthoRH_ZO(-radius, radius, -radius, radius, 0.0f, depthRange);
        const glm::mat4 lightSpace = lightProj * lightView;

        m_cpuDirLight.lightSpaceMatrices[c] = lightSpace;
        m_cpuDirLight.cascadeTexelWorld[c] = texelWorld;
        m_cpuDirLight.cascadeDepthRange[c] = depthRange;

        rhi::RenderPassDesc pass;
        pass.name = "DirShadows";
        pass.depth.texture = m_dirShadowTex;
        pass.depth.load = rhi::LoadOp::Clear;
        pass.depth.layer = c;
        dev.BeginRenderPass(pass);
        PassUniforms::DirShadow uniforms{};
        uniforms.lightSpaceMatrix = lightSpace;
        auto drawOne = [&](rhi::Pipeline pipe, const DirCaster& caster) {
            dev.SetPipeline(pipe);
            uniforms.model = caster.model;
            dev.SetConstants(rhi::ConstantSlot::Draw, uniforms);
            caster.mesh->draw();   // BLEND submeshes cast no shadow
        };

        static std::vector<const DirCaster*> batched;   // render thread only; capacity reused
        static std::vector<const DirCaster*> masked;    // casters with a MASK submesh: alpha-tested shader
        batched.clear();
        masked.clear();
        for (const DirCaster& c : casters) {
            // Outside the cascade's ortho box: beside it (x/y) or beyond its far side. Not on the near side: depth
            // clamp keeps casters between the light and the near plane, and those still shadow the slice.
            if (c.bounded) {
                const glm::vec3 v = glm::vec3(lightView * glm::vec4(c.center, 1.0f));
                const float reach = radius + c.radius;
                if (std::abs(v.x) > reach || std::abs(v.y) > reach || -v.z - c.radius > depthRange) continue;
            }
            if (c.mesh->hasMaskedSubMesh() && m_dirShadowPipeMasked) { masked.push_back(&c); continue; }
            if (m_dirShadowPipeInstanced && c.mesh->geometry()) { batched.push_back(&c); continue; }
            drawOne(m_dirShadowPipe, c);
        }
        for (const DirCaster* m : masked) drawOne(m_dirShadowPipeMasked, *m);

        // Casters sharing a MeshBuffer (the pillars, the tiles): one instanced draw per buffer.
        if (!batched.empty()) {
            std::stable_sort(batched.begin(), batched.end(), [](const DirCaster* a, const DirCaster* b) {
                return a->mesh->geometry() < b->mesh->geometry();
            });
            static std::vector<InstancedVariant::Instance> instances;
            instances.clear();
            for (const DirCaster* c : batched)
                instances.push_back({ c->model, glm::vec4(0.0f), glm::vec4(0.0f) });

            dev.SetPipeline(m_dirShadowPipeInstanced);
            dev.SetConstants(rhi::ConstantSlot::Draw, uniforms);
            for (size_t i = 0; i < batched.size();) {
                size_t j = i + 1;
                const rhi::Buffer geometry = batched[i]->mesh->geometry();
                while (j < batched.size() && batched[j]->mesh->geometry() == geometry) ++j;
                batched[i]->mesh->drawInstanced(UploadInstances(instances, i, j - i), static_cast<int>(j - i));
                i = j;
            }
        }
        dev.EndRenderPass();

        sliceNear = sliceFar;
    }
    m_cpuDirLight.params.x = float(cascades);

    // Again with the cascades in it.
    m_dirLightSlice = dev.AllocTransient(&m_cpuDirLight, sizeof(GPUDirLight));
}

// Forward+: one 16x16 work group per tile writes the tile's light list (see LightGrid.hpp). The depth bounds come
// from the GBuffer when it ran this frame; without it the tiles span near..far (side planes only).
void RenderSystem::LightCullPass(const glm::mat4& view, const glm::mat4& projection)
{
    m_lightGridReady = false;
    if (!m_lightCullPipe || m_screenW <= 0 || m_screenH <= 0)
        return;

    const int tilesX = (m_screenW + LightGrid::kTileSize - 1) / LightGrid::kTileSize;
    const int tilesY = (m_screenH + LightGrid::kTileSize - 1) / LightGrid::kTileSize;
    if (!m_lightGridSSBO || tilesX != m_lightGridTilesX || tilesY != m_lightGridTilesY) {
        const size_t bytes = (size_t)tilesX * tilesY * LightGrid::kWordsPerTile * sizeof(uint32_t);
        rhi::Release(m_lightGridSSBO);
        m_lightGridSSBO = rhi::D().CreateBuffer(bytes, rhi::BufferStorage, rhi::BufferMemory::GpuOnly, nullptr, "LightGrid");
        m_lightGridTilesX = tilesX;
        m_lightGridTilesY = tilesY;
    }

    const bool useDepth = m_gbufferDepthReady && m_gbufferDepthTex;
    const rhi::Texture depth = useDepth ? m_gbufferDepthTex : m_whiteTex;
    LightGrid::CullPass c{};
    c.view = view;
    c.invProjection = glm::inverse(projection);
    c.screenSize = glm::ivec2(m_screenW, m_screenH);
    c.useDepth = useDepth ? 1 : 0;
    c.lightCount = m_lightCount;
    c.tilesX = tilesX;

    using E = rhi::BindEntry;
    rhi::Device& d = rhi::D();
    rhi::ComputePassDesc pass;
    pass.name = "LightCull";
    pass.reads = { depth };
    pass.bufferWrites = { m_lightGridSSBO };
    d.BeginComputePass(pass);
    d.SetPipeline(m_lightCullPipe);
    d.SetResources(rhi::kSetResources, { E::Tex(LightGrid::kCullDepth, depth), E::Ssbo(LightGrid::kCullLights, m_lightSlice),
        E::Ssbo(LightGrid::kCullGrid, m_lightGridSSBO) });
    d.SetConstants(rhi::ConstantSlot::Draw, c);
    d.Dispatch((uint32_t)tilesX, (uint32_t)tilesY, 1);
    d.EndComputePass();
    m_lightGridReady = true;
}

std::vector<rhi::Texture> RenderSystem::LightingReads(bool probeCapture) const
{
    std::vector<rhi::Texture> r = { m_shadowCubeArray, m_dirShadowTex, m_envPrefiltered, m_envBrdfLUT };
    if (!probeCapture) r.push_back(m_ssaoBlurTex);
    return r;
}

void RenderSystem::BindLightingInputs(bool probeCapture, const glm::vec3& cameraPos)
{
    using E = rhi::BindEntry;
    using namespace RenderLayouts;
    const std::vector<E> entries = {
        E::Ubo(kUboFrame, FrameUniformsFor(cameraPos, probeCapture)),
        E::Ubo(kUboDirLight, m_dirLightSlice),
        E::Ssbo(kSsboLights, probeCapture ? m_captureLightSlice : m_lightSlice),
        E::Ssbo(kSsboShadows, m_shadowSlice),
        // Point light shadows twice: raw depth for the PCSS blocker search, and through a depth-compare sampler that
        // gives each PCF tap a hardware-filtered (bilinear) comparison. The same for the directional cascades.
        E::Tex(kTexPointShadow, m_shadowCubeArray),
        E::Tex(kTexPointShadowCmp, m_shadowCubeArray, m_shadowCmpSampler),
        E::Tex(kTexDirShadow, m_dirShadowTex),
        E::Tex(kTexDirShadowCmp, m_dirShadowTex, m_dirShadowCmpSampler),
        // Screen-space AO (all 1.0 when SSAO is off; the 1x1 white texture when its targets aren't allocated). A probe
        // capture is another viewpoint: this frame's AO doesn't apply to it.
        E::Tex(kTexSSAO, (!probeCapture && m_ssaoBlurTex) ? m_ssaoBlurTex : m_whiteTex),
        // Null while there's no map: uEnvEnabled is 0 then and the shaders never sample them.
        E::Tex(kTexEnvPrefiltered, m_envPrefiltered),
        E::Tex(kTexEnvBrdfLut, m_envBrdfLUT),
        E::Ssbo(kSsboEnvProbes, m_envProbeSlice),
        // Forward+ tile lists: the shaders only read them with uLightGridEnabled set.
        E::Ssbo(kSsboLightGrid, m_lightGridSSBO),
    };
    rhi::D().SetResources(rhi::kSetFrame, entries, RenderLayouts::Frame());
}

rhi::BufferSlice RenderSystem::FrameUniformsFor(const glm::vec3& cameraPos, bool probeCapture) const
{
    // Pipeline state every lit material reads, once per viewpoint instead of ~20 uniforms per material per draw.
    const auto& rs = RenderSettings::instance();
    FrameUniforms::Block b{};
    b.cameraPos = cameraPos;
    b.shadowCount = probeCapture ? 0 : m_shadowCount;
    b.lightCount = probeCapture ? m_captureLightCount : m_lightCount;
    b.shadowRes = m_shadowRes;
    b.dirShadowRes = m_dirShadowRes;
    b.ssaoScale = probeCapture ? 1 : m_ssaoScale;
    // PCSS taps (x/y: point blocker search / PCF, z/w: directional), from the shadow filter quality.
    b.shadowSamples = glm::ivec4(rs.getShadowBlockerSamples(), rs.getPointShadowPCFSamples(),
        rs.getShadowBlockerSamples(), rs.getDirShadowPCFSamples());
    // A probe capture is another viewpoint and resolution: the tile lists don't apply to it.
    b.lightGridEnabled = (!probeCapture && m_lightGridReady) ? 1 : 0;
    b.lightGridTilesX = m_lightGridTilesX;
    b.envEnabled = EnvironmentActive() ? 1 : 0;
    b.envProbeCount = probeCapture ? 0 : m_envProbeCount;
    b.envMaxLod = (float)std::max(m_envMips - 1, 0);
    b.envIntensity = rs.getEnvIntensity();
    b.envDebugView = (!probeCapture && rs.getEnvDebugView()) ? 1 : 0;
    b.envSkyStandIn = kEnvSkyStandInReflection;

    return rhi::D().AllocTransient(&b, sizeof(b));
}

void RenderSystem::ShadingPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec3& cameraPos)
{
    rhi::Device& d = rhi::D();
    const bool msaa = m_msaaSamples > 1;

    // Depth reuse: the GBuffer already holds the depth of the nearest opaque surface per pixel (same meshes, same
    // order), so start from it and shade only that surface: each pixel runs the lighting (point loop, PCSS) once,
    // whatever the overdraw (m_passShadingReuse). Not with MSAA: the GBuffer depth is single-sampled and can't feed the
    // multisampled target.
    const bool reuseDepth = m_gbufferDepthReady && !msaa;
    if (reuseDepth)
        d.CopyTexture(m_gbufferDepthTex, 0, 0, 0, 0, m_hdrDepthTex, 0, 0, 0, 0, m_screenW, m_screenH);

    rhi::RenderPassDesc pass;
    pass.name = "Shading";
    rhi::ColorTarget color;
    color.texture = msaa ? m_msaaColorTex : m_hdrColorTex;
    color.load = rhi::LoadOp::Clear;
    color.clear = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    pass.depth.texture = msaa ? m_msaaDepthTex : m_hdrDepthTex;
    pass.depth.load = reuseDepth ? rhi::LoadOp::Load : rhi::LoadOp::Clear;
    if (msaa) {
        // Only the resolved scene is used from here on.
        color.resolve = m_hdrColorTex;
        color.store = rhi::StoreOp::DontCare;
        pass.depth.resolve = m_hdrDepthTex;
        pass.depth.store = rhi::StoreOp::DontCare;
    }
    pass.colors = { color };
    pass.reads = LightingReads(false);
    if (m_skyBackgroundOn) pass.reads.push_back(m_envSkySource);
    d.BeginRenderPass(pass);
    BindLightingInputs(false, cameraPos);

    // Additive meshes are left out here: see AdditivePass.
    static std::vector<OpaqueDraw> draws; // render thread only; kept to reuse its capacity
    GatherOpaqueNearestFirst(meshQuery, cameraPos, ViewFrustum(projection * view), draws);
    static std::vector<DrawItem> items;   // render thread only; capacity reused
    items.clear();
    for (const OpaqueDraw& o : draws)
        items.push_back({ o.meshC, o.transform->getModelMatrix() });
    // The 121 pillars and 25 tiles share their MeshBuffer and the default Material: one instanced draw each.
    DrawItemsBatched(items, view, projection, cameraPos, reuseDepth ? m_passShadingReuse : m_passShading, false);
    DrawSkyBackground(view, projection);
    d.EndRenderPass();
}

// Light-only meshes (MeshComponent::additive) summed on the shaded scene after ShadingPass: depth-tested against the
// resolved depth, no depth write, (SRC_ALPHA, ONE) so order doesn't matter; stays HDR for bloom.
void RenderSystem::AdditivePass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec3& cameraPos)
{
    // The visible additive meshes, gathered first so there is no pass when none are on screen (most of the 220 beams
    // are off-screen at the follow camera's distance).
    const ViewFrustum frustum(projection * view);
    static std::vector<DrawItem> visible;   // render thread only; capacity reused
    visible.clear();
    for (auto [entity, meshC, transform] : meshQuery) {
        if (!meshC->enabled || !meshC->mesh || !meshC->additive) continue;
        const glm::mat4 model = transform->getModelMatrix();
        if (!frustum.MeshVisible(*meshC->mesh, model)) continue;
        visible.push_back({ meshC, model });
    }
    if (visible.empty()) return;

    rhi::D().BeginRenderPass(ScenePass("Additive"));
    // The laser beams share one Material (their state is in MeshComponent::instanceParams): one instanced draw.
    DrawItemsBatched(visible, view, projection, cameraPos, m_passAdditive, true);
    rhi::D().EndRenderPass();
}

// glTF BLEND submeshes: not in the GBuffer, the shadow maps or ShadingPass. Drawn here over the finished opaque scene
// (resolved depth), farthest mesh first so they composite in order, depth-tested without writing depth, with the
// default lighting: the shader skips the SSAO and the Forward+ tile lists for them (both describe the opaque surface
// behind) and outputs the base colour's alpha. Sorting is per mesh, not per triangle: interpenetrating transparent
// meshes, or one mesh seen through itself, can still composite out of order.
void RenderSystem::TransparentPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec3& cameraPos)
{
    struct BlendDraw { MeshComponent* meshC; glm::mat4 model; float dist; };
    static std::vector<BlendDraw> draws;   // render thread only; capacity reused
    draws.clear();
    const ViewFrustum frustum(projection * view);
    for (auto [entity, meshC, transform] : meshQuery) {
        if (!meshC->enabled || !meshC->mesh || meshC->additive || !meshC->mesh->hasBlendSubMesh()) continue;
        const glm::mat4 model = transform->getModelMatrix();
        if (!frustum.MeshVisible(*meshC->mesh, model)) continue;
        glm::vec3 c;
        float r;
        const float dist = meshC->mesh->worldBoundingSphere(model, c, r)
            ? glm::length(c - cameraPos) : glm::length(glm::vec3(model[3]) - cameraPos);
        draws.push_back({ meshC, model, dist });
    }
    if (draws.empty()) return;
    std::stable_sort(draws.begin(), draws.end(), [](const BlendDraw& a, const BlendDraw& b) { return a.dist > b.dist; });

    rhi::RenderPassDesc pass = ScenePass("Transparent");
    pass.reads = LightingReads(false);
    rhi::D().BeginRenderPass(pass);
    BindLightingInputs(false, cameraPos);
    for (const BlendDraw& d : draws) {
        Material* mat = d.meshC->mesh->getMaterial();
        if (mat && mat->bind(m_passTransparent, DrawBlock(d.model, view, projection, d.meshC->instanceParams)))
            d.meshC->mesh->draw(Mesh::SubMeshFilter::Blend);
    }
    rhi::D().EndRenderPass();
}

// SSR at its resolution scale: sanitised reduced-res scene copy (+ mips for rough surfaces), trace into m_ssrTraceTex,
// then a full-res depth-aware composite onto the HDR scene.
void RenderSystem::SSRPass(const glm::mat4& projection)
{
    const auto& rs = RenderSettings::instance();
    using E = rhi::BindEntry;
    const glm::mat4 invProjection = glm::inverse(projection);

    // 1. Sanitised reduced-res copy of the scene (see the copy shader), then its mip chain.
    PassUniforms::SsrCopy copy{};
    copy.maxLuminance = 64.0f;   // well past tonemap white (~11): reflections of emissive stuff still bloom, without one pixel dominating a mip
    FullscreenPass("SSRSceneCopy", m_ssrSceneTex, m_ssrCopyPipe, { E::Tex(0, m_hdrColorTex) }, copy);
    rhi::D().GenerateMips(m_ssrSceneTex);

    // 2. Trace at the SSR resolution. Cleared first: pixels without a hit discard and must read as "no reflection",
    // alpha included (alpha 1 would make the composite wipe the scene to black wherever there is no reflection).
    PassUniforms::Ssr c{};
    c.projection = projection;
    c.invProjection = invProjection;
    c.scale = m_ssrScale;
    c.steps = rs.getSSRSteps();
    c.maxDistance = rs.getSSRMaxDistance();
    c.thickness = rs.getSSRThickness();
    c.maxRoughness = rs.getSSRMaxRoughness();
    c.intensity = rs.getSSRIntensity();
    c.maxLod = (float)(m_ssrSceneMips - 1);
    FullscreenPass("SSRTrace", m_ssrTraceTex, m_ssrPipe,
        { E::Tex(0, m_ssrSceneTex), E::Tex(1, m_gbufferDepthTex), E::Tex(2, m_gbufferNormalTex), E::Tex(3, m_gbufferMaterialTex),
          E::Tex(4, m_gbufferAlbedoTex), E::Tex(5, SSRLinearDepthTex()) }, c, rhi::LoadOp::Clear);

    // 3. Full-res composite, blended over the scene.
    PassUniforms::SsrComposite k{};
    k.invProjection = invProjection;
    k.scale = m_ssrScale;
    FullscreenPass("SSRComposite", m_hdrColorTex, m_ssrCompositePipe,
        { E::Tex(0, m_ssrTraceTex), E::Tex(1, SSRLinearDepthTex()), E::Tex(2, m_gbufferDepthTex) }, k, rhi::LoadOp::Load);
}

// Velocity -> tile max -> neighbour max -> gather (see CompileMotionBlurShaders). Reads a copy of the HDR scene and
// writes the blurred result back into it, only where something near moves (the gather discards elsewhere).
void RenderSystem::MotionBlurPass(const glm::mat4& viewProjection, float deltaTime)
{
    const auto& rs = RenderSettings::instance();
    // First frame: no previous camera to compare with. Strength 0: nothing to blur.
    if (!m_hasPrevViewProjection || rs.getMotionBlurStrength() <= 0.0f)
        return;
    using E = rhi::BindEntry;

    // Shutter open for strength x a 60 FPS frame; expressed relative to this frame so the blur length is the same
    // at any frame rate.
    const float shutterSeconds = rs.getMotionBlurStrength() / 60.0f;

    // 1. Velocity (camera + object), as a clamped blur radius in pixels.
    PassUniforms::BlurVelocity v{};
    v.invViewProjection = glm::inverse(viewProjection);
    v.prevViewProjection = m_prevViewProjection;
    v.exposureScale = shutterSeconds / std::max(deltaTime, 1e-4f);
    v.maxRadius = (float)m_mbTile;
    FullscreenPass("BlurVelocity", m_mbVelocityTex, m_mbVelocityPipe, { E::Tex(0, m_gbufferDepthTex), E::Tex(1, m_gbufferVelocityTex) }, v);

    // 2. Largest velocity per tile.
    PassUniforms::BlurTileMax t{};
    t.tile = m_mbTile;
    FullscreenPass("BlurTileMax", m_mbTileMaxTex, m_mbTileMaxPipe, { E::Tex(0, m_mbVelocityTex) }, t);

    // 3. ...and over each tile's 3x3 neighbourhood: any blur that can reach a pixel starts at most one tile away. (No
    // parameters of its own.)
    FullscreenPass("BlurNeighborMax", m_mbNeighborMaxTex, m_mbNeighborMaxPipe, { E::Tex(0, m_mbTileMaxTex) }, t);

    // 4. Source copy of the scene: the gather reads it while writing into the scene.
    rhi::D().CopyTexture(m_hdrColorTex, 0, 0, 0, 0, m_mbSourceTex, 0, 0, 0, 0, m_screenW, m_screenH);

    // 5. Gather.
    PassUniforms::BlurGather g{};
    g.depthScale = m_ssaoScale;
    g.tile = m_mbTile;
    g.samples = rs.getMotionBlurSamples();
    FullscreenPass("BlurGather", m_hdrColorTex, m_mbGatherPipe,
        { E::Tex(0, m_mbSourceTex), E::Tex(1, m_mbVelocityTex), E::Tex(2, m_mbNeighborMaxTex), E::Tex(3, m_linearDepthTex) },
        g, rhi::LoadOp::Load);
}

void RenderSystem::TonemapPass()
{
    const auto& rs = RenderSettings::instance();
    using E = rhi::BindEntry;
    const bool bloomOn = rs.getBloomEnabled() && m_bloomPingTex;

    PassUniforms::Tonemap c{};
    c.bloomStrength = rs.getBloomStrength();
    c.exposure = rs.getExposure();
    c.gamma = rs.getGamma();
    c.A = rs.getFilmicShoulder();
    c.B = rs.getFilmicLinearStrength();
    c.C = rs.getFilmicLinearAngle();
    c.D = rs.getFilmicToeStrength();
    c.E = rs.getFilmicToeNumerator();
    c.F = rs.getFilmicToeDenominator();
    c.W = rs.getFilmicLinearWhite();
    c.bloomEnabled = bloomOn ? 1 : 0;
    c.filmicEnabled = rs.getFilmicEnabled() ? 1 : 0;
    FullscreenPass("Tonemap", m_ldrTex, m_tonemapPipe,
        { E::Tex(0, m_hdrColorTex), E::Tex(1, bloomOn ? m_bloomPingTex : m_whiteTex) }, c);
}

void RenderSystem::BloomPass()
{
    const auto& rs = RenderSettings::instance();
    using E = rhi::BindEntry;
    const glm::vec2 halfTexel(1.0f / float(std::max(1, m_screenW / 2)), 1.0f / float(std::max(1, m_screenH / 2)));

    PassUniforms::BloomThreshold t{};
    t.threshold = rs.getBloomThreshold();
    FullscreenPass("BloomThreshold", m_bloomThreshTex, m_bloomThreshPipe, { E::Tex(0, m_hdrColorTex) }, t);

    auto kawase = [&](rhi::Texture src, rhi::Texture dst, const glm::vec2& texel, int iteration) {
        PassUniforms::BloomKawase k{};
        k.texelSize = texel;
        k.iteration = iteration;
        FullscreenPass("BloomBlur", dst, m_bloomKawasePipe, { E::Tex(0, src) }, k);
    };
    kawase(m_bloomThreshTex, m_bloomPingTex, glm::vec2(1.0f / float(m_screenW), 1.0f / float(m_screenH)), 0);

    // Ping-pong; the result ends in m_bloomPingTex.
    rhi::Texture src = m_bloomPingTex, dst = m_bloomPongTex;
    const int passes = rs.getBloomPasses();
    for (int i = 1; i <= passes; ++i) {
        kawase(src, dst, halfTexel, i);
        std::swap(src, dst);
    }
    if (src != m_bloomPingTex) kawase(m_bloomPongTex, m_bloomPingTex, halfTexel, 0);
}

// Draws the render-resolution LDR image over `target`. In Bilinear mode that is the window, sampling with vUV
// (bilinear), so a render resolution different from the window's is scaled here for free. For Nearest/FSR it is the
// pre-scale target at render resolution (anti-aliasing has to happen before the scale). Texel sizes stay those of the
// render resolution, which is what the FXAA edge search is defined in.
void RenderSystem::FXAAPass(rhi::Texture target)
{
    const auto& rs = RenderSettings::instance();

    // No FXAA: a plain bilinear copy, exact at the same size.
    if (!rs.getFXAAEnabled()) {
        CopyPass(m_ldrTex, target, false);
        return;
    }
    PassUniforms::Fxaa c{};
    c.texelSize = glm::vec2(1.0f / float(m_screenW), 1.0f / float(m_screenH));
    c.subpix = rs.getFXAASubpix();
    c.edgeThreshold = rs.getFXAAEdgeThreshold();
    c.edgeThresholdMin = rs.getFXAAEdgeThresholdMin();
    FullscreenPass("FXAA", target, m_fxaaPipe, { rhi::BindEntry::Tex(0, m_ldrTex) }, c);
}

// At native resolution there is nothing to scale, so every mode is the plain Bilinear path (no extra targets). FSR
// only upscales (EASU is a 1x-4x area filter): at a higher render resolution it falls back to Bilinear; NIS too, and
// also past 2x per axis (NVScalerUpdateConfig rejects it); Nearest works both ways.
UpscaleMode RenderSystem::ActiveUpscaleMode() const
{
    if (m_screenW == m_outputW && m_screenH == m_outputH) return UpscaleMode::Bilinear;

    const bool upscaling = m_screenW <= m_outputW && m_screenH <= m_outputH;
    switch (RenderSettings::instance().getUpscaleMode()) {
    case UpscaleMode::Nearest:
        return UpscaleMode::Nearest;
    case UpscaleMode::FSR1:
        if (m_fsrEasuPipe && m_fsrRcasPipe && upscaling)
            return UpscaleMode::FSR1;
        return UpscaleMode::Bilinear;
    case UpscaleMode::NIS:
        if (m_nisPipe && upscaling && m_screenW * 2 >= m_outputW && m_screenH * 2 >= m_outputH)
            return UpscaleMode::NIS;
        return UpscaleMode::Bilinear;
    default:
        return UpscaleMode::Bilinear;
    }
}

// Nearest: each target pixel takes the one source pixel it falls in, no filtering.
void RenderSystem::CopyPass(rhi::Texture sourceTex, rhi::Texture target, bool nearest)
{
    PassUniforms::Copy c{};
    c.nearest = nearest ? 1 : 0;
    FullscreenPass("Copy", target, m_copyPipe, { rhi::BindEntry::Tex(0, sourceTex) }, c);
}

// AMD FSR 1: EASU scales inputTex (render resolution, tonemapped and anti-aliased) to the output resolution, then
// RCAS sharpens it into the window.
void RenderSystem::FSRPass(rhi::Texture inputTex)
{
    const auto& rs = RenderSettings::instance();

    PassUniforms::FsrEasu easu{};
    FsrEasuCon(easu.con0, easu.con1, easu.con2, easu.con3,
        static_cast<AF1>(m_screenW), static_cast<AF1>(m_screenH),   // viewport inside the input: all of it
        static_cast<AF1>(m_screenW), static_cast<AF1>(m_screenH),   // input texture size
        static_cast<AF1>(m_outputW), static_cast<AF1>(m_outputH));  // output size
    FullscreenPass("FSR EASU", m_upscaleOutTex, m_fsrEasuPipe, { rhi::BindEntry::Tex(0, inputTex) }, easu);

    // RCAS. The SDK's sharpness is in stops of reduction (0 = maximum); the setting is 0..1 with 1 = maximum, mapped
    // over 0..2 stops (2 stops is already very soft).
    PassUniforms::FsrRcas rcas{};
    FsrRcasCon(rcas.con, (1.0f - rs.getFSRSharpness()) * 2.0f);
    FullscreenPass("FSR RCAS", rhi::D().BackBuffer(), m_fsrRcasPipe, { rhi::BindEntry::Tex(0, m_upscaleOutTex) }, rcas);
}

// NVIDIA Image Scaling: one NVScaler dispatch scales and sharpens inputTex (render resolution, tonemapped and
// anti-aliased, display space as the SDK asks) into the upscale output target, then an exact copy puts it in the
// window. One work group per NIS_BLOCK_WIDTH x NIS_BLOCK_HEIGHT output block.
void RenderSystem::NISPass(rhi::Texture inputTex)
{
    NISConfig config{};
    if (!NVScalerUpdateConfig(config, RenderSettings::instance().getNISSharpness(),
            0, 0, m_screenW, m_screenH, m_screenW, m_screenH,     // input viewport: all of it
            0, 0, m_outputW, m_outputH, m_outputW, m_outputH)) {  // output viewport: all of it
        // Out of NIS's 1x-2x range (ActiveUpscaleMode already filters it): plain bilinear instead.
        CopyPass(inputTex, rhi::D().BackBuffer(), false);
        return;
    }

    using E = rhi::BindEntry;
    rhi::Device& d = rhi::D();
    rhi::ComputePassDesc pass;
    pass.name = "NIS";
    pass.reads = { inputTex };
    pass.writes = { m_upscaleOutTex };
    d.BeginComputePass(pass);
    d.SetPipeline(m_nisPipe);
    d.SetResources(rhi::kSetResources, { E::Tex(0, inputTex, m_nisSampler), E::Tex(1, m_nisCoefScaleTex), E::Tex(2, m_nisCoefUsmTex),
        E::Image(3, m_upscaleOutTex) });
    d.SetConstants(rhi::ConstantSlot::Draw, config);
    d.Dispatch((m_outputW + m_nisBlockW - 1) / m_nisBlockW, (m_outputH + m_nisBlockH - 1) / m_nisBlockH, 1);
    d.EndComputePass();

    CopyPass(m_upscaleOutTex, rhi::D().BackBuffer(), false);
}
