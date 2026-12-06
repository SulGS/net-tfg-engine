#ifndef RENDER_SYSTEM_HPP
#define RENDER_SYSTEM_HPP

#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include "Utils/Debug/Debug.hpp"
#include "OpenGL/Mesh.hpp"
#include "OpenGL/MeshComponent.hpp"
#include "OpenGL/Material.hpp"
#include "OpenGL/OpenGLIncludes.hpp"
#include "RenderSettings.hpp"
#include "EnvLighting.hpp"
#include "LightGrid.hpp"
#include "FrameUniforms.hpp"
#include "InstancedVariant.hpp"
#include "GpuPassTimer.hpp"
#include <glm/gtc/type_ptr.hpp>
#include <vector>
#include <string>
#include <iostream>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <filesystem>
#include <atomic>
#include <unordered_map>

#include "OpenGL/Particles/ParticleSystem.hpp"


struct GPUPointLight {
    glm::vec4 posRadius;      // xyz = world pos,  w = radius
    glm::vec4 colorIntensity; // rgb = color,       a = intensity
};

// GPU layout for the directional light uniform block, sent via a UBO (binding 2), padded to std140 rules.
struct GPUDirLight {
    glm::vec4 directionIntensity; // xyz = world-space direction (normalised, toward scene), w = intensity
    glm::vec4 colorEnabled;       // rgb = color, a = 1.0 if enabled else 0.0
    glm::mat4 lightSpaceMatrices[RenderSettings::kMaxDirShadowCascades]; // per-cascade ortho VP (world -> NDC)
    glm::vec4 cascadeTexelWorld;  // world size of one shadow texel, per cascade
    glm::vec4 cascadeDepthRange;  // world distance spanned by each cascade's [0,1] depth
    glm::vec4 params;             // x = cascade count (0 = no shadow), y = tan(light angular radius), zw unused
};

struct GPUShadowData {
    glm::mat4 lightSpaceMatrices[6]; // one per cube face
    int       lightIndex;
    float     farPlane;
    float     sourceRadius;          // PointLightComponent::sourceRadius (PCSS light size)
    int       pad;
};

// One entry of the environment probe SSBO (binding 3), std430. Layout shared with EnvLighting.hpp's EnvProbe.
struct GPUEnvProbe {
    glm::vec4 sh[9];   // irradiance / pi as order-2 SH, basis constants and cosine convolution folded in
    glm::vec4 boxMin;       // xyz = influence box min, w = blend distance
    glm::vec4 boxMax;       // xyz = influence box max, w = 1 if parallax corrected
    glm::vec4 center;       // xyz = capture position, w = cube array layer
    glm::vec4 parallaxMin;  // xyz = parallax proxy box (w unused)
    glm::vec4 parallaxMax;
};

// The 6 planes of a view-projection's clip volume (world space, normalised, pointing inward), for sphere culling.
struct ViewFrustum {
    glm::vec4 planes[6];

    explicit ViewFrustum(const glm::mat4& m)
    {
        const glm::vec4 r0(m[0][0], m[1][0], m[2][0], m[3][0]);
        const glm::vec4 r1(m[0][1], m[1][1], m[2][1], m[3][1]);
        const glm::vec4 r2(m[0][2], m[1][2], m[2][2], m[3][2]);
        const glm::vec4 r3(m[0][3], m[1][3], m[2][3], m[3][3]);
        planes[0] = r3 + r0; planes[1] = r3 - r0;
        planes[2] = r3 + r1; planes[3] = r3 - r1;
        planes[4] = r3 + r2; planes[5] = r3 - r2;
        for (glm::vec4& pl : planes) pl /= std::max(glm::length(glm::vec3(pl)), 1e-6f);
    }

    bool SphereVisible(const glm::vec3& c, float r) const
    {
        for (const glm::vec4& pl : planes)
            if (glm::dot(glm::vec3(pl), c) + pl.w < -r) return false;
        return true;
    }

    // A mesh without bounds (worldBoundingSphere false) is always visible.
    bool MeshVisible(const Mesh& mesh, const glm::mat4& model) const
    {
        glm::vec3 c;
        float r;
        return !mesh.worldBoundingSphere(model, c, r) || SphereVisible(c, r);
    }
};

// Concrete type for the mesh query used across passes.
using MeshQuery = decltype(
    std::declval<EntityManager>().CreateQuery<MeshComponent, Transform>());

// Per-frame pipeline: [EnvironmentPass, only when the sky/probes changed or captures are pending] → [GBufferPass → LinearDepthPass, only if SSAO or SSR is on] → SSAOPass → CollectLightsPass → ShadowPass → DirShadowPass → ShadingPass → AdditivePass → SSRPass → particles → MotionBlurPass → BloomPass → TonemapPass → FXAAPass [→ CopyPass (nearest), FSRPass or NISPass, per the upscale mode].
class RenderSystem : public ISystem {
public:

    RenderSystem() { drawsFrame = true; }

	bool needsReinit = false;  // Set true to reinitialise all GPU resources next frame

    // screenW/H: internal render resolution (every screen-sized target). outputW/H: the window's framebuffer, which
    // only FXAAPass draws to, scaling the render resolution image up or down to it.
    void Init(int screenW, int screenH, int outputW, int outputH);
    // Only recreates the targets when the render resolution changed; a new output size alone is free.
    void Resize(int screenW, int screenH, int outputW, int outputH);
    void ReInitShadows();

    void Update(EntityManager& entityManager,
        std::vector<EventEntry>& events,
        bool isServer,
        float deltaTime) override;

    ~RenderSystem();

    // Every render target into Render/<timestamp>/ (or dumpDir if given). Must run after a frame, before the swap.
    void DumpBuffers(std::string dumpDir = {}) const;
    // Next Update() saves the frame after each pass (stage_NN_*.png) and then DumpBuffers(), all in one folder.
    void RequestDebugDump() { m_debugDumpRequested = true; }
    // Next Update() saves only the finished frame (no UI, which is drawn after) as Render/<timestamp>.png, or as
    // Render/<name>.png when a name is given (render thread only, like Update).
    void RequestFinalFrameDump(std::string name = {}) { m_finalDumpName = std::move(name); m_finalDumpRequested = true; }
    // Upscaler the final pass really uses: the setting, or Bilinear where FSR/NIS can't apply (native, downscaling,
    // NIS past 2x).
    UpscaleMode ActiveUpscaleMode() const;
    // The stamp the dumps are named with (local time, to the second).
    static std::string DumpTimestamp();
    // Reflection probes all captured at the current settings, their SH read back, no reinit pending: a frame
    // rendered now looks like the settled one (debug F7 waits for this before each capture). Takes a frame or more after
    // a reinit for the environment pass to see the probes again, so callers also wait a few frames.
    bool IsEnvironmentSettled() const;

    void SetParticleSystem(ParticleSystem* ps) { m_particleSystem = ps; }

    int GetScreenWidth() const { return m_screenW; }
    int GetScreenHeight() const { return m_screenH; }
    int GetOutputWidth() const { return m_outputW; }
    int GetOutputHeight() const { return m_outputH; }

private:
    int MAX_LIGHTS = 512;
    int MAX_SHADOW_LIGHTS = 8;

    int m_screenW = 0, m_screenH = 0;   // render resolution
    int m_outputW = 0, m_outputH = 0;   // window framebuffer
    int m_lightCount = 0;

    ParticleSystem* m_particleSystem = nullptr;

    // Point light SSBO (binding 0)
    GLuint m_lightSSBO = 0;
    // Entity of each light in the SSBO, in buffer order (CollectLightsPass), so ShadowPass maps its slots to the
    // same indices the shaders use. 0 for the lights of a PointLightGroupComponent (never shadowed).
    std::vector<Entity> m_lightBufEntities;

    // Forward+ tiled light culling (LightGrid.hpp): per-tile light lists (SSBO binding 4) built by m_lightCullShader.
    GLuint m_lightCullShader = 0;      // compute; 0 = no GL 4.3 compute or failed build -> every light per fragment
    GLuint m_lightGridSSBO = 0;
    int    m_lightGridTilesX = 0;
    int    m_lightGridTilesY = 0;
    bool   m_lightGridReady = false;   // lists built for this frame's main view: ShadingPass uses them
    bool   m_forwardPlusEnabled = true; // NETTFG_NO_FORWARD_PLUS=1 turns it off (A/B comparisons)

    // Point light shadow resources
    GLuint m_shadowCubeArray = 0;
    GLuint m_shadowCmpSampler = 0;   // depth-compare sampler for the same cube array (hardware PCF taps, unit 8)
    GLuint m_shadowFBO = 0;
    GLuint m_shadowShader = 0;
    // The point shadow shader writes gl_Layer from the vertex stage (ARB_shader_viewport_layer_array or
    // AMD_vertex_shader_layer): one instanced draw per mesh covers every face it falls in. Without it ShadowPass
    // attaches and draws one face at a time.
    bool   m_shadowLayerFromVS = false;
    GLuint m_shadowDataSSBO = 0;
    int    m_shadowRes = 512;
    int    m_shadowCount = 0;
    int    m_shadowCasterDraws = 0; // casters drawn by ShadowPass this frame (summed over lights), for GpuPassTimer
    GpuPassTimer m_gpuTimer;        // per-pass GPU times, logged once per second

    // Directional light UBO (binding 2), one GPUDirLight struct; colorEnabled.a == 0 means the shader skips the term.
    GLuint m_dirLightUBO = 0;
    GLuint m_frameUBO = 0;          // FrameUniforms::Block at FrameUniforms::kBinding

    // Directional light cascaded shadow maps: one DEPTH32F array layer per cascade. The texture reads raw depth (PCSS
    // blocker search, unit 9); m_dirShadowCmpSampler reads it with hardware depth compare (PCF taps, unit 6).
    GLuint m_dirShadowTex = 0;   // sampler2DArray, DEPTH32F
    GLuint m_dirShadowCmpSampler = 0;
    GLuint m_dirShadowFBO = 0;
    GLuint m_dirShadowShader = 0;
    GLuint m_dirShadowShaderInstanced = 0;   // same, model per instance (InstancedVariant.hpp)
    GLuint m_dirShadowShaderMasked = 0;      // casters with a glTF MASK submesh: discard by the albedo's alpha
    int    m_dirShadowRes = 0;          // as allocated (InitDirShadowMap may lower the setting to fit the memory cap)
    int    m_dirCascadeCount = 0;       // array layers allocated
    bool   m_dirLightCastsShadows = false;

    GPUDirLight m_cpuDirLight{};  // cached copy of the directional light for CPU-side use (e.g. particles)

    // GBuffer framebuffer (layout shared with GBufferVariant.hpp). Only filled when SSAO or SSR needs it. Depth is a
    // sampleable texture (not an RBO) because SSAO/SSR reconstruct view positions from it.
    GLuint m_gbufferFBO = 0;
    GLuint m_gbufferNormalTex = 0;     // RGBA16F: xyz = view-space normal, w = perceptual roughness
    GLuint m_gbufferMaterialTex = 0;   // RGBA8:   r = metalness, g = 1 if the material has its own env reflection
    GLuint m_gbufferAlbedoTex = 0;     // RGBA8:   rgb = base colour (SSR uses it as the metals' F0)
    GLuint m_gbufferVelocityTex = 0;   // RG16F:   object-only screen motion this frame (UV units), camera motion excluded
    GLuint m_gbufferDepthTex = 0;

    // SSAO and SSR each run at the render resolution divided by their own setting (1, 2 or 4; see RenderSettings'
    // ResolutionScale). Sizes are rounded up, so reduced pixel p covers full pixels s*p .. s*p+s-1 and reads pixel s*p.
    // The scales the targets were built with; Update() rebuilds them when the settings change.
    int m_ssaoScale = 2, m_ssaoW = 1, m_ssaoH = 1;
    int m_ssrScale = 2,  m_ssrW = 1,  m_ssrH = 1;

    // View-space Z (R32F) of full pixel s*p at the SSAO scale, background = -1e6. Built once per frame from the
    // GBuffer depth so SSAO/SSR samples cost one fetch instead of a fetch plus an inverse-projection matrix multiply.
    // Motion blur reads it too. SSR gets its own copy at its scale only when the two scales differ (see SSRLinearDepth).
    GLuint m_linearDepthFBO = 0;
    GLuint m_linearDepthTex = 0;
    GLuint m_ssrLinearDepthFBO = 0;
    GLuint m_ssrLinearDepthTex = 0;
    GLuint SSRLinearDepthTex() const { return m_ssrLinearDepthTex ? m_ssrLinearDepthTex : m_linearDepthTex; }

    // SSAO: raw AO (noisy, 4x4 rotation pattern) then a depth-aware 4x4 blur that the shading pass samples (bilinear
    // upscale) on unit 7. When SSAO is off the blurred target is cleared to 1.0, so materials never branch on it.
    GLuint m_ssaoFBO = 0;
    GLuint m_ssaoTex = 0;
    GLuint m_ssaoBlurFBO = 0;
    GLuint m_ssaoBlurTex = 0;
    std::vector<glm::vec3> m_ssaoKernel;

    // SSR: reduced-res mipmapped copy of the HDR scene (rougher surfaces read blurrier mips), reduced-res trace result
    // (premultiplied colour + replace alpha), then a depth-aware upscale composite into m_hdrFBO.
    GLuint m_ssrSceneFBO = 0;
    GLuint m_ssrSceneTex = 0;
    int    m_ssrSceneMips = 1;
    GLuint m_ssrTraceFBO = 0;
    GLuint m_ssrTraceTex = 0;

    // Motion blur (McGuire-style reconstruction): full-res velocity (camera + object, as a blur radius in pixels,
    // clamped to one tile), per-tile max, 3x3 neighbour max of that, then a gather pass reading a copy of the HDR scene.
    int    m_mbTile = 16;              // tile size in pixels = max blur radius
    int    m_mbTilesW = 1, m_mbTilesH = 1;
    GLuint m_mbVelocityFBO = 0;
    GLuint m_mbVelocityTex = 0;
    GLuint m_mbTileMaxFBO = 0;
    GLuint m_mbTileMaxTex = 0;
    GLuint m_mbNeighborMaxFBO = 0;
    GLuint m_mbNeighborMaxTex = 0;
    GLuint m_mbSourceFBO = 0;
    GLuint m_mbSourceTex = 0;

    // Previous frame's transforms for velocities: camera view-projection, and each mesh entity's model matrix
    // (rebuilt every GBufferPass, so destroyed entities drop out).
    glm::mat4 m_prevViewProjection{ 1.0f };
    bool      m_hasPrevViewProjection = false;
    std::unordered_map<Entity, glm::mat4> m_prevModels;
    std::unordered_map<Entity, glm::mat4> m_currModels;

    // MSAA framebuffer
    GLuint m_msaaFBO = 0;
    GLuint m_msaaColorTex = 0;
    GLuint m_msaaDepthTex = 0;
    int    m_msaaSamples = 1;

    // HDR framebuffer + screen-quad
    GLuint m_hdrFBO = 0;
    GLuint m_hdrColorTex = 0;
    GLuint m_hdrDepthTex = 0;
    // GBufferPass ran this frame, so ShadingPass can start from its depth (see ShadingPass).
    bool m_gbufferDepthReady = false;
    GLuint m_quadVAO = 0;
    GLuint m_quadVBO = 0;

    mutable std::atomic<bool> m_debugDumpRequested{ false };
    std::atomic<bool>         m_finalDumpRequested{ false };
    std::string               m_finalDumpName;   // RequestFinalFrameDump's name, empty = timestamp
    void DumpFinalFrame() const;

    // Per-stage dump of the frame being rendered: folder for this frame (empty = not dumping) and next stage number.
    // HDRBloom: tex (HDR scene) + m_bloomPingTex * bloom strength, the sum the tonemap shader makes and never stores.
    enum class StageImage { HDR, HDRBloom, LDR, Window, Grey, Normals, Depth };
    std::string m_stageDumpDir;
    int         m_stageDumpIndex = 0;
    static std::string MakeDumpDir();
    // Saves tex (w x h, read as `kind`) as stage_NN_<name>.png when a stage dump is active. Restores the GL bindings it
    // touches, so it can run between passes. Window reads the default framebuffer's back buffer at the output size.
    void DumpStage(const char* name, StageImage kind, GLuint tex = 0, int w = 0, int h = 0);
    // Bloom resources
    GLuint m_bloomThreshFBO = 0;
    GLuint m_bloomThreshTex = 0;
    GLuint m_bloomPingFBO = 0;
    GLuint m_bloomPingTex = 0;
    GLuint m_bloomPongFBO = 0;
    GLuint m_bloomPongTex = 0;

    // LDR framebuffer
    GLuint m_ldrFBO = 0;
    GLuint m_ldrTex = 0;

    // 1x1 white R8, bound as the AO texture while SSAO's targets aren't allocated (AO = 1 everywhere).
    GLuint m_whiteTex = 0;

    // Scaling targets for the Nearest, FSR 1 and NIS modes (Bilinear needs none). Created on first use and recreated
    // whenever the render or output size changes, so they cost nothing in Bilinear. Pre-scale: FXAA's output at render
    // resolution (anti-aliasing must run before the scale); upscale output (FSR/NIS only): the upscaled image at output
    // resolution, which RCAS sharpens into the window (FSR) or which is copied to it (NIS writes it as an image, and
    // the window can't be one).
    GLuint m_preScaleFBO = 0;
    GLuint m_preScaleTex = 0;
    int    m_preScaleW = 0, m_preScaleH = 0;
    GLuint m_upscaleOutFBO = 0;
    GLuint m_upscaleOutTex = 0;
    int    m_upscaleOutW = 0, m_upscaleOutH = 0;

    // NVIDIA Image Scaling: coefficient tables (RGBA32F, 2 x 64: 8 taps per phase), constants UBO (NISConfig) and a
    // linear/clamp sampler object for the input, whatever filter its texture has. Block size follows the GPU vendor
    // (NISOptimizer); it is baked into the shader, so it's picked in CompileNISShader.
    GLuint m_nisCoefScaleTex = 0;
    GLuint m_nisCoefUsmTex = 0;
    GLuint m_nisConfigUBO = 0;
    GLuint m_nisSampler = 0;
    int    m_nisBlockW = 32, m_nisBlockH = 24;

    // Environment lighting (image-based lighting, RenderSystem_Environment.cpp; GLSL side in EnvLighting.hpp).
    // Prefiltered radiance: RGBA16F cube map array, layer 0 = the sky, layer i = probe i; mip m = GGX roughness
    // m / (mips - 1), down to 8x8 faces. Captures render into m_envCaptureCube (full mip chain, read by the prefilter
    // with filtered importance sampling and by the CPU SH projection) through m_envFBO.
    GLuint m_envBrdfLUT = 0;           // RGBA16F DFG LUT (split-sum RG + Burley diffuse B), built once in Init
    GLuint m_envPrefiltered = 0;
    int    m_envRes = 0;               // face size of the array and of the capture cube, as allocated
    int    m_envMips = 0;
    int    m_envLayers = 0;
    GLuint m_envCaptureCube = 0;
    GLuint m_envCaptureDepth = 0;      // depth renderbuffer for scene captures
    GLuint m_envFBO = 0;
    GLuint m_envProbeSSBO = 0;         // GPUEnvProbe[1 + kMaxProbes]
    // Sky-only quality (VeryLow/Low): how much of the sky's reflection is kept inside the probes' boxes, standing in
    // for the arena a capture would show (EnvLighting.hpp). Tuned by eye against the Medium preset's captures.
    static constexpr float kEnvSkyStandInReflection = 0.3f;
    std::vector<GPUEnvProbe> m_envProbeData;   // [0] = sky, [i] = probe i (SH filled once captured)
    std::vector<bool>        m_envProbeReady;  // [i] = probe i has a capture in the prefiltered array
    std::vector<bool>        m_envProbeDirty;  // [i] = needs a (re)capture; the old one stays in use meanwhile
    std::vector<bool>        m_envProbeHasSH;  // [i] = its SH arrived (async readback, see QueueCaptureSH)
    // A capture spread over frames (recaptures): the probe layer being captured and its next face; -1 = none.
    int      m_envCapLayer = -1;
    int      m_envCapFace = 0;
    // SH readbacks in flight: the capture's small mip copied into a PBO, read a few frames later once its fence has
    // signalled, so the CPU never waits for the GPU (glGetTexImage into client memory stalled the whole pipeline).
    struct PendingSH { GLuint pbo = 0; GLsizeiptr bytes = 0; GLsync fence = nullptr; int layer = -1; int n = 0;
                       uint64_t setHash = 0; uint64_t seq = 0; };
    std::vector<PendingSH> m_envPendingSH;
    uint64_t m_envPendingSeq = 0;
    // Probe captures shade with the lights nearest the probe only (no Forward+ grid there: every fragment would loop
    // over all of them). Their own small SSBO, bound at binding 0 instead of m_lightSSBO.
    GLuint   m_probeLightSSBO = 0;
    int      m_captureLightCount = 0;
    std::vector<GPUPointLight> m_cpuLights;   // this frame's light SSBO contents (CollectLightsPass)
    int      m_envProbeCount = 0;      // probes in the SSBO after the sky
    bool     m_envSkyReady = false;
    uint64_t m_envSkyHash = 0;         // sky + directional light the current layer 0 was rendered with
    GLuint   m_envSkySource = 0;       // the game's sky cube map, RGBA16F + mips (0 = none: black sky)
    int      m_envSkySourceSize = 0;
    uint64_t m_envSkyFacesHash = 0;    // face asset names m_envSkySource was loaded from
    uint64_t m_envProbeSetHash = 0;    // probe placement the current captures belong to
    bool     m_envProbeLimitWarned = false;
    bool     m_envMissingWarned = false;   // EnvironmentPass said once why it can't run

    // Shader programs
    GLuint m_gbufferShader = 0;
    GLuint m_gbufferShaderInstanced = 0;     // same, model per instance, for meshes that did not move this frame
    GLuint m_gbufferShaderMasked = 0;        // same with the alpha test, for meshes with a glTF MASK submesh
    GLuint m_tonemapShader = 0;
    GLuint m_bloomThreshShader = 0;
    GLuint m_bloomKawaseShader = 0;
    GLuint m_fxaaShader = 0;
    GLuint m_ssaoShader = 0;
    GLuint m_ssaoBlurShader = 0;
    GLuint m_ssrShader = 0;
    GLuint m_ssrCopyShader = 0;
    GLuint m_ssrCompositeShader = 0;
    GLuint m_linearDepthShader = 0;
    GLuint m_mbVelocityShader = 0;
    GLuint m_mbTileMaxShader = 0;
    GLuint m_mbNeighborMaxShader = 0;
    GLuint m_mbGatherShader = 0;
    GLuint m_fsrEasuShader = 0;
    GLuint m_fsrRcasShader = 0;
    GLuint m_nisShader = 0;    // compute
    GLuint m_copyShader = 0;   // final copy to the window without FXAA / Nearest scaling (see CompileCopyShader)
    GLuint m_envSkyShader = 0;        // sky cube map resampled into one cube face
    GLuint m_envPrefilterShader = 0;  // GGX prefilter of the capture cube into one face/mip of the array
    GLuint m_envBrdfShader = 0;       // split-sum BRDF LUT
    GLuint m_envEquirectShader = 0;   // equirectangular sky panorama into one cube face

    // Initialisation helpers
    void InitLightSSBO();
    void InitShadowCubeArray();
    void InitDirLightUBO();
    void InitDirShadowMap();
    void InitGBufferFBO();
    void InitMSAAFBO();
    void InitHDRFBO();
    void InitBloom();
    void DeleteBloom();
    void InitLDRFBO();
    void InitScreenSpace(); // reduced-res linear depth + SSAO + SSR targets (at the settings' scales), motion blur
    void DeleteScreenSpace();
    // Bloom and screen-space (SSAO / SSR / motion blur) targets exist only while one of their effects is enabled:
    // allocated when it is switched on, freed when switched off. Disabled, they were ~50 MB of VRAM per world at
    // 1366x768 for nothing, twice over while two worlds coexist during a scene switch.
    void EnsureEffectTargets();
    // Deletes every GL object this system owns and zeroes the names; the destructor, and Update() before re-running
    // Init() on needsReinit (which used to allocate a whole second set over the first, leaking it).
    void ReleaseGPUResources();
    void InitScreenQuad();
    // (Re)creates the pre-scale target, and the upscale output one if withOutput, when missing or the render/output
    // size changed.
    void EnsureScaleTargets(bool withOutput);
    void DeleteScaleTargets();

    void ResolveMSAA();

    // Shader compilation helpers
    static GLuint CompileStage(GLenum type, const char* src);
    static GLuint LinkProgram(std::initializer_list<GLuint> stages);

    void CompileGBufferShader();
    void CompileShadowShader();
    void CompileDirShadowShader();
    void CompileTonemapShader();
    void CompileBloomShaders();
    void CompileFXAAShader();
    void CompileSSAOShaders(); // also the linear depth shader both effects share
    void CompileSSRShader();
    void CompileMotionBlurShaders();
    void CompileFSRShaders();
    void CompileNISShader();   // also the coefficient textures, UBO and sampler it uses
    void DeleteNIS();
    void CompileCopyShader();
    void CompileEnvironmentShaders();

    // Environment lighting (RenderSystem_Environment.cpp).
    void InitEnvironment();             // BRDF LUT, probe SSBO, capture FBO (needs the quad and the env shaders)
    void AllocateEnvironmentMaps(int res, int layers);
    void DeleteEnvironmentMaps();       // the array and the capture cube; the LUT and SSBO stay
    // Sky and probes up to date: re-renders the sky when it (or the directional light) changed, captures pending probes
    // (a few per frame, so a level with many doesn't stall one frame), uploads the probe SSBO. Runs after
    // CollectLightsPass (needs the directional light) and before the frame's shadow passes (it renders its own).
    void EnvironmentPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery);
    bool LoadSkyCubemap(const EnvironmentSkyComponent& sky);
    bool LoadSkyEquirect(const std::string& name);   // panorama -> m_envSkySource
    void DeleteSkyCubemap();
    void DrawSkyFace(const EnvironmentSkyComponent& sky, int face);   // into whatever cube face is attached
    void RenderSkyToCapture(const EnvironmentSkyComponent& sky);
    // The 6 faces of the static scene seen from pos into the capture cube, the sky behind it.
    // Faces [firstFace, firstFace + faceCount) only, so a capture can be spread over several frames.
    void CaptureProbeScene(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const EnvironmentSkyComponent& sky, const glm::vec3& pos, float nearPlane, float farPlane,
        int firstFace = 0, int faceCount = 6);
    // Capture cube (mips regenerated here) -> prefiltered array layer.
    void PrefilterCaptureInto(int layer);
    // SH of the capture cube into `out` right now (synchronous readback: the sky, on a change).
    void ProjectCaptureSH(GPUEnvProbe& out);
    // Same for a probe layer, without waiting: queued here, written by PollCaptureSH when the GPU is done.
    void QueueCaptureSH(int layer);
    // Finishes the readbacks whose fence has signalled (all of them, waiting, with waitAll).
    void PollCaptureSH(bool waitAll);
    void FinishCaptureSH(PendingSH& p, bool wait);
    void ReleasePendingSH();
    // The lights nearest `pos` into m_probeLightSSBO (m_captureLightCount of them).
    void UploadCaptureLights(const glm::vec3& pos);
    bool EnvironmentActive() const;     // setting on and the sky map built: what uEnvEnabled says

    // Lighting inputs every lit material reads, shared by ShadingPass and the probe captures: light SSBOs/UBO, shadow
    // maps (units 5, 6, 8, 9), SSAO (unit 7) and the environment (units 10, 11, SSBO 3). probeCapture: AO 1, no point
    // light shadows (this frame's maps include moving casters), and the environment is the sky alone (the probe being
    // captured, and those around it, must not show up in it).
    // Binds the lights, shadows, environment and Forward+ inputs and uploads the frame uniform block for this
    // viewpoint (the camera, or a probe face: no SSAO, no point shadows, no light grid).
    void BindLightingInputs(bool probeCapture, const glm::vec3& cameraPos);
    void UnbindLightingInputs();
    void UploadFrameUniforms(const glm::vec3& cameraPos, bool probeCapture);

    // glGetUniformLocation through a cache keyed by (program, name POINTER): `name` must be a string literal (or
    // otherwise outlive the program). The post-process / pass code looked ~100 names up by string every frame.
    // Emptied by LinkProgram, since a new program can reuse a deleted one's id.
    static GLint CachedUniformLocation(GLuint program, const char* name);

    // ---- Instanced batches (InstancedVariant.hpp) ----
    // Per-instance data of every batch this frame, appended into one stream buffer (orphaned at the frame start and
    // whenever it fills up; grows to the frame's need).
    GLuint     m_instanceVBO = 0;
    GLsizeiptr m_instanceCapacity = 0;
    GLintptr   m_instanceOffset = 0;
    // Copies `count` instances into the stream buffer; returns their byte offset for Mesh::drawInstanced.
    GLintptr UploadInstances(const InstancedVariant::Instance* data, size_t count);
    void BeginInstanceFrame();

    struct DrawItem { MeshComponent* meshC; glm::mat4 model; };
    // Draws the items with their own materials, in their order, except that items sharing a MeshBuffer and a Material
    // go out together as ONE instanced draw (at the position of the first of them) when the material has an instanced
    // variant. additive: geometry only, uCameraPos (and per-mesh uCameraPosLocal, which rules out batching) set.
    void DrawItemsBatched(const std::vector<DrawItem>& items, const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos, bool additive);

    // Per-frame passes
    // Clears targetFBO and draws sourceTex (render resolution) over all of it with the copy shader.
    void CopyPass(GLuint sourceTex, GLuint targetFBO, int targetW, int targetH, bool nearest);
    void GBufferPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection);
    // View-space Z of every scale-th pixel into fbo (w x h).
    void LinearDepthPass(const glm::mat4& projection, GLuint fbo, int w, int h, int scale);
    void SSAOPass(const glm::mat4& projection);
    // Fills the blurred AO target with 1.0 (no occlusion), what the shading pass reads when SSAO is off.
    void ClearSSAO();
    void SSRPass(const glm::mat4& projection);
    void MotionBlurPass(const glm::mat4& viewProjection, float deltaTime);
    void CollectLightsPass(EntityManager& em, const glm::vec3& cameraPos);
    // Forward+: per-tile light lists for this frame's main view (after GBufferPass, which gives the depth bounds).
    void LightCullPass(const glm::mat4& view, const glm::mat4& projection);
    void CompileLightCullShader();  // also handles directional light
    // Point light shadows for the visible shadow-casting lights nearest the camera, up to MAX_SHADOW_LIGHTS.
    void ShadowPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& viewProjection, const glm::vec3& cameraPos);
    // probeCapture: only reflectionProbeVisible meshes cast (no ghost shadows of moving objects in the captures).
    void DirShadowPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection, float cameraNear, float cameraFar,
        bool probeCapture = false);
    void ShadingPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos);
    void AdditivePass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos);
    // Alpha-blended (glTF BLEND) submeshes over the shaded scene, farthest mesh first, lit like the opaque ones.
    void TransparentPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos);
    void BloomPass();
    void TonemapPass();
    // Final pass to the window in Bilinear mode. Draws to targetFBO at its size (render resolution for the Nearest/FSR
    // pre-scale target, output otherwise).
    void FXAAPass(GLuint targetFBO, int targetW, int targetH);
    // EASU (render -> output resolution) then RCAS into the window. Replaces the bilinear scale in FXAAPass.
    void FSRPass(GLuint inputTex);
    // NVScaler compute pass (render -> output resolution) into the upscale output target, then a copy into the window.
    void NISPass(GLuint inputTex);
    // Upscale mode actually used this frame: the setting, except FSR1/NIS fall back to Bilinear when they can't apply
    // (native or higher render resolution, beyond 2x for NIS, shaders failed) and nothing but Bilinear is needed at
    // native resolution.
};

#endif // RENDER_SYSTEM_HPP