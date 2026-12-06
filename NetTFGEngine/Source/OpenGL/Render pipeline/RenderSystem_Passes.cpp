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

void RenderSystem::BeginInstanceFrame()
{
    m_instanceOffset = 0;
    if (!m_instanceVBO) return;
    // Orphan: last frame's batches may still be reading the old store.
    glBindBuffer(GL_ARRAY_BUFFER, m_instanceVBO);
    glBufferData(GL_ARRAY_BUFFER, m_instanceCapacity, nullptr, GL_STREAM_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

GLintptr RenderSystem::UploadInstances(const InstancedVariant::Instance* data, size_t count)
{
    const GLsizeiptr bytes = static_cast<GLsizeiptr>(count * sizeof(InstancedVariant::Instance));
    if (!m_instanceVBO) glGenBuffers(1, &m_instanceVBO);
    glBindBuffer(GL_ARRAY_BUFFER, m_instanceVBO);
    if (m_instanceOffset + bytes > m_instanceCapacity) {
        // Full: a fresh, bigger store (draws already issued keep reading the old one), so the next frames fit.
        m_instanceCapacity = std::max<GLsizeiptr>(std::max<GLsizeiptr>(m_instanceCapacity * 2, bytes * 2), 64 * 1024);
        glBufferData(GL_ARRAY_BUFFER, m_instanceCapacity, nullptr, GL_STREAM_DRAW);
        m_instanceOffset = 0;
    }
    glBufferSubData(GL_ARRAY_BUFFER, m_instanceOffset, bytes, data);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    const GLintptr at = m_instanceOffset;
    m_instanceOffset += bytes;
    return at;
}

namespace {
struct BatchKeyHash {
    size_t operator()(const std::pair<GLuint, const Material*>& k) const {
        return std::hash<const void*>()(k.second) ^ (static_cast<size_t>(k.first) * 0x9E3779B97F4A7C15ull);
    }
};
}

void RenderSystem::DrawItemsBatched(const std::vector<DrawItem>& items, const glm::mat4& view,
    const glm::mat4& projection, const glm::vec3& cameraPos, bool additive)
{
    // Group by (MeshBuffer VAO, Material), groups in order of their first item. Render thread only: the containers
    // are static to keep their capacity.
    static std::unordered_map<std::pair<GLuint, const Material*>, int, BatchKeyHash> groupOf;
    static std::vector<std::vector<int>> members;
    static std::vector<InstancedVariant::Instance> instances;
    groupOf.clear();
    int groupCount = 0;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const Mesh* mesh = items[i].meshC->mesh.get();
        const GLuint vao = mesh->bufferVAO();
        int g;
        auto key = std::make_pair(vao, static_cast<const Material*>(mesh->getMaterial()));
        auto it = vao ? groupOf.find(key) : groupOf.end();
        if (it != groupOf.end()) {
            g = it->second;
        } else {
            g = groupCount++;
            if (vao) groupOf.emplace(key, g);
            if (static_cast<int>(members.size()) < groupCount) members.emplace_back();
            members[g].clear();
        }
        members[g].push_back(i);
    }

    for (int g = 0; g < groupCount; ++g) {
        const std::vector<int>& m = members[g];
        const Mesh* lead = items[m[0]].meshC->mesh.get();
        // A material whose shader failed to compile binds nothing: drawing anyway would run the PREVIOUS program with
        // this mesh and garbage uniforms (colourful blobs on drivers that reject the shader). Skip it.
        Material* mat = lead->getMaterial();
        if (!mat || !mat->getProgram()) continue;

        // Optional: an additive shader that never looks at the camera is fine too.
        if (additive) mat->setVec3IfPresent("uCameraPos", cameraPos);
        // Raymarched volumes need the camera in each mesh's local space: one by one.
        const bool perMeshCamera = additive && mat->hasUniform("uCameraPosLocal");

        if (m.size() >= 2 && !perMeshCamera && mat->hasInstancedProgram() && lead->canDrawInstanced()) {
            instances.clear();
            for (int idx : m) {
                const DrawItem& d = items[idx];
                instances.push_back({ d.model, d.meshC->instanceParams[0], d.meshC->instanceParams[1] });
            }
            const GLintptr offset = UploadInstances(instances.data(), instances.size());
            mat->bindInstanced(view, projection);
            if (additive) lead->drawGeometryInstanced(m_instanceVBO, offset, static_cast<GLsizei>(m.size()));
            else          lead->drawInstanced(m_instanceVBO, offset, static_cast<GLsizei>(m.size()));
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
            mat->bind(d.model, view, projection, d.meshC->instanceParams);
            if (additive) d.meshC->mesh->drawGeometryOnly();
            else          d.meshC->mesh->draw();
        }
    }
}

void RenderSystem::GBufferPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view, const glm::mat4& projection)
{
    glBindFramebuffer(GL_FRAMEBUFFER, m_gbufferFBO);
    glViewport(0, 0, m_screenW, m_screenH);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);

    const GLint mvpLoc = CachedUniformLocation(m_gbufferShader, "uModelViewProjection");
    const GLint prevMvpLoc = CachedUniformLocation(m_gbufferShader, "uPrevModelViewProjection");
    const GLint normalMatLoc = CachedUniformLocation(m_gbufferShader, "uViewNormalMatrix");
    // The default material adds the environment reflection while shading: SSR must then replace that share where it
    // hits instead of adding a second reflection on top (see the SSR trace's "replace" alpha).
    const GLint hasEnvLoc = CachedUniformLocation(m_gbufferShader, "uHasEnvReflection");
    const float hasEnv = EnvironmentActive() ? 1.0f : 0.0f;
    const glm::mat4 viewProjection = projection * view;
    bool engineShaderBound = false;

    // Last frame's model per entity, for the object velocity motion blur needs. Rebuilt every frame so destroyed
    // entities drop out; a new (or reused-id) entity starts with no motion.
    m_currModels.clear();

    // GBuffer variants of lit materials may read the frame block (camera): this frame's, not the last probe face's.
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(view)[3]);
    UploadFrameUniforms(cameraPos, false);

    // Meshes that did not move since last frame (no object velocity) and can be instanced: drawn at the end, one
    // instanced draw per MeshBuffer (the pillars and tiles).
    static std::vector<DrawItem> still;   // render thread only; capacity reused
    still.clear();

    static std::vector<OpaqueDraw> draws; // render thread only; kept to reuse its capacity
    GatherOpaqueNearestFirst(meshQuery, cameraPos, ViewFrustum(viewProjection), draws);
    for (const OpaqueDraw& d : draws) {
        const Entity entity = d.entity;
        MeshComponent* meshC = d.meshC;
        Transform* transform = d.transform;

        glm::mat4 model = transform->getModelMatrix();
        m_currModels[entity] = model;

        glm::mat4 prevModel = model;
        if (auto it = m_prevModels.find(entity); it != m_prevModels.end()) {
            // A jump this big between two frames is a teleport (respawn, reused entity id), not motion to blur.
            const float kTeleportDistance = 5.0f;
            if (glm::length(glm::vec3(model[3]) - glm::vec3(it->second[3])) < kTeleportDistance)
                prevModel = it->second;
        }

        // Material with its own GBuffer variant (GBufferVariant.hpp): its vertex shader and surface evaluation,
        // so displacement / procedural normals / roughness reach SSAO and SSR. draw() binds its texture maps.
        Material* mat = meshC->mesh->getMaterial();
        if (mat && mat->hasGBufferProgram()) {
            mat->bindGBuffer(model, view, projection);
            meshC->mesh->draw();
            engineShaderBound = false;
            continue;
        }

        // An alpha-tested (MASK) submesh needs the discard, which only m_gbufferShaderMasked has (see the shader):
        // such meshes go one by one, never into the instanced batch.
        const bool masked = meshC->mesh->hasMaskedSubMesh() && m_gbufferShaderMasked;

        if (!masked && prevModel == model && m_gbufferShaderInstanced && meshC->mesh->canDrawInstanced()) {
            still.push_back({ meshC, model });
            continue;
        }

        // Per mesh on the CPU instead of an inverse() per vertex in the shader.
        const glm::mat4 modelView = view * model;
        const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(modelView)));

        if (masked) {
            glUseProgram(m_gbufferShaderMasked);
            glUniform1f(CachedUniformLocation(m_gbufferShaderMasked, "uHasEnvReflection"), hasEnv);
            glUniformMatrix4fv(CachedUniformLocation(m_gbufferShaderMasked, "uModelViewProjection"), 1, GL_FALSE,
                glm::value_ptr(viewProjection * model));
            glUniformMatrix4fv(CachedUniformLocation(m_gbufferShaderMasked, "uPrevModelViewProjection"), 1, GL_FALSE,
                glm::value_ptr(viewProjection * prevModel));
            glUniformMatrix3fv(CachedUniformLocation(m_gbufferShaderMasked, "uViewNormalMatrix"), 1, GL_FALSE,
                glm::value_ptr(normalMatrix));
            meshC->mesh->drawGBuffer(m_gbufferShaderMasked);
            engineShaderBound = false;
            continue;
        }

        if (!engineShaderBound) {
            glUseProgram(m_gbufferShader);
            glUniform1f(hasEnvLoc, hasEnv);
            engineShaderBound = true;
        }

        glUniformMatrix4fv(mvpLoc, 1, GL_FALSE, glm::value_ptr(viewProjection * model));
        glUniformMatrix4fv(prevMvpLoc, 1, GL_FALSE, glm::value_ptr(viewProjection * prevModel));
        glUniformMatrix3fv(normalMatLoc, 1, GL_FALSE, glm::value_ptr(normalMatrix));

        meshC->mesh->drawGBuffer(m_gbufferShader);
    }

    if (!still.empty()) {
        // Runs of the same MeshBuffer, all instances uploaded at once.
        std::stable_sort(still.begin(), still.end(), [](const DrawItem& a, const DrawItem& b) {
            return a.meshC->mesh->bufferVAO() < b.meshC->mesh->bufferVAO();
        });
        static std::vector<InstancedVariant::Instance> instances;
        instances.clear();
        for (const DrawItem& d : still)
            instances.push_back({ d.model, glm::vec4(0.0f), glm::vec4(0.0f) });
        const GLintptr base = UploadInstances(instances.data(), instances.size());

        glUseProgram(m_gbufferShaderInstanced);
        glUniformMatrix4fv(CachedUniformLocation(m_gbufferShaderInstanced, "uViewProjection"), 1, GL_FALSE,
            glm::value_ptr(viewProjection));
        glUniformMatrix4fv(CachedUniformLocation(m_gbufferShaderInstanced, "uView"), 1, GL_FALSE, glm::value_ptr(view));
        glUniform1f(CachedUniformLocation(m_gbufferShaderInstanced, "uHasEnvReflection"), hasEnv);
        for (size_t i = 0; i < still.size();) {
            size_t j = i + 1;
            const GLuint vao = still[i].meshC->mesh->bufferVAO();
            while (j < still.size() && still[j].meshC->mesh->bufferVAO() == vao) ++j;
            still[i].meshC->mesh->drawGBufferInstanced(m_instanceVBO,
                base + static_cast<GLintptr>(i * sizeof(InstancedVariant::Instance)), static_cast<GLsizei>(j - i));
            i = j;
        }
    }

    m_prevModels.swap(m_currModels);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// Reduced-res view-space Z for SSAO/SSR/motion blur (see the linear depth shader).
void RenderSystem::LinearDepthPass(const glm::mat4& projection, GLuint fbo, int w, int h, int scale)
{
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    glUseProgram(m_linearDepthShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_gbufferDepthTex);
    glUniform1i(CachedUniformLocation(m_linearDepthShader, "uDepthTex"), 0);
    glUniform1i(CachedUniformLocation(m_linearDepthShader, "uScale"), scale);
    glUniformMatrix4fv(CachedUniformLocation(m_linearDepthShader, "uInvProjection"),
        1, GL_FALSE, glm::value_ptr(glm::inverse(projection)));

    glBindVertexArray(m_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenW, m_screenH);
    glEnable(GL_DEPTH_TEST);
}

// Reduced-res raw AO into m_ssaoTex, then the depth-aware blur into m_ssaoBlurTex (what ShadingPass samples, bilinear).
// Disabled: the blurred target is just cleared to 1.0 so the materials' multiply becomes a no-op.
void RenderSystem::ClearSSAO()
{
    // No screen-space targets (all their effects off): ShadingPass binds the 1x1 white texture instead. Binding FBO 0
    // here would clear the window.
    if (m_ssaoBlurFBO) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_ssaoBlurFBO);
        glViewport(0, 0, m_ssaoW, m_ssaoH);
        glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    glViewport(0, 0, m_screenW, m_screenH);
    glEnable(GL_DEPTH_TEST);
}

void RenderSystem::SSAOPass(const glm::mat4& projection)
{
    const auto& rs = RenderSettings::instance();

    if (!rs.getSSAOEnabled()) {
        ClearSSAO();
        return;
    }

    glViewport(0, 0, m_ssaoW, m_ssaoH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    const glm::mat4 invProjection = glm::inverse(projection);
    glBindVertexArray(m_quadVAO);

    glBindFramebuffer(GL_FRAMEBUFFER, m_ssaoFBO);
    glUseProgram(m_ssaoShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_gbufferDepthTex);
    glUniform1i(CachedUniformLocation(m_ssaoShader, "uDepthTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gbufferNormalTex);
    glUniform1i(CachedUniformLocation(m_ssaoShader, "uNormalTex"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_linearDepthTex);
    glUniform1i(CachedUniformLocation(m_ssaoShader, "uLinearDepthTex"), 2);
    glUniformMatrix4fv(CachedUniformLocation(m_ssaoShader, "uProjection"),
        1, GL_FALSE, glm::value_ptr(projection));
    glUniformMatrix4fv(CachedUniformLocation(m_ssaoShader, "uInvProjection"),
        1, GL_FALSE, glm::value_ptr(invProjection));
    glUniform1i(CachedUniformLocation(m_ssaoShader, "uKernelSize"),
        std::min(rs.getSSAOSamples(), (int)m_ssaoKernel.size()));
    glUniform1f(CachedUniformLocation(m_ssaoShader, "uRadius"), rs.getSSAORadius());
    glUniform1f(CachedUniformLocation(m_ssaoShader, "uBias"), rs.getSSAOBias());
    glUniform1f(CachedUniformLocation(m_ssaoShader, "uIntensity"), rs.getSSAOIntensity());
    glUniform1i(CachedUniformLocation(m_ssaoShader, "uScale"), m_ssaoScale);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindFramebuffer(GL_FRAMEBUFFER, m_ssaoBlurFBO);
    glUseProgram(m_ssaoBlurShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_ssaoTex);
    glUniform1i(CachedUniformLocation(m_ssaoBlurShader, "uAOTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_linearDepthTex);
    glUniform1i(CachedUniformLocation(m_ssaoBlurShader, "uLinearDepthTex"), 1);
    glUniform1f(CachedUniformLocation(m_ssaoBlurShader, "uRadius"), rs.getSSAORadius());
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenW, m_screenH);
    glEnable(GL_DEPTH_TEST);
}

void RenderSystem::ResolveMSAA()
{
    if (m_msaaSamples <= 1)
        return;

    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_msaaFBO);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_hdrFBO);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glBlitFramebuffer(0, 0, m_screenW, m_screenH,
        0, 0, m_screenW, m_screenH,
        GL_COLOR_BUFFER_BIT, GL_NEAREST);

    glBlitFramebuffer(0, 0, m_screenW, m_screenH,
        0, 0, m_screenW, m_screenH,
        GL_DEPTH_BUFFER_BIT, GL_NEAREST);

    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    glDrawBuffers(1, &drawBuf);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// Uploads point lights to the light SSBO and the directional light (if any) to the dir light UBO.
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

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
    if (m_lightCount > 0)
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            sizeof(GPUPointLight) * m_lightCount, lightVec.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // Directional light — write into the CPU cache — no glGetBufferSubData readback stall.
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

    glBindBuffer(GL_UNIFORM_BUFFER, m_dirLightUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GPUDirLight), &m_cpuDirLight);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
}

// Point light cubemap array; only lights with castShadows == true consume a shadow slot.
void RenderSystem::ShadowPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& viewProjection, const glm::vec3& cameraPos)
{
    const auto& rs = RenderSettings::instance();

    std::vector<GPUShadowData> shadowDataVec;

    glBindFramebuffer(GL_FRAMEBUFFER, m_shadowFBO);
    glViewport(0, 0, m_shadowRes, m_shadowRes);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(rs.getShadowBiasFactor(), rs.getShadowBiasUnits());

    glUseProgram(m_shadowShader);

    // Uniform locations once per pass (they were looked up by name per face, per light, per caster).
    const GLint locFaces = CachedUniformLocation(m_shadowShader, "uLightSpaceMatrices");
    const GLint locLightPos = CachedUniformLocation(m_shadowShader, "uLightPos");
    const GLint locFarPlane = CachedUniformLocation(m_shadowShader, "uFarPlane");

    // With the whole cube array attached (layered), one clear empties every slot. It used to be cleared per light,
    // which on a layered attachment wipes ALL layers: only the last light kept its shadow map.
    if (m_shadowLayerFromVS) {
        glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadowCubeArray, 0);
        glClear(GL_DEPTH_BUFFER_BIT);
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

    // Casters gathered once (model matrix + world bounding sphere), then each light draws only the ones that reach
    // into its radius: every shadowed light renders its 6 faces through a geometry shader, so drawing the whole scene
    // for a short-range light (e.g. a laser bolt's, radius 40, several alive at once) was most of the frame.
    struct Caster { const Mesh* mesh; glm::mat4 model; glm::vec3 center; float radius; bool bounded; };
    static std::vector<Caster> casters;   // render thread only; capacity reused
    casters.clear();
    if (!candidates.empty()) {
        for (auto [me, meshC, xf] : meshQuery) {
            if (!meshC->enabled || !meshC->mesh || !meshC->castShadows || meshC->additive) continue;
            // Every MeshBuffer has the instance attributes (MeshBufferLoader); a mesh without would need another path.
            if (!meshC->mesh->canDrawInstanced()) continue;
            Caster c{ meshC->mesh.get(), xf->getModelMatrix(), glm::vec3(0.0f), 0.0f, false };
            c.bounded = meshC->mesh->worldBoundingSphere(c.model, c.center, c.radius);
            casters.push_back(c);
        }
        // Sorted by MeshBuffer: the instances of each light come out in runs, one instanced draw per run.
        std::stable_sort(casters.begin(), casters.end(), [](const Caster& a, const Caster& b) {
            return a.mesh->bufferVAO() < b.mesh->bufferVAO();
        });
    }

    // Draws `instances` (all of one light, in MeshBuffer runs matching `runMesh`) with the bound shader.
    static std::vector<InstancedVariant::Instance> instances;   // render thread only
    static std::vector<const Mesh*> runMesh;                     // mesh of each instance
    auto drawInstances = [&]() {
        if (instances.empty()) return;
        const GLintptr base = UploadInstances(instances.data(), instances.size());
        for (size_t i = 0; i < instances.size();) {
            size_t j = i + 1;
            const GLuint vao = runMesh[i]->bufferVAO();
            while (j < instances.size() && runMesh[j]->bufferVAO() == vao) ++j;
            // BLEND submeshes cast no shadow; MASK ones get their albedo bound for the shader's alpha test.
            runMesh[i]->drawGeometryInstanced(m_instanceVBO,
                base + static_cast<GLintptr>(i * sizeof(InstancedVariant::Instance)), static_cast<GLsizei>(j - i),
                Mesh::SubMeshFilter::Opaque, runMesh[i]->hasMaskedSubMesh());
            i = j;
        }
        m_shadowCasterDraws += static_cast<int>(instances.size());
    };

    int shadowIdx = 0;
    for (const Candidate& cand : candidates) {
        const glm::vec3 pos = cand.pos;
        const float     farPlane = cand.light->radius;

        glm::mat4 shadowProj = glm::perspective(glm::radians(90.0f), 1.0f,
            rs.getShadowNearPlane(), farPlane);

        glm::mat4 views[6] = {
            shadowProj * glm::lookAt(pos, pos + glm::vec3(1, 0, 0), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(-1, 0, 0), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 1, 0), glm::vec3(0, 0, 1)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0,-1, 0), glm::vec3(0, 0,-1)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 0, 1), glm::vec3(0,-1, 0)),
            shadowProj * glm::lookAt(pos, pos + glm::vec3(0, 0,-1), glm::vec3(0,-1, 0)),
        };

        glUniformMatrix4fv(locFaces, 6, GL_FALSE, glm::value_ptr(views[0]));
        glUniform3fv(locLightPos, 1, glm::value_ptr(pos));
        glUniform1f(locFarPlane, farPlane);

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
            // One pass for all six faces: an instance per (caster, face it reaches), each writing its own layer.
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
            // One face at a time: attach its layer, clear it, draw what reaches it.
            for (int f = 0; f < 6; f++) {
                glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadowCubeArray, 0, layerBase + f);
                glClear(GL_DEPTH_BUFFER_BIT);
                instances.clear();
                runMesh.clear();
                for (const auto& [c, mask] : reached)
                    if (mask & (1u << f)) {
                        instances.push_back({ c->model, glm::vec4(float(f), float(layerBase + f), 0.0f, 0.0f), glm::vec4(0.0f) });
                        runMesh.push_back(c->mesh);
                    }
                drawInstances();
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

    m_shadowCount = shadowIdx;

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_shadowDataSSBO);
    if (m_shadowCount > 0)
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            sizeof(GPUShadowData) * m_shadowCount, shadowDataVec.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenW, m_screenH);
}

// Cascaded shadow maps: the camera frustum from its near plane to the shadow distance is split into slices, and each
// gets an ortho map fitted to the slice's bounding sphere. A sphere keeps the map size constant however the camera
// turns, and snapping its centre to whole texels keeps edges from shimmering as the camera moves. No glPolygonOffset:
// the bias is receiver-side in the shader. GL_DEPTH_CLAMP keeps casters in front of the near plane (outside the view).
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
        glm::vec4 n = invVP * glm::vec4(ndc[i], -1.0f, 1.0f);
        glm::vec4 f = invVP * glm::vec4(ndc[i], 1.0f, 1.0f);
        nearC[i] = glm::vec3(n) / n.w;
        farC[i] = glm::vec3(f) / f.w;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, m_dirShadowFBO);
    glViewport(0, 0, res, res);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glEnable(GL_DEPTH_CLAMP);
    glUseProgram(m_dirShadowShader);
    const GLint locLightSpace = CachedUniformLocation(m_dirShadowShader, "uLightSpaceMatrix");
    const GLint locModel = CachedUniformLocation(m_dirShadowShader, "uModel");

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
        const glm::mat4 lightProj = glm::ortho(-radius, radius, -radius, radius, 0.0f, depthRange);
        const glm::mat4 lightSpace = lightProj * lightView;

        m_cpuDirLight.lightSpaceMatrices[c] = lightSpace;
        m_cpuDirLight.cascadeTexelWorld[c] = texelWorld;
        m_cpuDirLight.cascadeDepthRange[c] = depthRange;

        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_dirShadowTex, 0, c);
        glClear(GL_DEPTH_BUFFER_BIT);
        glUniformMatrix4fv(locLightSpace, 1, GL_FALSE, glm::value_ptr(lightSpace));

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
            if (c.mesh->hasMaskedSubMesh() && m_dirShadowShaderMasked) { masked.push_back(&c); continue; }
            if (m_dirShadowShaderInstanced && c.mesh->canDrawInstanced()) { batched.push_back(&c); continue; }
            glUniformMatrix4fv(locModel, 1, GL_FALSE, glm::value_ptr(c.model));
            c.mesh->drawGeometryOnly(Mesh::SubMeshFilter::Opaque);   // BLEND submeshes cast no shadow
        }

        if (!masked.empty()) {
            glUseProgram(m_dirShadowShaderMasked);
            glUniformMatrix4fv(CachedUniformLocation(m_dirShadowShaderMasked, "uLightSpaceMatrix"), 1, GL_FALSE,
                glm::value_ptr(lightSpace));
            const GLint locModelMasked = CachedUniformLocation(m_dirShadowShaderMasked, "uModel");
            for (const DirCaster* c : masked) {
                glUniformMatrix4fv(locModelMasked, 1, GL_FALSE, glm::value_ptr(c->model));
                c->mesh->drawGeometryOnly(Mesh::SubMeshFilter::Opaque, true);
            }
            glUseProgram(m_dirShadowShader);
        }

        // Casters sharing a MeshBuffer (the pillars, the tiles): one instanced draw per buffer.
        if (!batched.empty()) {
            std::stable_sort(batched.begin(), batched.end(), [](const DirCaster* a, const DirCaster* b) {
                return a->mesh->bufferVAO() < b->mesh->bufferVAO();
            });
            static std::vector<InstancedVariant::Instance> instances;
            instances.clear();
            for (const DirCaster* c : batched)
                instances.push_back({ c->model, glm::vec4(0.0f), glm::vec4(0.0f) });
            const GLintptr base = UploadInstances(instances.data(), instances.size());

            glUseProgram(m_dirShadowShaderInstanced);
            glUniformMatrix4fv(CachedUniformLocation(m_dirShadowShaderInstanced, "uLightSpaceMatrix"), 1, GL_FALSE,
                glm::value_ptr(lightSpace));
            for (size_t i = 0; i < batched.size();) {
                size_t j = i + 1;
                const GLuint vao = batched[i]->mesh->bufferVAO();
                while (j < batched.size() && batched[j]->mesh->bufferVAO() == vao) ++j;
                batched[i]->mesh->drawGeometryInstanced(m_instanceVBO,
                    base + static_cast<GLintptr>(i * sizeof(InstancedVariant::Instance)), static_cast<GLsizei>(j - i),
                    Mesh::SubMeshFilter::Opaque);
                i = j;
            }
            glUseProgram(m_dirShadowShader);
        }

        sliceNear = sliceFar;
    }
    m_cpuDirLight.params.x = float(cascades);

    // Re-upload the UBO with the cascades so ShadingPass reads them without separate uniforms.
    glBindBuffer(GL_UNIFORM_BUFFER, m_dirLightUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GPUDirLight), &m_cpuDirLight);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    glDisable(GL_DEPTH_CLAMP);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_screenW, m_screenH);
}

// Forward+: one 16x16 work group per tile writes the tile's light list (see LightGrid.hpp). The depth bounds come
// from the GBuffer when it ran this frame; without it the tiles span near..far (side planes only).
void RenderSystem::LightCullPass(const glm::mat4& view, const glm::mat4& projection)
{
    m_lightGridReady = false;
    if (!m_lightCullShader || m_screenW <= 0 || m_screenH <= 0)
        return;

    const int tilesX = (m_screenW + LightGrid::kTileSize - 1) / LightGrid::kTileSize;
    const int tilesY = (m_screenH + LightGrid::kTileSize - 1) / LightGrid::kTileSize;
    if (!m_lightGridSSBO || tilesX != m_lightGridTilesX || tilesY != m_lightGridTilesY) {
        if (!m_lightGridSSBO) glGenBuffers(1, &m_lightGridSSBO);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightGridSSBO);
        glBufferData(GL_SHADER_STORAGE_BUFFER,
            (GLsizeiptr)tilesX * tilesY * LightGrid::kWordsPerTile * sizeof(GLuint), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        m_lightGridTilesX = tilesX;
        m_lightGridTilesY = tilesY;
    }

    const bool useDepth = m_gbufferDepthReady && m_gbufferDepthTex;
    glUseProgram(m_lightCullShader);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_lightSSBO);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, LightGrid::kBinding, m_lightGridSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, useDepth ? m_gbufferDepthTex : m_whiteTex);
    glUniform1i(CachedUniformLocation(m_lightCullShader, "uDepthTex"), 0);
    glUniform1i(CachedUniformLocation(m_lightCullShader, "uUseDepth"), useDepth ? 1 : 0);
    glUniform1i(CachedUniformLocation(m_lightCullShader, "uLightCount"), m_lightCount);
    glUniform2i(CachedUniformLocation(m_lightCullShader, "uScreenSize"), m_screenW, m_screenH);
    glUniform1i(CachedUniformLocation(m_lightCullShader, "uTilesX"), tilesX);
    glUniformMatrix4fv(CachedUniformLocation(m_lightCullShader, "uView"), 1, GL_FALSE, glm::value_ptr(view));
    glUniformMatrix4fv(CachedUniformLocation(m_lightCullShader, "uInvProjection"), 1, GL_FALSE,
        glm::value_ptr(glm::inverse(projection)));

    glDispatchCompute((GLuint)tilesX, (GLuint)tilesY, 1);
    // The lit fragment shaders read the lists as an SSBO.
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    m_lightGridReady = true;
}

void RenderSystem::BindLightingInputs(bool probeCapture, const glm::vec3& cameraPos)
{
    UploadFrameUniforms(cameraPos, probeCapture);

    // Point light SSBO + shadow SSBO (a probe capture: only the lights nearest the probe, UploadCaptureLights)
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, (probeCapture && m_probeLightSSBO) ? m_probeLightSSBO : m_lightSSBO);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_shadowDataSSBO);

    // Directional light UBO
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, m_dirLightUBO);

    // Point light shadow cubemap array — texture unit 5
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, m_shadowCubeArray);

    // Same cubemap array through a depth-compare sampler — texture unit 8. Unit 5 keeps raw depth for the PCSS
    // blocker search; unit 8 gives each PCF tap a hardware-filtered (bilinear) comparison.
    glActiveTexture(GL_TEXTURE8);
    glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, m_shadowCubeArray);
    glBindSampler(8, m_shadowCmpSampler);

    // Directional light shadow map — texture unit 6
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_dirShadowTex);
    glBindSampler(6, m_dirShadowCmpSampler);

    // Same cascade array, raw depth (PCSS blocker search) — texture unit 9
    glActiveTexture(GL_TEXTURE9);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_dirShadowTex);

    // Screen-space AO (all 1.0 when SSAO is off; the 1x1 white texture when its targets aren't allocated) — unit 7.
    // A probe capture is another viewpoint: this frame's AO doesn't apply to it.
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, (!probeCapture && m_ssaoBlurTex) ? m_ssaoBlurTex : m_whiteTex);

    // Environment lighting: prefiltered sky/probe maps (unit 10), split-sum LUT (unit 11), probe SSBO (binding 3).
    // Unbound (0) while there's no map: uEnvEnabled is 0 then and the shaders never sample them.
    glActiveTexture(GL_TEXTURE0 + EnvLighting::kPrefilteredUnit);
    glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, m_envPrefiltered);
    glActiveTexture(GL_TEXTURE0 + EnvLighting::kBrdfLutUnit);
    glBindTexture(GL_TEXTURE_2D, m_envBrdfLUT);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, EnvLighting::kProbeBinding, m_envProbeSSBO);
    glActiveTexture(GL_TEXTURE0);

    // Forward+ tile lists. Bound even when unused: the shaders only read it with uLightGridEnabled set.
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, LightGrid::kBinding, m_lightGridSSBO);
}

void RenderSystem::UnbindLightingInputs()
{
    glBindSampler(8, 0);
    glBindSampler(6, 0);
}

void RenderSystem::UploadFrameUniforms(const glm::vec3& cameraPos, bool probeCapture)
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

    glBindBuffer(GL_UNIFORM_BUFFER, m_frameUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(b), &b);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
    glBindBufferBase(GL_UNIFORM_BUFFER, FrameUniforms::kBinding, m_frameUBO);
}

void RenderSystem::ShadingPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec3& cameraPos)
{
    const auto& rs = RenderSettings::instance();
    const GLuint targetFBO = (m_msaaSamples > 1) ? m_msaaFBO : m_hdrFBO;
    glBindFramebuffer(GL_FRAMEBUFFER, targetFBO);
    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &drawBuf);
    // Own viewport: the passes before it (SSAO, shadows) leave theirs.
    glViewport(0, 0, m_screenW, m_screenH);

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);

    // Depth reuse: the GBuffer already holds the depth of the nearest opaque surface per pixel (same meshes, same
    // order), so start from it and shade only that surface: each pixel runs the lighting (point loop, PCSS) once,
    // whatever the overdraw. Not with MSAA: the GBuffer depth is single-sampled and can't feed the multisampled target.
    // The material vertex shaders compute proj * view * world on the GPU while the GBuffer gets a CPU-built MVP, so
    // the same surface can land a few ULPs further here: LEQUAL plus a small polygon offset toward the camera keeps it
    // passing (a surface really behind is far more than that away). Depth writes stay on, so a mesh the GBuffer missed
    // still occludes correctly for the passes after this one.
    const bool reuseDepth = m_gbufferDepthReady && m_msaaSamples <= 1;
    if (reuseDepth) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, m_gbufferFBO);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_hdrFBO);
        glBlitFramebuffer(0, 0, m_screenW, m_screenH, 0, 0, m_screenW, m_screenH, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, targetFBO);
        glDrawBuffers(1, &drawBuf);
        glClear(GL_COLOR_BUFFER_BIT);
        glDepthFunc(GL_LEQUAL);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-1.0f, -4.0f);
    } else {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDepthFunc(GL_LESS);
    }

    BindLightingInputs(false, cameraPos);

    // Additive meshes are left out here: see AdditivePass.
    static std::vector<OpaqueDraw> draws; // render thread only; kept to reuse its capacity
    GatherOpaqueNearestFirst(meshQuery, cameraPos, ViewFrustum(projection * view), draws);
    static std::vector<DrawItem> items;   // render thread only; capacity reused
    items.clear();
    for (const OpaqueDraw& d : draws)
        items.push_back({ d.meshC, d.transform->getModelMatrix() });
    // The 121 pillars and 25 tiles share their MeshBuffer and the default Material: one instanced draw each.
    DrawItemsBatched(items, view, projection, cameraPos, false);

    UnbindLightingInputs();

    if (reuseDepth) {
        glDisable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(0.0f, 0.0f);
        glDepthFunc(GL_LESS);
    }
    glDepthMask(GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    ResolveMSAA();

    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glViewport(0, 0, m_screenW, m_screenH);
}

// Light-only meshes (MeshComponent::additive) summed on the shaded scene after ShadingPass + ResolveMSAA: depth-tested
// against resolved depth, no depth write, (SRC_ALPHA, ONE) so order doesn't matter; stays HDR for bloom.
// Uses drawGeometryOnly(): these unlit shaders need no texture units, so Mesh::draw()'s sampler uniforms are skipped.
void RenderSystem::AdditivePass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const glm::mat4& view,
    const glm::mat4& projection,
    const glm::vec3& cameraPos)
{
    // The visible additive meshes, gathered first so nothing is touched when none are on screen (most of the 220 beams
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

    // Blend state isn't guaranteed on entry (ParticleSystem::Draw disables
    // it when done), so set what we need and put back what we found.
    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLint srcRGB, dstRGB, srcA, dstA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstA);

    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &drawBuf);
    glViewport(0, 0, m_screenW, m_screenH);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);

    // The laser beams share one Material (their state is in MeshComponent::instanceParams): one instanced draw.
    DrawItemsBatched(visible, view, projection, cameraPos, true);

    glDepthMask(GL_TRUE);
    glBlendFuncSeparate(srcRGB, dstRGB, srcA, dstA);
    if (!blendWasOn) glDisable(GL_BLEND);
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

    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLint srcRGB, dstRGB, srcA, dstA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstA);

    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &drawBuf);
    glViewport(0, 0, m_screenW, m_screenH);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    // Colour: over. Alpha: the target's kept as it is.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);

    BindLightingInputs(false, cameraPos);
    for (const BlendDraw& d : draws) {
        Material* mat = d.meshC->mesh->getMaterial();
        if (!mat || !mat->getProgram()) continue;
        mat->bind(d.model, view, projection, d.meshC->instanceParams);
        d.meshC->mesh->draw(Mesh::SubMeshFilter::Blend);
    }
    UnbindLightingInputs();

    glDepthMask(GL_TRUE);
    glBlendFuncSeparate(srcRGB, dstRGB, srcA, dstA);
    if (!blendWasOn) glDisable(GL_BLEND);
}

// SSR at its resolution scale: sanitised reduced-res scene copy (+ mips for rough surfaces), trace into m_ssrTraceTex,
// then a full-res depth-aware composite onto m_hdrFBO. Leaves m_hdrFBO bound with depth test on, as AdditivePass does, for the
// particles that follow.
void RenderSystem::SSRPass(const glm::mat4& projection)
{
    const auto& rs = RenderSettings::instance();

    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLint srcRGB, dstRGB, srcA, dstA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstA);

    const glm::mat4 invProjection = glm::inverse(projection);

    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_BLEND);
    glBindVertexArray(m_quadVAO);
    glViewport(0, 0, m_ssrW, m_ssrH);

    // 1. Sanitised reduced-res copy of the scene (see the copy shader), then its mip chain.
    glBindFramebuffer(GL_FRAMEBUFFER, m_ssrSceneFBO);
    glUseProgram(m_ssrCopyShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_hdrColorTex);
    glUniform1i(CachedUniformLocation(m_ssrCopyShader, "uHDRBuffer"), 0);
    // Well past tonemap white (~11): reflections of emissive stuff still bloom, without one pixel dominating a mip.
    glUniform1f(CachedUniformLocation(m_ssrCopyShader, "uMaxLuminance"), 64.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindTexture(GL_TEXTURE_2D, m_ssrSceneTex);
    glGenerateMipmap(GL_TEXTURE_2D);

    // 2. Trace at the SSR resolution. Cleared first: pixels without a hit discard and must read as "no reflection".
    // Alpha must be 0 too (ShadingPass leaves the clear colour at alpha 1): alpha 1 would make the composite's
    // ONE_MINUS_SRC_ALPHA wipe the scene to black wherever there is no reflection.
    glBindFramebuffer(GL_FRAMEBUFFER, m_ssrTraceFBO);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(m_ssrShader);

    // Unit 0 already holds the scene copy.
    glUniform1i(CachedUniformLocation(m_ssrShader, "uSceneTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gbufferDepthTex);
    glUniform1i(CachedUniformLocation(m_ssrShader, "uDepthTex"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_gbufferNormalTex);
    glUniform1i(CachedUniformLocation(m_ssrShader, "uNormalTex"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_gbufferMaterialTex);
    glUniform1i(CachedUniformLocation(m_ssrShader, "uMaterialTex"), 3);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, m_gbufferAlbedoTex);
    glUniform1i(CachedUniformLocation(m_ssrShader, "uAlbedoTex"), 4);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, SSRLinearDepthTex());
    glUniform1i(CachedUniformLocation(m_ssrShader, "uLinearDepthTex"), 5);
    glUniform1i(CachedUniformLocation(m_ssrShader, "uScale"), m_ssrScale);

    glUniformMatrix4fv(CachedUniformLocation(m_ssrShader, "uProjection"),
        1, GL_FALSE, glm::value_ptr(projection));
    glUniformMatrix4fv(CachedUniformLocation(m_ssrShader, "uInvProjection"),
        1, GL_FALSE, glm::value_ptr(invProjection));
    glUniform1i(CachedUniformLocation(m_ssrShader, "uSteps"), rs.getSSRSteps());
    glUniform1f(CachedUniformLocation(m_ssrShader, "uMaxDistance"), rs.getSSRMaxDistance());
    glUniform1f(CachedUniformLocation(m_ssrShader, "uThickness"), rs.getSSRThickness());
    glUniform1f(CachedUniformLocation(m_ssrShader, "uMaxRoughness"), rs.getSSRMaxRoughness());
    glUniform1f(CachedUniformLocation(m_ssrShader, "uIntensity"), rs.getSSRIntensity());
    glUniform1f(CachedUniformLocation(m_ssrShader, "uMaxLod"), (float)(m_ssrSceneMips - 1));
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // 3. Full-res composite. Premultiplied: plain add when alpha is 0, partial replace otherwise (see the shaders).
    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &drawBuf);
    glViewport(0, 0, m_screenW, m_screenH);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    glUseProgram(m_ssrCompositeShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_ssrTraceTex);
    glUniform1i(CachedUniformLocation(m_ssrCompositeShader, "uTraceTex"), 0);
    glUniform1i(CachedUniformLocation(m_ssrCompositeShader, "uLinearDepthTex"), 5);
    glUniform1i(CachedUniformLocation(m_ssrCompositeShader, "uDepthTex"), 1);
    glUniform1i(CachedUniformLocation(m_ssrCompositeShader, "uScale"), m_ssrScale);
    glUniformMatrix4fv(CachedUniformLocation(m_ssrCompositeShader, "uInvProjection"),
        1, GL_FALSE, glm::value_ptr(invProjection));
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glBlendFuncSeparate(srcRGB, dstRGB, srcA, dstA);
    if (!blendWasOn) glDisable(GL_BLEND);
}

// Velocity -> tile max -> neighbour max -> gather (see CompileMotionBlurShaders). Reads a copy of the HDR scene and
// writes the blurred result back into m_hdrFBO, only where something near moves (the gather discards elsewhere).
// Leaves m_hdrFBO bound with depth test on.
void RenderSystem::MotionBlurPass(const glm::mat4& viewProjection, float deltaTime)
{
    const auto& rs = RenderSettings::instance();
    // First frame: no previous camera to compare with. Strength 0: nothing to blur.
    if (!m_hasPrevViewProjection || rs.getMotionBlurStrength() <= 0.0f)
        return;

    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glBindVertexArray(m_quadVAO);

    // Shutter open for strength x a 60 FPS frame; expressed relative to this frame so the blur length is the same
    // at any frame rate.
    const float shutterSeconds = rs.getMotionBlurStrength() / 60.0f;
    const float exposureScale = shutterSeconds / std::max(deltaTime, 1e-4f);

    // 1. Velocity (camera + object), as a clamped blur radius in pixels.
    glBindFramebuffer(GL_FRAMEBUFFER, m_mbVelocityFBO);
    glViewport(0, 0, m_screenW, m_screenH);
    glUseProgram(m_mbVelocityShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_gbufferDepthTex);
    glUniform1i(CachedUniformLocation(m_mbVelocityShader, "uDepthTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_gbufferVelocityTex);
    glUniform1i(CachedUniformLocation(m_mbVelocityShader, "uObjectVelocityTex"), 1);
    glUniformMatrix4fv(CachedUniformLocation(m_mbVelocityShader, "uInvViewProjection"),
        1, GL_FALSE, glm::value_ptr(glm::inverse(viewProjection)));
    glUniformMatrix4fv(CachedUniformLocation(m_mbVelocityShader, "uPrevViewProjection"),
        1, GL_FALSE, glm::value_ptr(m_prevViewProjection));
    glUniform1f(CachedUniformLocation(m_mbVelocityShader, "uExposureScale"), exposureScale);
    glUniform1f(CachedUniformLocation(m_mbVelocityShader, "uMaxRadius"), (float)m_mbTile);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // 2. Largest velocity per tile.
    glBindFramebuffer(GL_FRAMEBUFFER, m_mbTileMaxFBO);
    glViewport(0, 0, m_mbTilesW, m_mbTilesH);
    glUseProgram(m_mbTileMaxShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_mbVelocityTex);
    glUniform1i(CachedUniformLocation(m_mbTileMaxShader, "uVelocityTex"), 0);
    glUniform1i(CachedUniformLocation(m_mbTileMaxShader, "uTile"), m_mbTile);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // 3. ...and over each tile's 3x3 neighbourhood: any blur that can reach a pixel starts at most one tile away.
    glBindFramebuffer(GL_FRAMEBUFFER, m_mbNeighborMaxFBO);
    glUseProgram(m_mbNeighborMaxShader);
    glBindTexture(GL_TEXTURE_2D, m_mbTileMaxTex);
    glUniform1i(CachedUniformLocation(m_mbNeighborMaxShader, "uTileMaxTex"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // 4. Source copy of the scene: the gather reads it while writing into m_hdrFBO.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_hdrFBO);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_mbSourceFBO);
    glBlitFramebuffer(0, 0, m_screenW, m_screenH,
        0, 0, m_screenW, m_screenH,
        GL_COLOR_BUFFER_BIT, GL_NEAREST);

    // 5. Gather.
    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    GLenum drawBuf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &drawBuf);
    glViewport(0, 0, m_screenW, m_screenH);
    glUseProgram(m_mbGatherShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_mbSourceTex);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uSourceTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_mbVelocityTex);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uVelocityTex"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_mbNeighborMaxTex);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uNeighborMaxTex"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_linearDepthTex);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uLinearDepthTex"), 3);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uDepthScale"), m_ssaoScale);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uTile"), m_mbTile);
    glUniform1i(CachedUniformLocation(m_mbGatherShader, "uSamples"), rs.getMotionBlurSamples());
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    if (blendWasOn) glEnable(GL_BLEND);
}

void RenderSystem::TonemapPass()
{
    const auto& rs = RenderSettings::instance();

    glBindFramebuffer(GL_FRAMEBUFFER, m_ldrFBO);
    glViewport(0, 0, m_screenW, m_screenH);
    glDisable(GL_DEPTH_TEST);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(m_tonemapShader);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_hdrColorTex);
    glUniform1i(CachedUniformLocation(m_tonemapShader, "uHDRBuffer"), 0);

    const bool bloomOn = rs.getBloomEnabled();
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, bloomOn ? m_bloomPingTex : 0);
    glUniform1i(CachedUniformLocation(m_tonemapShader, "uBloomTex"), 1);
    glUniform1i(CachedUniformLocation(m_tonemapShader, "uBloomEnabled"), bloomOn ? 1 : 0);
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uBloomStrength"), rs.getBloomStrength());

    glUniform1f(CachedUniformLocation(m_tonemapShader, "uExposure"), rs.getExposure());
    glUniform1i(CachedUniformLocation(m_tonemapShader, "uFilmicEnabled"), rs.getFilmicEnabled() ? 1 : 0);
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uGamma"), rs.getGamma());

    glUniform1f(CachedUniformLocation(m_tonemapShader, "uA"), rs.getFilmicShoulder());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uB"), rs.getFilmicLinearStrength());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uC"), rs.getFilmicLinearAngle());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uD"), rs.getFilmicToeStrength());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uE"), rs.getFilmicToeNumerator());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uF"), rs.getFilmicToeDenominator());
    glUniform1f(CachedUniformLocation(m_tonemapShader, "uW"), rs.getFilmicLinearWhite());

    glBindVertexArray(m_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_DEPTH_TEST);
}

void RenderSystem::BloomPass()
{
    const auto& rs = RenderSettings::instance();
    const int   bW = std::max(1, m_screenW / 2);
    const int   bH = std::max(1, m_screenH / 2);

    glDisable(GL_DEPTH_TEST);

    glBindFramebuffer(GL_FRAMEBUFFER, m_bloomThreshFBO);
    glViewport(0, 0, m_screenW, m_screenH);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(m_bloomThreshShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_hdrColorTex);
    glUniform1i(CachedUniformLocation(m_bloomThreshShader, "uHDRBuffer"), 0);
    glUniform1f(CachedUniformLocation(m_bloomThreshShader, "uThreshold"), rs.getBloomThreshold());
    glBindVertexArray(m_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindFramebuffer(GL_FRAMEBUFFER, m_bloomPingFBO);
    glViewport(0, 0, bW, bH);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(m_bloomKawaseShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_bloomThreshTex);
    glUniform1i(CachedUniformLocation(m_bloomKawaseShader, "uTex"), 0);
    glUniform2f(CachedUniformLocation(m_bloomKawaseShader, "uTexelSize"),
        1.0f / float(m_screenW), 1.0f / float(m_screenH));
    glUniform1i(CachedUniformLocation(m_bloomKawaseShader, "uIteration"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    const int passes = rs.getBloomPasses();
    GLuint src = m_bloomPingTex;
    GLuint dstFBO = m_bloomPongFBO;

    for (int i = 1; i <= passes; ++i) {
        glBindFramebuffer(GL_FRAMEBUFFER, dstFBO);
        glViewport(0, 0, bW, bH);
        glClear(GL_COLOR_BUFFER_BIT);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src);
        glUniform2f(CachedUniformLocation(m_bloomKawaseShader, "uTexelSize"),
            1.0f / float(bW), 1.0f / float(bH));
        glUniform1i(CachedUniformLocation(m_bloomKawaseShader, "uIteration"), i);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        if (dstFBO == m_bloomPongFBO) { src = m_bloomPongTex; dstFBO = m_bloomPingFBO; }
        else { src = m_bloomPingTex; dstFBO = m_bloomPongFBO; }
    }
    if (src != m_bloomPingTex) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_bloomPingFBO);
        glViewport(0, 0, bW, bH);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_bloomPongTex);
        glUniform2f(CachedUniformLocation(m_bloomKawaseShader, "uTexelSize"),
            1.0f / float(bW), 1.0f / float(bH));
        glUniform1i(CachedUniformLocation(m_bloomKawaseShader, "uIteration"), 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_DEPTH_TEST);
    glViewport(0, 0, m_screenW, m_screenH);
}

// Draws the render-resolution LDR image to targetFBO at targetW x targetH. In Bilinear mode the target is the window at
// the output size, sampling with vUV (bilinear), so a render resolution different from the window's is scaled here for
// free. For Nearest/FSR it runs at render resolution into the pre-scale target (anti-aliasing has to happen before the
// scale). Texel sizes stay those of the render resolution, which is what the FXAA edge search is defined in. Leaves the
// viewport at the target size (the output size for the UI drawn afterwards when targetFBO is 0).
void RenderSystem::FXAAPass(GLuint targetFBO, int targetW, int targetH)
{
    const auto& rs = RenderSettings::instance();

    // No FXAA: a plain bilinear copy, exact at the same size (drawn, not blitted: see CompileCopyShader).
    if (!rs.getFXAAEnabled()) {
        CopyPass(m_ldrTex, targetFBO, targetW, targetH, false);
        return;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, targetFBO);
    glViewport(0, 0, targetW, targetH);
    glDisable(GL_DEPTH_TEST);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(m_fxaaShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_ldrTex);
    glUniform1i(CachedUniformLocation(m_fxaaShader, "uLDRBuffer"), 0);
    glUniform2f(CachedUniformLocation(m_fxaaShader, "uTexelSize"),
        1.0f / float(m_screenW), 1.0f / float(m_screenH));
    glUniform1f(CachedUniformLocation(m_fxaaShader, "uSubpix"), rs.getFXAASubpix());
    glUniform1f(CachedUniformLocation(m_fxaaShader, "uEdgeThreshold"), rs.getFXAAEdgeThreshold());
    glUniform1f(CachedUniformLocation(m_fxaaShader, "uEdgeThresholdMin"), rs.getFXAAEdgeThresholdMin());

    glBindVertexArray(m_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    glEnable(GL_DEPTH_TEST);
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
        if (m_fsrEasuShader && m_fsrRcasShader && upscaling)
            return UpscaleMode::FSR1;
        return UpscaleMode::Bilinear;
    case UpscaleMode::NIS:
        if (m_nisShader && upscaling && m_screenW * 2 >= m_outputW && m_screenH * 2 >= m_outputH)
            return UpscaleMode::NIS;
        return UpscaleMode::Bilinear;
    default:
        return UpscaleMode::Bilinear;
    }
}

// Nearest: each target pixel takes the one source pixel it falls in, no filtering. Leaves targetFBO bound and the
// viewport at its size (the output size for the UI drawn afterwards when it is the window).
void RenderSystem::CopyPass(GLuint sourceTex, GLuint targetFBO, int targetW, int targetH, bool nearest)
{
    glBindFramebuffer(GL_FRAMEBUFFER, targetFBO);
    glViewport(0, 0, targetW, targetH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(m_copyShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, sourceTex);
    glUniform1i(CachedUniformLocation(m_copyShader, "uTex"), 0);
    glUniform1i(CachedUniformLocation(m_copyShader, "uNearest"), nearest ? 1 : 0);

    glBindVertexArray(m_quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    glEnable(GL_DEPTH_TEST);
}

// AMD FSR 1: EASU scales inputTex (render resolution, tonemapped and anti-aliased) to the output resolution, then
// RCAS sharpens it into the window. Leaves the viewport at the output size for the UI drawn afterwards.
void RenderSystem::FSRPass(GLuint inputTex)
{
    const auto& rs = RenderSettings::instance();

    glDisable(GL_DEPTH_TEST);
    glBindVertexArray(m_quadVAO);

    // EASU
    AU1 con0[4], con1[4], con2[4], con3[4];
    FsrEasuCon(con0, con1, con2, con3,
        static_cast<AF1>(m_screenW), static_cast<AF1>(m_screenH),   // viewport inside the input: all of it
        static_cast<AF1>(m_screenW), static_cast<AF1>(m_screenH),   // input texture size
        static_cast<AF1>(m_outputW), static_cast<AF1>(m_outputH));  // output size

    glBindFramebuffer(GL_FRAMEBUFFER, m_upscaleOutFBO);
    glViewport(0, 0, m_outputW, m_outputH);
    glUseProgram(m_fsrEasuShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, inputTex);
    glUniform1i(CachedUniformLocation(m_fsrEasuShader, "uInput"), 0);
    glUniform4uiv(CachedUniformLocation(m_fsrEasuShader, "uCon0"), 1, con0);
    glUniform4uiv(CachedUniformLocation(m_fsrEasuShader, "uCon1"), 1, con1);
    glUniform4uiv(CachedUniformLocation(m_fsrEasuShader, "uCon2"), 1, con2);
    glUniform4uiv(CachedUniformLocation(m_fsrEasuShader, "uCon3"), 1, con3);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // RCAS. The SDK's sharpness is in stops of reduction (0 = maximum); the setting is 0..1 with 1 = maximum, mapped
    // over 0..2 stops (2 stops is already very soft).
    AU1 rcasCon[4];
    FsrRcasCon(rcasCon, (1.0f - rs.getFSRSharpness()) * 2.0f);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, m_outputW, m_outputH);
    glUseProgram(m_fsrRcasShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_upscaleOutTex);
    glUniform1i(CachedUniformLocation(m_fsrRcasShader, "uInput"), 0);
    glUniform4uiv(CachedUniformLocation(m_fsrRcasShader, "uCon"), 1, rcasCon);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glEnable(GL_DEPTH_TEST);
}

// NVIDIA Image Scaling: one NVScaler dispatch scales and sharpens inputTex (render resolution, tonemapped and
// anti-aliased, display space as the SDK asks) into the upscale output target, then an exact copy puts it in the
// window. One work group per NIS_BLOCK_WIDTH x NIS_BLOCK_HEIGHT output block; stores past the edge are dropped by GL.
// Leaves the viewport at the output size for the UI drawn afterwards.
void RenderSystem::NISPass(GLuint inputTex)
{
    NISConfig config{};
    if (!NVScalerUpdateConfig(config, RenderSettings::instance().getNISSharpness(),
            0, 0, m_screenW, m_screenH, m_screenW, m_screenH,     // input viewport: all of it
            0, 0, m_outputW, m_outputH, m_outputW, m_outputH)) {  // output viewport: all of it
        // Out of NIS's 1x-2x range (ActiveUpscaleMode already filters it): plain bilinear instead.
        CopyPass(inputTex, 0, m_outputW, m_outputH, false);
        return;
    }

    glBindBuffer(GL_UNIFORM_BUFFER, m_nisConfigUBO);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(NISConfig), &config);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
    glBindBufferBase(GL_UNIFORM_BUFFER, 3, m_nisConfigUBO);

    glUseProgram(m_nisShader);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, inputTex);
    glBindSampler(0, m_nisSampler);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_nisCoefScaleTex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_nisCoefUsmTex);
    glBindImageTexture(0, m_upscaleOutTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);

    glDispatchCompute((m_outputW + m_nisBlockW - 1) / m_nisBlockW, (m_outputH + m_nisBlockH - 1) / m_nisBlockH, 1);

    // The copy below samples what the image stores wrote.
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);

    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glBindSampler(0, 0);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);

    CopyPass(m_upscaleOutTex, 0, m_outputW, m_outputH, false);
}
