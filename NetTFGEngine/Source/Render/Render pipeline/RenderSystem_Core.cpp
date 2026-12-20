#include "RenderSystem.hpp"

void RenderSystem::Init(int screenW, int screenH, int outputW, int outputH)
{
    const auto& rs = RenderSettings::instance();
    MAX_LIGHTS = rs.getMaxLights();
    MAX_SHADOW_LIGHTS = rs.getMaxShadowLights();
    m_msaaSamples = rs.getMsaaSamples();

    const int maxSamples = std::max(1, rhi::D().Info().maxSamples);
    if (m_msaaSamples > maxSamples) {
        Debug::Warning("RenderSystem") << "MSAA x" << m_msaaSamples
            << " not supported; clamping to x" << maxSamples << "\n";
        m_msaaSamples = maxSamples;
    }

    m_screenW = screenW;
    m_screenH = screenH;
    m_outputW = outputW;
    m_outputH = outputH;

    InitMSAATargets();
    InitHDRTargets();
    InitGBufferTargets();
    InitLDRTarget();
    InitMeshPasses();

    {
        const uint8_t white = 255;
        m_whiteTex = rhi::CreateTexture2D(rhi::Format::R8, 1, 1, 1, rhi::SamplerDesc::NearestClamp(),
            rhi::PixelFormat::R8, &white, "White");
    }
    EnsureEffectTargets();

    InitShadowCubeArray();
    InitDirShadowMap();
    CompileGBufferShader();
    CompileShadowShader();
    CompileDirShadowShader();
    CompileTonemapShader();
    CompileBloomShaders();
    CompileFXAAShader();
    CompileSSAOShaders();
    CompileSSRShader();
    CompileMotionBlurShaders();
    CompileFSRShaders();
    CompileNISShader();
    CompileLightCullShader();
    CompileCopyShader();
    CompileEnvironmentShaders();
    InitScreenQuad();
    InitEnvironment();   // renders the BRDF LUT: needs the quad and the env shaders
}

void RenderSystem::Resize(int screenW, int screenH, int outputW, int outputH)
{
    // A minimized window has no size to render at.
    if (screenW <= 0 || screenH <= 0 || outputW <= 0 || outputH <= 0) return;

    m_outputW = outputW;
    m_outputH = outputH;

    // Same render resolution (e.g. only the window changed with a fixed render height... or nothing did):
    // the targets are still valid, FXAAPass just scales to the new output (FSRPass recreates its own output target).
    if (screenW == m_screenW && screenH == m_screenH) return;

    m_screenW = screenW;
    m_screenH = screenH;

    rhi::Release(m_msaaColorTex);
    rhi::Release(m_msaaDepthTex);
    InitMSAATargets();

    rhi::Release(m_hdrColorTex);
    rhi::Release(m_hdrDepthTex);
    InitHDRTargets();

    rhi::Release(m_gbufferNormalTex);
    rhi::Release(m_gbufferMaterialTex);
    rhi::Release(m_gbufferAlbedoTex);
    rhi::Release(m_gbufferVelocityTex);
    rhi::Release(m_gbufferDepthTex);
    InitGBufferTargets();

    // Recreated at the new size, if their effects are on.
    DeleteScreenSpace();
    DeleteBloom();
    EnsureEffectTargets();

    rhi::Release(m_ldrTex);
    InitLDRTarget();

    // Dir shadow map resolution does not depend on screen size � no resize needed.
}

void RenderSystem::ReInitShadows()
{
    // Point light shadows
    rhi::Release(m_shadowCubeArray);
    rhi::Release(m_shadowCmpSampler);
    InitShadowCubeArray();

    // Directional light shadow (same resolution setting)
    rhi::Release(m_dirShadowTex);
    rhi::Release(m_dirShadowCmpSampler);
    InitDirShadowMap();
}

void RenderSystem::Update(EntityManager& entityManager,
    std::vector<EventEntry>& events,
    bool /*isServer*/,
    float deltaTime)
{
	if (needsReinit) {
        // Free the current set first: Init() generates every object anew (shadow maps included, at the new settings).
        ReleaseGPUResources();
        Init(m_screenW, m_screenH, m_outputW, m_outputH);
        needsReinit = false;
	}
    EnsureEffectTargets();

    m_gpuTimer.BeginFrame();
    m_gpuTimer.Mark("Setup");



    if (!m_hdrColorTex) {
        Debug::Error("RenderSystem") << "Call Init() before first Update()\n";
        return;
    }

    Camera* activeCamera = nullptr;
    Transform* cameraTransform = nullptr;

    entityManager.acquireMutex();

    auto cameraQuery = entityManager.CreateQuery<Camera, Transform>();
    for (auto [entity, camera, transform] : cameraQuery) {
        activeCamera = camera;
        cameraTransform = transform;
        break;
    }

    if (!activeCamera || !cameraTransform) {
        Debug::Warning("RenderSystem") << "No camera found\n";
        // Nothing else writes the window this frame: clear it so the UI isn't drawn over the previous one.
        rhi::RenderPassDesc clear;
        clear.name = "No camera";
        clear.colors = { { rhi::D().BackBuffer(), rhi::LoadOp::Clear, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f) } };
        rhi::D().BeginRenderPass(clear);
        rhi::D().EndRenderPass();
        m_gpuTimer.AbortFrame();
        entityManager.releaseMutex();
        return;
    }

    glm::mat4 view = activeCamera->getViewMatrix();
    glm::mat4 projection = activeCamera->getProjectionMatrix();
    glm::vec3 cameraPos = cameraTransform->getPosition();

    auto meshQuery = entityManager.CreateQuery<MeshComponent, Transform>();
    // Last frame's transient data is gone.
    m_lightSlice = m_shadowSlice = m_dirLightSlice = m_envProbeSlice = m_captureLightSlice = {};

    const auto& rs = RenderSettings::instance();

    // Debug dump (F12): the frame after every pass below as stage_NN_*.png, then every target (DumpBuffers) at the end.
    m_stageDumpDir.clear();
    m_stageDumpIndex = 0;
    if (m_debugDumpRequested.exchange(false))
        m_stageDumpDir = MakeDumpDir();

    // SSAO/SSR resolution changed in the settings: rebuild their targets (cheap, only screen-space ones).
    // Only when they exist (EnsureEffectTargets builds them at the current scales when an effect is switched on).
    if (m_linearDepthTex && (rs.getSSAOResolutionScale() != m_ssaoScale || rs.getSSRResolutionScale() != m_ssrScale)) {
        DeleteScreenSpace();
        InitScreenSpace();
    }

    // Lights first: the environment pass needs the directional light (sun halo in the sky, shadows in the captures).
    // CollectLightsPass now handles both point lights and the directional light.
    CollectLightsPass(entityManager, cameraPos);

    m_gpuTimer.Mark("Environment");
    // Sky / reflection probe maps, before anything that reads them (the GBuffer flags the env reflection for SSR).
    // Only does work when they changed or captures are pending.
    EnvironmentPass(entityManager, meshQuery);

    // The GBuffer only feeds SSAO/SSR/motion blur: with all of them off, skip the whole extra geometry pass.
    const bool screenSpace = rs.getSSAOEnabled() || rs.getSSREnabled() || rs.getMotionBlurEnabled();
    m_gpuTimer.Mark("GBuffer");
    m_gbufferDepthReady = screenSpace;
    if (screenSpace) {
        GBufferPass(meshQuery, view, projection);
        // At the SSAO scale: SSAO and motion blur read it, and SSR too when its scale is the same.
        LinearDepthPass(projection, m_linearDepthTex, m_ssaoScale);
        if (m_ssrLinearDepthTex && rs.getSSREnabled())
            LinearDepthPass(projection, m_ssrLinearDepthTex, m_ssrScale);
        DumpStage("gbuffer_normal", StageImage::Normals, m_gbufferNormalTex, m_screenW, m_screenH);
        DumpStage("gbuffer_depth", StageImage::Depth, m_gbufferDepthTex, m_screenW, m_screenH);
    }

    // Needs only the GBuffer; ShadingPass samples its result (all 1.0 when SSAO is off).
    m_gpuTimer.Mark("SSAO");
    SSAOPass(projection);
    if (rs.getSSAOEnabled())
        DumpStage("ssao_buffer", StageImage::Grey, m_ssaoBlurTex, m_ssaoW, m_ssaoH);

    m_gpuTimer.Mark("PointShadows");
    m_shadowCasterDraws = 0;
    if (rs.getPointShadowsEnabled())
        ShadowPass(entityManager, meshQuery, projection * view, cameraPos);   // point light cubemap shadows
    else
        m_shadowCount = 0;

    m_gpuTimer.Mark("DirShadows");
    if (rs.getDirShadowsEnabled())
        DirShadowPass(meshQuery, view, projection,          // directional light cascaded shadows
            activeCamera->getNearPlane(), activeCamera->getFarPlane());

    // Forward+ light lists: needs this frame's lights and, when it ran, the GBuffer depth.
    m_gpuTimer.Mark("LightCull");
    LightCullPass(view, projection);

    // SSAO has no pass of its own on the scene: the materials multiply their ambient by it while shading. To see what it
    // adds, the dump frame is shaded once more first with the AO at 1.0 (as if it were off), then SSAO is recomputed.
    if (!m_stageDumpDir.empty() && rs.getSSAOEnabled()) {
        ClearSSAO();
        ShadingPass(meshQuery, view, projection, cameraPos);
        DumpStage("shading_no_ssao", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
        SSAOPass(projection);
    }

    m_gpuTimer.Mark("Shading");
    ShadingPass(meshQuery, view, projection, cameraPos);
    DumpStage(rs.getSSAOEnabled() ? "shading_ssao" : "shading", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);

    // Before the particles so their distortion pass (which copies the scene) sees the beams too.
    m_gpuTimer.Mark("Additive");
    AdditivePass(meshQuery, view, projection, cameraPos);
    DumpStage("additive", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);

    // After the beams so they show up in reflections; before the particles, which aren't in the GBuffer and would
    // otherwise be reflected as if they were the opaque surface behind them.
    m_gpuTimer.Mark("SSR");
    if (rs.getSSREnabled()) {
        SSRPass(projection);
        DumpStage("ssr", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }

    // Alpha-blended surfaces: not in the GBuffer either, so after SSR for the same reason as the particles.
    m_gpuTimer.Mark("Transparent");
    TransparentPass(meshQuery, view, projection, cameraPos);

    m_gpuTimer.Mark("Particles");
    if (m_particleSystem) {
        m_particleSystem->Draw(view, projection, m_hdrColorTex, m_hdrDepthTex);
        DumpStage("particles", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }

    // On the finished HDR scene (particles and beams included) and before bloom, so bright streaks bloom too.
    const glm::mat4 viewProjection = projection * view;
    m_gpuTimer.Mark("MotionBlur");
    if (rs.getMotionBlurEnabled()) {
        MotionBlurPass(viewProjection, deltaTime);
        DumpStage("motion_blur", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }
    m_prevViewProjection = viewProjection;
    m_hasPrevViewProjection = true;

    // Bloom doesn't touch the scene (the tonemap shader adds it): dumped as the blurred bloom alone (half res), then
    // the scene with it added the way the tonemap does.
    m_gpuTimer.Mark("Bloom");
    if (rs.getBloomEnabled()) {
        BloomPass();
        DumpStage("bloom_blur", StageImage::HDR, m_bloomPingTex, std::max(1, m_screenW / 2), std::max(1, m_screenH / 2));
        DumpStage("bloom", StageImage::HDRBloom, m_hdrColorTex, m_screenW, m_screenH);
    }

    m_gpuTimer.Mark("Tonemap+AA+Scale");
    TonemapPass();
    DumpStage("tonemap", StageImage::LDR, m_ldrTex, m_screenW, m_screenH);

    // Bilinear: FXAA straight to the window, scaling as it samples. Nearest/FSR/NIS: FXAA (if on) at render resolution
    // into the pre-scale target first, so the scaler works on the already anti-aliased image.
    const UpscaleMode upscale = ActiveUpscaleMode();
    if (upscale == UpscaleMode::Bilinear) {
        if (m_preScaleTex || m_upscaleOutTex) DeleteScaleTargets();   // just switched to Bilinear or native: free them
        FXAAPass(rhi::D().BackBuffer());
        DumpStage(rs.getFXAAEnabled() ? "fxaa_scale_window" : "scale_window", StageImage::Window);
    } else {
        EnsureScaleTargets(upscale != UpscaleMode::Nearest);

        rhi::Texture scaleTex = m_ldrTex;
        if (rs.getFXAAEnabled()) {
            FXAAPass(m_preScaleTex);
            scaleTex = m_preScaleTex;
            DumpStage("fxaa", StageImage::LDR, m_preScaleTex, m_screenW, m_screenH);
        }

        switch (upscale) {
        case UpscaleMode::FSR1: FSRPass(scaleTex); break;
        case UpscaleMode::NIS:  NISPass(scaleTex); break;
        default:                CopyPass(scaleTex, rhi::D().BackBuffer(), true); break;
        }
        DumpStage(upscale == UpscaleMode::FSR1 ? "fsr_window" : upscale == UpscaleMode::NIS ? "nis_window" : "nearest_window",
            StageImage::Window);
    }

    if (!m_stageDumpDir.empty()) {
        DumpBuffers(m_stageDumpDir);
        m_stageDumpDir.clear();
    }

    m_gpuTimer.EndFrame(m_shadowCount, m_shadowCasterDraws);

    // F11: the finished frame alone, before the UI is drawn over it.
    if (m_finalDumpRequested.exchange(false))
        DumpFinalFrame();

    entityManager.releaseMutex();
}

RenderSystem::~RenderSystem()
{
    ReleaseGPUResources();
}

void RenderSystem::ReleaseGPUResources()
{
    // Every handle goes back to null: Init() regenerates them, and a stale handle deleted again later would destroy
    // whatever object the device has handed that id to since (another world's, typically).
    auto tex  = [](rhi::Texture& n)     { rhi::Release(n); };
    auto buf  = [](rhi::Buffer& n)      { rhi::Release(n); };
    auto smp  = [](rhi::Sampler& n)     { rhi::Release(n); };
    auto pipe = [](rhi::Pipeline& n)    { rhi::Release(n); };

    m_gpuTimer.Release();

    // Point / directional light shadows
    buf(m_lightGridSSBO);
    m_lightGridTilesX = m_lightGridTilesY = 0;
    pipe(m_lightCullPipe);
    tex(m_shadowCubeArray);
    smp(m_shadowCmpSampler);
    pipe(m_shadowPipe);
    rhi::Release(m_shadowProgram);
    tex(m_dirShadowTex);
    smp(m_dirShadowCmpSampler);
    pipe(m_dirShadowPipe);
    pipe(m_dirShadowPipeInstanced);
    pipe(m_dirShadowPipeMasked);
    // GBuffer
    tex(m_gbufferNormalTex);
    tex(m_gbufferMaterialTex);
    tex(m_gbufferAlbedoTex);
    tex(m_gbufferVelocityTex);
    tex(m_gbufferDepthTex);
    pipe(m_gbufferPipe);
    pipe(m_gbufferPipeInstanced);
    pipe(m_gbufferPipeMasked);
    // SSAO / SSR / motion blur
    DeleteScreenSpace();
    pipe(m_linearDepthPipe);
    pipe(m_ssaoPipe);
    pipe(m_ssaoBlurPipe);
    pipe(m_ssrPipe);
    pipe(m_ssrCopyPipe);
    pipe(m_ssrCompositePipe);
    pipe(m_mbVelocityPipe);
    pipe(m_mbTileMaxPipe);
    pipe(m_mbNeighborMaxPipe);
    pipe(m_mbGatherPipe);
    // FSR / NIS
    DeleteScaleTargets();
    pipe(m_fsrEasuPipe);
    pipe(m_fsrRcasPipe);
    DeleteNIS();
    // MSAA
    tex(m_msaaColorTex);
    tex(m_msaaDepthTex);
    // HDR
    tex(m_hdrColorTex);
    tex(m_hdrDepthTex);
    // Post-process shaders
    pipe(m_tonemapPipe);
    pipe(m_bloomThreshPipe);
    pipe(m_bloomKawasePipe);
    pipe(m_fxaaPipe);
    pipe(m_copyPipe);
    // Environment lighting
    DeleteEnvironmentMaps();
    DeleteSkyCubemap();
    tex(m_envBrdfLUT);
    pipe(m_envSkyPipe);
    pipe(m_envSkyBackPipe);
    pipe(m_skyBackgroundPipe);
    pipe(m_envPrefilterPipe);
    pipe(m_envBrdfPipe);
    pipe(m_envEquirectPipe);
    // Bloom, LDR, AO fallback
    DeleteBloom();
    tex(m_ldrTex);
    tex(m_whiteTex);
    // Quad
    buf(m_quadVBO);
}

void RenderSystem::DeleteBloom()
{
    rhi::Release(m_bloomThreshTex);
    rhi::Release(m_bloomPingTex);
    rhi::Release(m_bloomPongTex);
}

void RenderSystem::EnsureEffectTargets()
{
    const auto& rs = RenderSettings::instance();

    const bool bloom = rs.getBloomEnabled();
    if (bloom && !m_bloomThreshTex)      InitBloom();
    else if (!bloom && m_bloomThreshTex) DeleteBloom();

    // One set for the three: SSAO and SSR share the linear depth, and the motion blur gather reads it too.
    const bool screenSpace = rs.getSSAOEnabled() || rs.getSSREnabled() || rs.getMotionBlurEnabled();
    if (screenSpace && !m_linearDepthTex)      InitScreenSpace();
    else if (!screenSpace && m_linearDepthTex) DeleteScreenSpace();
}