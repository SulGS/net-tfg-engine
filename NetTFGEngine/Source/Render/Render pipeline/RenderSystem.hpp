#ifndef RENDER_SYSTEM_HPP
#define RENDER_SYSTEM_HPP

#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Render/Mesh.hpp"
#include "Render/MeshComponent.hpp"
#include "Render/Material.hpp"
#include "Render/RenderIncludes.hpp"
#include "RenderSettings.hpp"
#include "EnvLighting.hpp"
#include "LightGrid.hpp"
#include "FrameUniforms.hpp"
#include "InstancedVariant.hpp"
#include "GpuPassTimer.hpp"
#include "PassUniforms.hpp"
#include "Passes/PassUtils.hpp"
#include "Passes/VelocityPass.hpp"
#include "Passes/TemporalAA.hpp"
#include "Passes/BloomPass.hpp"
#include "Passes/AutoExposure.hpp"
#include "Passes/Tonemapper.hpp"
#include "Passes/MotionBlur.hpp"
#include "Passes/SceneScaler.hpp"
#include "Passes/VolumetricFog.hpp"
#include "Passes/AmbientOcclusion.hpp"
#include "Passes/ContactShadows.hpp"
#include "Passes/HiZPyramid.hpp"
#include "Passes/OcclusionCuller.hpp"
#include "Passes/ScreenSpaceGI.hpp"
#include "Passes/DecalPass.hpp"
#include "Passes/SkinningPass.hpp"
#include "Passes/SpriteRenderer.hpp"
#include "Render/RenderLayouts.hpp"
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

#include "Render/Particles/ParticleSystem.hpp"


struct GPUPointLight {
    glm::vec4 posRadius;      // xyz = world pos,  w = radius
    glm::vec4 colorIntensity; // rgb = color,       a = intensity
};

// GPU layout for the directional light uniform block, padded to std140 rules.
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

// One entry of the environment probe buffer, std430. Layout shared with EnvLighting.hpp's EnvProbe.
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
        planes[4] = r2;      planes[5] = r3 - r2;   // clip z in [0, w]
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

// Per-frame pipeline (Update has the order): CollectLightsPass → [EnvironmentPass, only when the sky/probes changed or
// captures are pending] → [GBufferPass → VelocityPass → LinearDepthPass, when an effect needs them, with DecalPass and HiZPyramid] → AmbientOcclusion →
// ShadowPass → DirShadowPass → LightCullPass → ShadingPass → [ScreenSpaceGI] → [VolumetricFog] → AdditivePass → SSRPass → TransparentPass → particles →
// [TemporalAA] → HandOverScene → [MotionBlur] → [BloomPass] → [AutoExposure] → Tonemapper → FXAAPass [→ CopyPass (nearest), FSRPass or NISPass, per the
// upscale mode]. The passes that draw the scene's meshes live here; self-contained effects are modules in Passes/.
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
    // rendered now looks like the settled one (debug F7 and F8 wait for this before each capture). Takes a frame or more after
    // a reinit for the environment pass to see the probes again, so callers also wait a few frames.
    bool IsEnvironmentSettled() const;

    void SetParticleSystem(ParticleSystem* ps) { m_particleSystem = ps; }

    int GetScreenWidth() const { return m_screenW; }
    int GetScreenHeight() const { return m_screenH; }
    int GetOutputWidth() const { return m_outputW; }
    int GetOutputHeight() const { return m_outputH; }
    // Meshes occlusion culling left out of the last frame.
    int GetOccludedCount() const { return m_occludedCount; }

private:
    int MAX_LIGHTS = 512;
    int MAX_SHADOW_LIGHTS = 8;

    int m_screenW = 0, m_screenH = 0;   // render resolution
    int m_outputW = 0, m_outputH = 0;   // window framebuffer
    int m_lightCount = 0;

    ParticleSystem* m_particleSystem = nullptr;

    // This frame's CPU-written data (Device::AllocTransient), part of the frame group. Emptied at the start of Update.
    rhi::BufferSlice m_lightSlice;       // GPUPointLight[], m_lightCount of them
    rhi::BufferSlice m_shadowSlice;      // GPUShadowData[], m_shadowCount of them
    rhi::BufferSlice m_dirLightSlice;    // GPUDirLight; colorEnabled.a == 0 means the shader skips the term
    rhi::BufferSlice m_envProbeSlice;    // GPUEnvProbe[], the sky first
    rhi::BufferSlice m_captureLightSlice;   // lights of the probe being captured (UploadCaptureLights)
    // Entity of each light in the SSBO, in buffer order (CollectLightsPass), so ShadowPass maps its slots to the
    // same indices the shaders use. 0 for the lights of a PointLightGroupComponent (never shadowed).
    std::vector<Entity> m_lightBufEntities;

    // Forward+ tiled light culling (LightGrid.hpp): per-tile light lists built by m_lightCullPipe.
    rhi::Pipeline m_lightCullPipe;       // null = no compute support or failed build -> every light per fragment
    rhi::Buffer m_lightGridSSBO;
    int    m_lightGridTilesX = 0;
    int    m_lightGridTilesY = 0;
    bool   m_lightGridReady = false;   // lists built for this frame's main view: ShadingPass uses them
    bool   m_forwardPlusEnabled = true; // NETTFG_NO_FORWARD_PLUS=1 turns it off (A/B comparisons)

    // Point light shadow resources
    rhi::Texture m_shadowCubeArray;
    rhi::Sampler m_shadowCmpSampler;   // depth-compare sampler for the same cube array (hardware PCF taps)
    rhi::Program m_shadowProgram;
    rhi::Pipeline m_shadowPipe;          // built with the bias below; again when the setting changes
    float  m_shadowBiasSlope = 0.0f, m_shadowBiasConstant = 0.0f;
    // The point shadow shader writes gl_Layer from the vertex stage (ARB_shader_viewport_layer_array or
    // AMD_vertex_shader_layer): one instanced draw per mesh covers every face it falls in. Without it ShadowPass
    // renders one pass per face.
    bool   m_shadowLayerFromVS = false;
    int    m_shadowRes = 512;
    int    m_shadowCount = 0;
    int    m_shadowCasterDraws = 0; // casters drawn by ShadowPass this frame (summed over lights), for GpuPassTimer
    GpuPassTimer m_gpuTimer;        // per-pass GPU times, logged once per second

    // Directional light cascaded shadow maps: one DEPTH32F array layer per cascade. The texture reads raw depth (PCSS
    // blocker search); m_dirShadowCmpSampler reads it with hardware depth compare (PCF taps).
    rhi::Texture m_dirShadowTex;   // sampler2DArray, DEPTH32F
    rhi::Sampler m_dirShadowCmpSampler;
    rhi::Pipeline m_dirShadowPipe;
    rhi::Pipeline m_dirShadowPipeInstanced;   // same, model per instance (InstancedVariant.hpp)
    rhi::Pipeline m_dirShadowPipeMasked;      // casters with a glTF MASK submesh: discard by the albedo's alpha
    int    m_dirShadowRes = 0;          // as allocated (InitDirShadowMap may lower the setting to fit the memory cap)
    int    m_dirCascadeCount = 0;       // array layers allocated
    bool   m_dirLightCastsShadows = false;

    GPUDirLight m_cpuDirLight{};  // cached copy of the directional light for CPU-side use (e.g. particles)

    // GBuffer (layout shared with GBufferVariant.hpp). Only filled when SSAO or SSR needs it. Depth is a
    // sampleable texture because SSAO/SSR reconstruct view positions from it.
    rhi::Texture m_gbufferNormalTex;     // RGBA16F: xyz = view-space normal, w = perceptual roughness
    rhi::Texture m_gbufferMaterialTex;   // RGBA8:   r = metalness, g = 1 if the material has its own env reflection
    rhi::Texture m_gbufferAlbedoTex;     // RGBA8:   rgb = base colour (SSR uses it as the metals' F0)
    rhi::Texture m_gbufferVelocityTex;   // RG16F:   object-only screen motion this frame (UV units), camera motion excluded
    rhi::Texture m_gbufferDepthTex;

    // SSAO and SSR each run at the render resolution divided by their own setting (1, 2 or 4; see RenderSettings'
    // ResolutionScale). Sizes are rounded up, so reduced pixel p covers full pixels s*p .. s*p+s-1 and reads pixel s*p.
    // The scales the targets were built with; Update() rebuilds them when the settings change.
    int m_ssaoScale = 2, m_ssaoW = 1, m_ssaoH = 1;
    int m_ssrScale = 2,  m_ssrW = 1,  m_ssrH = 1;

    // View-space Z (R32F) of full pixel s*p at the SSAO scale, background = -1e6. Built once per frame from the
    // GBuffer depth so SSAO/SSR samples cost one fetch instead of a fetch plus an inverse-projection matrix multiply.
    // Motion blur reads it too. SSR gets its own copy at its scale only when the two scales differ (see SSRLinearDepth).
    rhi::Texture m_linearDepthTex;
    rhi::Texture m_ssrLinearDepthTex;
    rhi::Texture SSRLinearDepthTex() const { return m_ssrLinearDepthTex ? m_ssrLinearDepthTex : m_linearDepthTex; }


    // SSR: reduced-res mipmapped copy of the HDR scene (rougher surfaces read blurrier mips), reduced-res trace result
    // (premultiplied colour + replace alpha), then a depth-aware upscale composite into the HDR scene.
    rhi::Texture m_ssrSceneTex;
    int    m_ssrSceneMips = 1;
    rhi::Texture m_ssrTraceTex;

    // The frame being rendered, for the modules of Passes/ (and the passes here as they move there).
    FrameContext m_ctx;
    VelocityPass m_velocityPass;
    TemporalAA   m_taa;
    MotionBlur   m_motionBlur;
    SceneScaler  m_sceneScaler;
    BloomPass    m_bloom;
    AutoExposure m_autoExposure;
    Tonemapper   m_tonemapper;
    AmbientOcclusion    m_ao;
    ContactShadows      m_contactShadows;
    TemporalAccumulator m_ssrAccumulator;
    HiZPyramid          m_hiZ;
    OcclusionCuller     m_occlusion;
    bool                m_occlusionOn = false;   // this frame: the GBuffer and the shading leave out the same meshes
    int                 m_occludedCount = 0;     // meshes left out of this frame
    ScreenSpaceGI       m_ssgi;
    DecalPass           m_decals;
    SkinningPass        m_skinning;
    SpriteRenderer      m_sprites;
    // Sprites over the finished opaque scene (after the transparent meshes). False if none were drawn.
    bool SpritePass(EntityManager& em, const glm::vec3& cameraPos);
    void ScreenSpaceGIPass();
    float        m_contactShadowLength = 0.0f;   // the directional light's (CollectLightsPass)
    bool         m_hideAO = false;               // stage dump: shade as if there were no AO
    VolumetricFog m_fog;
    // The scene's fog for this frame, laid over what is drawn so far; what comes after looks it up (engine/fog.glsl).
    void FogPass(EntityManager& em);
    // The line between the two resolutions, right after temporal anti-aliasing: everything before it works at the render
    // resolution, everything after it at the size of m_ctx.color as this leaves it. That is still the render resolution
    // unless something takes the scene to the output's here: now only RenderSettings::getPostAtOutputResolution, and the
    // place for a temporal upscaler (which would also take TemporalAA's, with the same inputs from m_ctx). The final scale
    // (FSR 1, NIS...) then finds an image that is already the window's size.
    void HandOverScene();
    glm::ivec2 m_postSize{ 1 };   // of m_ctx.color since then
    uint64_t     m_frame = 0;
    int          m_msaaRequested = 1;   // the setting m_msaaSamples came from
    bool         m_asyncRequested = false;   // the setting the targets were made for (rhi::TextureDesc::asyncCompute)
    bool         AsyncTargets() const { return m_asyncRequested && rhi::D().Info().asyncCompute; }
    // Last frame's camera (no jitter), and whether this one continues it (not after a resize or a frame without camera).
    glm::mat4 m_prevViewProjection{ 1.0f };
    bool      m_hasPrevViewProjection = false;
    void BeginFrameContext(Camera& camera, const glm::mat4& view, const glm::vec3& cameraPos, float deltaTime);

    // Previous frame's model matrix of each mesh entity, for velocities (rebuilt every GBufferPass, so destroyed
    // entities drop out).
    std::unordered_map<Entity, glm::mat4> m_prevModels;
    std::unordered_map<Entity, glm::mat4> m_currModels;

    // Multisampled scene targets (ShadingPass resolves them into the HDR ones)
    rhi::Texture m_msaaColorTex;
    rhi::Texture m_msaaDepthTex;
    int    m_msaaSamples = 1;

    // HDR scene + screen-quad
    rhi::Texture m_hdrColorTex;
    rhi::Texture m_hdrDepthTex;
    // GBufferPass ran this frame, so ShadingPass can start from its depth (see ShadingPass).
    bool m_gbufferDepthReady = false;
    rhi::Buffer m_quadVBO;

    mutable std::atomic<bool> m_debugDumpRequested{ false };
    std::atomic<bool>         m_finalDumpRequested{ false };
    std::string               m_finalDumpName;   // RequestFinalFrameDump's name, empty = timestamp
    void DumpFinalFrame() const;

    // Per-stage dump of the frame being rendered: folder for this frame (empty = not dumping) and next stage number.
    // HDRBloom: tex (HDR scene) + m_bloom's result * bloom strength, the sum the tonemap shader makes and never stores.
    enum class StageImage { HDR, HDRBloom, LDR, Window, Grey, Normals, Depth };
    std::string m_stageDumpDir;
    int         m_stageDumpIndex = 0;
    static std::string MakeDumpDir();
    // Saves tex (w x h, read as `kind`) as stage_NN_<name>.png when a stage dump is active. Between passes. Window reads
    // the back buffer.
    void DumpStage(const char* name, StageImage kind, rhi::Texture tex = {}, int w = 0, int h = 0);
    // LDR image, m_postSize
    rhi::Texture m_ldrTex;

    // 1x1 white R8, bound as the AO texture while SSAO's targets aren't allocated (AO = 1 everywhere).
    rhi::Texture m_whiteTex;

    // Scaling targets for the Nearest, FSR 1 and NIS modes (Bilinear needs none). Created on first use and recreated
    // whenever the render or output size changes, so they cost nothing in Bilinear. Pre-scale: FXAA's output at render
    // resolution (anti-aliasing must run before the scale); upscale output (FSR/NIS only): the upscaled image at output
    // resolution, which RCAS sharpens into the window (FSR) or which is copied to it (NIS writes it as an image, and
    // the window can't be one).
    rhi::Texture m_preScaleTex;
    int    m_preScaleW = 0, m_preScaleH = 0;
    rhi::Texture m_upscaleOutTex;
    int    m_upscaleOutW = 0, m_upscaleOutH = 0;

    // NVIDIA Image Scaling: coefficient tables (RGBA32F, 2 x 64: 8 taps per phase), and a
    // linear/clamp sampler object for the input, whatever filter its texture has. Block size follows the GPU vendor
    // (NISOptimizer); it is baked into the shader, so it's picked in CompileNISShader.
    rhi::Texture m_nisCoefScaleTex;
    rhi::Texture m_nisCoefUsmTex;
    rhi::Sampler m_nisSampler;
    int    m_nisBlockW = 32, m_nisBlockH = 24;

    // Environment lighting (image-based lighting, RenderSystem_Environment.cpp; GLSL side in EnvLighting.hpp).
    // Prefiltered radiance: RGBA16F cube map array, layer 0 = the sky, layer i = probe i; mip m = GGX roughness
    // m / (mips - 1), down to 8x8 faces. Captures render into m_envCaptureCube (full mip chain, read by the prefilter
    // with filtered importance sampling and by the CPU SH projection) one pass per face.
    rhi::Texture m_envBrdfLUT;           // RGBA16F DFG LUT (split-sum RG + Burley diffuse B), built once in Init
    rhi::Texture m_envPrefiltered;
    int    m_envRes = 0;               // face size of the array and of the capture cube, as allocated
    int    m_envMips = 0;
    int    m_envLayers = 0;
    rhi::Texture m_envCaptureCube;
    rhi::Texture m_envCaptureDepth;      // depth of the scene captures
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
    // SH readbacks in flight: the capture's small mip, copied on the GPU and read a few frames later once that is done, so the CPU never waits for the GPU (a synchronous read into client memory stalled the whole pipeline).
    struct PendingSH { rhi::Readback read; int layer = -1; int n = 0; uint64_t setHash = 0; uint64_t seq = 0; };
    std::vector<PendingSH> m_envPendingSH;
    uint64_t m_envPendingSeq = 0;
    // Probe captures shade with the lights nearest the probe only (no Forward+ grid there: every fragment would loop
    // over all of them). They go in the frame group instead of m_lightSlice (m_captureLightSlice).
    int      m_captureLightCount = 0;
    std::vector<GPUPointLight> m_cpuLights;   // this frame's light SSBO contents (CollectLightsPass)
    int      m_envProbeCount = 0;      // probes in the SSBO after the sky
    bool     m_envSkyReady = false;
    uint64_t m_envSkyHash = 0;         // sky + directional light the current layer 0 was rendered with
    rhi::Texture  m_envSkySource;      // the game's sky cube map, RGBA16F + mips (null = none: black sky)
    int      m_envSkySourceSize = 0;
    uint64_t m_envSkyFacesHash = 0;    // face asset names m_envSkySource was loaded from
    bool     m_skyBackgroundOn = false;   // this frame has a sky to show behind the scene; set by EnvironmentPass, with:
    glm::mat3 m_skyBackgroundRotation = glm::mat3(1.0f);   // world -> sky
    float    m_skyBackgroundIntensity = 1.0f;
    uint64_t m_envProbeSetHash = 0;    // probe placement the current captures belong to
    bool     m_envProbeLimitWarned = false;
    bool     m_envMissingWarned = false;   // EnvironmentPass said once why it can't run

    // Pipelines of the engine's passes (each owns its program)
    rhi::Pipeline m_gbufferPipe;
    rhi::Pipeline m_gbufferPipeInstanced;     // model per instance, for meshes that did not move this frame
    rhi::Pipeline m_gbufferPipeMasked;        // with the alpha test, for meshes with a glTF MASK submesh
    rhi::Pipeline m_fxaaPipe;
    rhi::Pipeline m_ssrPipe;
    rhi::Pipeline m_ssrHiZPipe[3];       // over the Hi-Z pyramid, for SSR scale 1 << i
    rhi::Pipeline m_ssrCopyPipe;
    rhi::Pipeline m_ssrCompositePipe;
    rhi::Pipeline m_linearDepthPipe;
    rhi::Pipeline m_fsrEasuPipe;
    rhi::Pipeline m_fsrRcasPipe;
    rhi::Pipeline m_nisPipe;             // compute
    rhi::Pipeline m_copyPipe;            // final copy to the window without FXAA / Nearest scaling (see CompileCopyShader)
    rhi::Pipeline m_envSkyPipe;          // sky cube map resampled into one cube face
    rhi::Pipeline m_envSkyBackPipe;      // the same behind a probe capture's scene
    rhi::Pipeline m_skyBackgroundPipe;   // skybox behind the frame: in ShadingPass, at its sample count
    rhi::Pipeline m_envPrefilterPipe;    // GGX prefilter of the capture cube into one face/mip of the array
    rhi::Pipeline m_envBrdfPipe;         // split-sum BRDF LUT
    rhi::Pipeline m_envEquirectPipe;     // equirectangular sky panorama into one cube face

    // How meshes are drawn with their own Materials in each pass (RenderLayouts::MeshPass ids, set in Init).
    int m_passGBuffer = -1;         // materials with a GBuffer variant
    int m_passShading = -1;         // own depth
    int m_passShadingReuse = -1;    // over the GBuffer's depth
    int m_passCapture = -1;         // probe captures
    int m_passAdditive = -1;
    int m_passTransparent = -1;

    // Initialisation helpers
    void InitMeshPasses();
    void InitShadowCubeArray();
    void InitDirShadowMap();
    void InitGBufferTargets();
    void InitMSAATargets();
    void InitHDRTargets();
    void InitScreenSpace(); // reduced-res linear depth + SSAO + SSR targets (at the settings' scales), motion blur
    void DeleteScreenSpace();
    // Screen-space (SSAO / SSR / motion blur) targets exist only while one of their effects is enabled:
    // allocated when it is switched on, freed when switched off. Disabled, they were ~50 MB of VRAM per world at
    // 1366x768 for nothing, twice over while two worlds coexist during a scene switch.
    void EnsureEffectTargets();
    // Deletes every GPU object this system owns and zeroes the names; the destructor, and Update() before re-running
    // Init() on needsReinit (which used to allocate a whole second set over the first, leaking it).
    void ReleaseGPUResources();
    void InitScreenQuad();
    // (Re)creates the pre-scale target, and the upscale output one if withOutput, when missing or the render/output
    // size changed.
    void EnsureScaleTargets(bool withOutput);
    void DeleteScaleTargets();

    // Pipelines from GLSL, null when it doesn't build (logged). Full-screen: the fragment shader gets vUV and draws with
    // DrawFullscreen; its inputs are bindings 0.. and its parameters `uniform Pass` (PassUniforms.hpp).
    static rhi::Pipeline BuildFullscreen(const char* name, const std::string& frag, rhi::Format target,
        const rhi::RenderState& state = {}, rhi::Format depth = rhi::Format::Undefined);
    static rhi::Pipeline BuildMesh(const char* name, const std::string& vert, const std::string& frag,
        const rhi::RenderState& state, const rhi::TargetFormats& targets, bool instanced);
    static rhi::Pipeline BuildCompute(const char* name, const std::string& source);
    static rhi::TargetFormats GBufferFormats();

    // The full-screen triangle, inside a pass.
    void DrawFullscreen(rhi::Pipeline pipe, const std::vector<rhi::BindEntry>& inputs, const void* constants, size_t size);
    // A whole pass that is one full-screen triangle into one level/layer of `target`. The inputs are its declared reads.
    // load: DontCare when it writes every pixel, Load when it draws over what is there.
    template <typename T>
    void FullscreenPass(const char* name, rhi::Texture target, rhi::Pipeline pipe, const std::vector<rhi::BindEntry>& inputs,
        const T& constants, rhi::LoadOp load = rhi::LoadOp::DontCare, int mip = 0, int layer = 0)
    {
        PassUtils::Fullscreen(m_quadVBO, name, target, pipe, inputs, constants, load, mip, layer);
    }
    // A pass over the finished scene: HDR colour and depth as they are.
    rhi::RenderPassDesc ScenePass(const char* name) const;

    void CompileGBufferShader();
    void CompileShadowShader();
    void CompileDirShadowShader();
    void CompileFXAAShader();
    void CompileLinearDepthShader();
    void CompileSSRShader();
    void CompileFSRShaders();
    void CompileNISShader();   // also the coefficient textures and the sampler it uses
    void DeleteNIS();
    void CompileCopyShader();
    void CompileEnvironmentShaders();

    // Environment lighting (RenderSystem_Environment.cpp).
    void InitEnvironment();             // BRDF LUT (needs the quad and the env shaders)
    void AllocateEnvironmentMaps(int res, int layers);
    void DeleteEnvironmentMaps();       // the array and the capture cube; the LUT stays
    // Sky and probes up to date: re-renders the sky when it (or the directional light) changed, captures pending probes
    // (a few per frame, so a level with many doesn't stall one frame), uploads the probe data. Runs after
    // CollectLightsPass (needs the directional light) and before the frame's shadow passes (it renders its own).
    void EnvironmentPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery);
    bool LoadSkyCubemap(const EnvironmentSkyComponent& sky, int maxFace);
    bool LoadSkyEquirect(const std::string& name, int maxFace);   // panorama -> m_envSkySource
    // Loads m_envSkySource if the component's images (or the size allowed) changed; true if it did.
    bool UpdateSkySource(const EnvironmentSkyComponent& sky, int maxFace);
    // Skybox: the sky in every pixel without geometry. Inside the shading pass, after its draws.
    void DrawSkyBackground(const glm::mat4& view, const glm::mat4& projection);
    void DeleteSkyCubemap();
    void DrawSkyFace(rhi::Pipeline pipe, const EnvironmentSkyComponent& sky, int face);   // inside a pass on that cube face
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
    // Finishes the readbacks the GPU is done with (all of them, waiting, with waitAll).
    void PollCaptureSH(bool waitAll);
    void FinishCaptureSH(PendingSH& p, bool wait);
    void ReleasePendingSH();
    // The lights nearest `pos` into m_captureLightSlice (m_captureLightCount of them).
    void UploadCaptureLights(const glm::vec3& pos);
    bool EnvironmentActive() const;     // setting on and the sky map built: what uEnvEnabled says

    // The frame group every lit material reads, shared by ShadingPass, TransparentPass and the probe captures: lights,
    // shadow maps, SSAO, environment, Forward+ lists and the frame uniform block for this viewpoint. probeCapture: AO 1,
    // no point light shadows (this frame's maps include moving casters), only the lights nearest the probe, no light
    // grid, and the environment is the sky alone (the probe being captured, and those around it, must not show up in it).
    // Inside a pass that declared LightingReads().
    void BindLightingInputs(bool probeCapture, const glm::vec3& cameraPos);
    std::vector<rhi::Texture> LightingReads(bool probeCapture) const;
    rhi::BufferSlice FrameUniformsFor(const glm::vec3& cameraPos, bool probeCapture) const;

    // ---- Instanced batches (InstancedVariant.hpp) ----
    static rhi::BufferSlice UploadInstances(const std::vector<InstancedVariant::Instance>& instances, size_t first, size_t count);

    struct DrawItem { MeshComponent* meshC; glm::mat4 model; };
    // Draws the items with their own materials, in their order, except that items sharing a MeshBuffer and a Material
    // go out together as ONE instanced draw (at the position of the first of them) when the material has an instanced
    // variant. pass: one of the m_pass* ids, matching the open render pass. additive: uCameraPos (and per-mesh
    // uCameraPosLocal, which rules out batching) set.
    void DrawItemsBatched(const std::vector<DrawItem>& items, const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos, int pass, bool additive);

    // Per-frame passes
    // Draws sourceTex (render resolution) over all of `target` with the copy shader.
    void CopyPass(rhi::Texture sourceTex, rhi::Texture target, bool nearest);
    void GBufferPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection);
    // View-space Z of every scale-th pixel into `target`.
    void LinearDepthPass(const glm::mat4& projection, rhi::Texture target, int scale);
    void AmbientOcclusionPass();
    void SSRPass(const glm::mat4& projection);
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
    // These two: true if they drew anything.
    bool AdditivePass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos);
    // Alpha-blended (glTF BLEND) submeshes over the shaded scene, farthest mesh first, lit like the opaque ones.
    bool TransparentPass(EntityManager::Query<MeshComponent, Transform>& meshQuery,
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos);
    // Final pass to the window in Bilinear mode. Draws to `target` at its size (render resolution for the Nearest/FSR
    // pre-scale target, output otherwise).
    void FXAAPass(rhi::Texture target);
    // EASU (render -> output resolution) then RCAS into the window. Replaces the bilinear scale in FXAAPass.
    void FSRPass(rhi::Texture inputTex);
    // NVScaler compute pass (render -> output resolution) into the upscale output target, then a copy into the window.
    void NISPass(rhi::Texture inputTex);
    // Upscale mode actually used this frame: the setting, except FSR1/NIS fall back to Bilinear when they can't apply
    // (native or higher render resolution, beyond 2x for NIS, shaders failed) and nothing but Bilinear is needed at
    // native resolution.
};

#endif // RENDER_SYSTEM_HPP