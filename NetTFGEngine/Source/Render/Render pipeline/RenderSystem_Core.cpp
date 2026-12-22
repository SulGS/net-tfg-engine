#include "RenderSystem.hpp"

void RenderSystem::Init(int screenW, int screenH, int outputW, int outputH)
{
    const auto& rs = RenderSettings::instance();
    MAX_LIGHTS = rs.getMaxLights();
    MAX_SHADOW_LIGHTS = rs.getMaxShadowLights();
    m_msaaRequested = rs.getMsaaSamples();
    m_asyncRequested = RenderSettings::instance().getAsyncComputeEnabled();
    m_msaaSamples = m_msaaRequested;
    m_hasPrevViewProjection = false;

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
    InitMeshPasses();

    {
        const uint8_t white = 255;
        m_whiteTex = PassUtils::MakeTarget(rhi::Format::R8, 1, 1, rhi::Filter::Nearest, "White", 1, AsyncTargets());
        rhi::D().UploadTexture(m_whiteTex, 0, 0, 0, 0, 1, 1, rhi::PixelFormat::R8, &white);
    }
    EnsureEffectTargets();

    InitShadowCubeArray();
    InitDirShadowMap();
    CompileGBufferShader();
    CompileShadowShader();
    CompileDirShadowShader();
    CompileFXAAShader();
    CompileLinearDepthShader();
    CompileSSRShader();
    CompileFSRShaders();
    CompileNISShader();
    CompileLightCullShader();
    CompileCopyShader();
    CompileEnvironmentShaders();
    m_velocityPass.Init();
    m_taa.Init();
    m_motionBlur.Init();
    m_sceneScaler.Init();
    m_bloom.Init();
    m_autoExposure.Init();
    m_tonemapper.Init();
    m_fog.Init();
    m_ao.Init();
    m_contactShadows.Init();
    m_ssrAccumulator.Init(TemporalAccumulator::Kind::Color);
    m_hiZ.Init();
    m_ssgi.Init();
    m_decals.Init();
    m_skinning.Init();
    m_sprites.Init();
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
    m_hasPrevViewProjection = false;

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
    EnsureEffectTargets();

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
    // The targets and pipelines of the scene are built for a sample count, which temporal anti-aliasing also decides.
    if (RenderSettings::instance().getMsaaSamples() != m_msaaRequested) needsReinit = true;
    // Which queues may use a texture is fixed when it is created.
    if (RenderSettings::instance().getAsyncComputeEnabled() != m_asyncRequested) needsReinit = true;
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

    // Parented entities (and what hangs from bones) where their parents are now. AnimationSystem already did it when it
    // runs; this covers worlds without one.
    TransformHierarchy::Update(entityManager);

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
        m_hasPrevViewProjection = false;
        entityManager.releaseMutex();
        return;
    }

    glm::mat4 view = activeCamera->getViewMatrix();
    glm::vec3 cameraPos = cameraTransform->getWorldPosition();
    BeginFrameContext(*activeCamera, view, cameraPos, deltaTime);
    const glm::mat4 projection = m_ctx.projection;   // jittered with temporal anti-aliasing

    // Skinned and morphed meshes take this frame's pose before anything draws them (probe captures included).
    Mesh::SetFrame(m_ctx.frame);
    m_gpuTimer.Mark("Skinning");
    m_skinning.Execute(entityManager);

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

    // The GBuffer only feeds SSAO/SSR/motion blur/TAA: with all of them off, skip the whole extra geometry pass.
    const bool taa = rs.getTaaEnabled();
    const bool contactShadows = rs.getContactShadowsEnabled() && m_cpuDirLight.colorEnabled.a > 0.5f && m_contactShadowLength > 0.0f;
    const bool ssgi = rs.getSSGIQuality() > 0 && m_hiZ.Available();
    const bool velocity = taa || rs.getMotionBlurEnabled() || rs.getSSAOEnabled() || rs.getSSREnabled() || ssgi;   // the last three average over time
    const ViewFrustum frustum(projection * view);
    const bool decals = rs.getDecalsEnabled()
        && m_decals.Gather(entityManager, [&](const glm::vec3& c, float r) { return frustum.SphereVisible(c, r); });
    if (!decals) m_decals.ReleaseTargets();
    m_occlusionOn = rs.getOcclusionCullingEnabled() && m_hiZ.Available();
    m_occludedCount = 0;
    if (m_occlusionOn) m_occlusion.BeginFrame(m_ctx);
    else               m_occlusion.Release();
    const bool hiZ = m_occlusionOn || ssgi || (rs.getSSREnabled() && rs.getSSRHiZ());
    const bool screenSpace = velocity || contactShadows || decals || hiZ;
    m_gpuTimer.Mark("GBuffer");
    m_gbufferDepthReady = screenSpace;
    if (screenSpace) {
        GBufferPass(meshQuery, view, projection);
        m_ctx.depth = m_gbufferDepthTex;
        m_ctx.normal = m_gbufferNormalTex;
        if (velocity) m_ctx.velocity = m_velocityPass.Execute(m_ctx, m_gbufferVelocityTex);
        // At the SSAO scale: SSAO and motion blur read it, and SSR too when its scale is the same.
        if (m_linearDepthTex) LinearDepthPass(projection, m_linearDepthTex, m_ssaoScale);
        if (m_ssrLinearDepthTex && rs.getSSREnabled())
            LinearDepthPass(projection, m_ssrLinearDepthTex, m_ssrScale);
        if (decals) {
            m_gpuTimer.Mark("Decals");
            m_decals.Execute(m_ctx, m_gbufferNormalTex, m_gbufferMaterialTex, m_gbufferAlbedoTex);
        }
        if (hiZ) {
            m_gpuTimer.Mark("HiZ");
            m_hiZ.Execute(m_ctx);
            if (m_occlusionOn) m_occlusion.Submit(m_ctx, m_hiZ.Result());
        }
        DumpStage("gbuffer_normal", StageImage::Normals, m_gbufferNormalTex, m_screenW, m_screenH);
        DumpStage("gbuffer_depth", StageImage::Depth, m_gbufferDepthTex, m_screenW, m_screenH);
    }

    // Needs only the GBuffer; ShadingPass samples its result (all 1.0 when SSAO is off).
    m_gpuTimer.Mark("SSAO");
    AmbientOcclusionPass();
    if (m_ao.Result())
        DumpStage("ssao_buffer", StageImage::Grey, m_ao.Result(), m_ssaoW, m_ssaoH);

    m_gpuTimer.Mark("ContactShadows");
    if (contactShadows) {
        m_contactShadows.Execute(m_ctx, glm::vec3(m_cpuDirLight.directionIntensity), m_contactShadowLength, 12);
        DumpStage("contact_shadows", StageImage::Grey, m_contactShadows.Result(), m_screenW, m_screenH);
    } else {
        m_contactShadows.ReleaseTargets();
    }

    m_gpuTimer.Mark("PointShadows");
    m_shadowCasterDraws = 0;
    if (rs.getPointShadowsEnabled())
        ShadowPass(entityManager, meshQuery, projection * view, cameraPos);   // point light cubemap shadows
    else
        m_shadowCount = 0;

    m_gpuTimer.Mark("DirShadows");
    if (rs.getDirShadowsEnabled())
        DirShadowPass(meshQuery, view, m_ctx.projectionNoJitter,   // cascaded shadows: fitted to a steady frustum
            activeCamera->getNearPlane(), activeCamera->getFarPlane());

    // Forward+ light lists: needs this frame's lights and, when it ran, the GBuffer depth.
    m_gpuTimer.Mark("LightCull");
    LightCullPass(view, projection);

    // SSAO has no pass of its own on the scene: the materials multiply their ambient by it while shading. To see what it
    // adds, the dump frame is shaded once more first without it.
    if (!m_stageDumpDir.empty() && rs.getSSAOEnabled()) {
        m_hideAO = true;
        ShadingPass(meshQuery, view, projection, cameraPos);
        DumpStage("shading_no_ssao", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
        m_hideAO = false;
    }

    m_gpuTimer.Mark("Shading");
    ShadingPass(meshQuery, view, projection, cameraPos);
    DumpStage(rs.getSSAOEnabled() ? "shading_ssao" : "shading", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);

    if (ssgi) {
        m_gpuTimer.Mark("SSGI");
        ScreenSpaceGIPass();
        if (m_ssgi.Result()) DumpStage("ssgi_light", StageImage::HDR, m_ssgi.Result(), (m_screenW + 1) / 2, (m_screenH + 1) / 2);
        DumpStage("ssgi", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }

    // Over the opaque scene, by its depth. What is drawn from here on has a place of its own in the fog and looks it up.
    m_gpuTimer.Mark("Fog");
    FogPass(entityManager);

    // Before the particles so their distortion pass (which copies the scene) sees the beams too.
    m_gpuTimer.Mark("Additive");
    // None of what follows writes a velocity: temporal anti-aliasing is told where the image changed (TemporalAA.hpp).
    // Not across SSR, whose reflections do belong to the surface below them.
    if (taa) m_taa.BeginReactive(m_ctx);
    const bool additiveDrew = AdditivePass(meshQuery, view, projection, cameraPos);
    if (taa) m_taa.EndReactive(m_ctx, additiveDrew);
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
    if (taa) m_taa.BeginReactive(m_ctx);
    const bool transparentDrew = TransparentPass(meshQuery, view, projection, cameraPos);

    m_gpuTimer.Mark("Sprites");
    const bool spritesDrew = SpritePass(entityManager, cameraPos);
    if (spritesDrew) DumpStage("sprites", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);

    m_gpuTimer.Mark("Particles");
    if (m_particleSystem) {
        m_particleSystem->Draw(view, projection, m_hdrColorTex, m_hdrDepthTex, m_fog.Volume(), m_fog.MaxDistance());
        DumpStage("particles", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }

    // The scene is finished; everything after this is the camera and the film.
    if (taa) {
        m_gpuTimer.Mark("TAA");
        m_taa.EndReactive(m_ctx, transparentDrew || spritesDrew || (m_particleSystem && m_particleSystem->HasVisible()));
        m_taa.Execute(m_ctx, rs.getTaaSharpness());
        DumpStage("taa", StageImage::HDR, m_hdrColorTex, m_screenW, m_screenH);
    }

    HandOverScene();

    // On the finished HDR scene (particles and beams included) and before bloom, so bright streaks bloom too.
    m_gpuTimer.Mark("MotionBlur");
    if (rs.getMotionBlurEnabled()) {
        m_motionBlur.Execute(m_ctx, m_linearDepthTex, m_ssaoScale, rs.getMotionBlurStrength(), rs.getMotionBlurSamples());
        DumpStage("motion_blur", StageImage::HDR, m_ctx.color, m_postSize.x, m_postSize.y);
    }
    m_prevViewProjection = m_ctx.viewProjectionNoJitter;
    m_hasPrevViewProjection = true;

    // Bloom doesn't touch the scene (the tonemap shader adds it): dumped as the blurred bloom alone (half res), then
    // the scene with it added the way the tonemap does.
    m_gpuTimer.Mark("Bloom");
    if (rs.getBloomEnabled()) {
        BloomPass::Settings bloom;
        bloom.threshold = rs.getBloomThreshold();
        bloom.levels = rs.getBloomPasses();
        m_bloom.Execute(m_ctx, bloom);
        DumpStage("bloom_blur", StageImage::HDR, m_bloom.Result(), std::max(1, m_postSize.x / 2), std::max(1, m_postSize.y / 2));
        DumpStage("bloom", StageImage::HDRBloom, m_ctx.color, m_postSize.x, m_postSize.y);
    }

    m_gpuTimer.Mark("Tonemap+AA+Scale");
    PostProcessComponent post;
    {
        auto postQuery = entityManager.CreateQuery<PostProcessComponent>();
        for (auto [entity, p] : postQuery) { post = *p; break; }
    }
    rhi::Texture exposure;
    if (post.autoExposure) {
        AutoExposure::Settings s;
        s.minEV = post.autoExposureMinEV;
        s.maxEV = post.autoExposureMaxEV;
        s.speedBrighten = post.autoExposureBrightenSpeed;
        s.speedDarken = post.autoExposureDarkenSpeed;
        exposure = m_autoExposure.Execute(m_ctx, s);
    } else {
        m_autoExposure.ReleaseTargets();
    }
    PassUtils::EnsureTarget(m_ldrTex, rhi::Format::RGBA8, m_postSize.x, m_postSize.y, rhi::Filter::Linear, "LDR");
    m_tonemapper.Execute(m_ctx, post, m_bloom.Result(), rs.getBloomStrength(), exposure, m_ldrTex);
    DumpStage("tonemap", StageImage::LDR, m_ldrTex, m_postSize.x, m_postSize.y);

    // Bilinear: FXAA straight to the window, scaling as it samples. Nearest/FSR/NIS: FXAA (if on) before scaling,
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
            DumpStage("fxaa", StageImage::LDR, m_preScaleTex, m_postSize.x, m_postSize.y);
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

void RenderSystem::HandOverScene()
{
    // Only upwards: shrinking (rendering above the window's resolution) belongs at the very end, on the finished image.
    const glm::ivec2 out = m_ctx.outputSize;
    if (RenderSettings::instance().getPostAtOutputResolution() && out != m_ctx.size && out.x >= m_ctx.size.x && out.y >= m_ctx.size.y) {
        m_gpuTimer.Mark("SceneScale");
        m_ctx.color = m_sceneScaler.Execute(m_ctx, out);
        DumpStage("scene_scaled", StageImage::HDR, m_ctx.color, out.x, out.y);
    } else {
        m_sceneScaler.ReleaseTargets();
    }
    m_postSize = PassUtils::SizeOf(m_ctx.color);
}

void RenderSystem::BeginFrameContext(Camera& camera, const glm::mat4& view, const glm::vec3& cameraPos, float deltaTime)
{
    FrameContext c;
    c.frame = ++m_frame;
    c.deltaTime = deltaTime;
    c.size = glm::ivec2(m_screenW, m_screenH);
    c.outputSize = glm::ivec2(m_outputW, m_outputH);
    c.asyncCompute = AsyncTargets();
    c.view = view;
    c.projectionNoJitter = camera.getProjectionMatrix();
    if (RenderSettings::instance().getTaaEnabled()) {
        c.jitter = TemporalAA::JitterFor(m_frame);
        // Applied after the projection, as an offset in clip space times w: right for any kind of projection.
        c.projection = glm::translate(glm::mat4(1.0f), glm::vec3(2.0f * c.jitter / glm::vec2(c.size), 0.0f)) * c.projectionNoJitter;
    } else {
        c.projection = c.projectionNoJitter;
    }
    c.viewProjectionNoJitter = c.projectionNoJitter * view;
    c.prevViewProjectionNoJitter = m_prevViewProjection;
    c.cameraPos = cameraPos;
    c.nearPlane = camera.getNearPlane();
    c.farPlane = camera.getFarPlane();
    const bool cut = camera.consumeCut();
    c.historyValid = m_hasPrevViewProjection && !cut;
    c.quad = m_quadVBO;
    c.white = m_whiteTex;
    c.color = m_hdrColorTex;
    m_ctx = c;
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
    m_velocityPass.Release();
    m_taa.Release();
    m_motionBlur.Release();
    m_sceneScaler.Release();
    m_bloom.Release();
    m_autoExposure.Release();
    m_tonemapper.Release();
    m_fog.Release();
    m_ao.Release();
    m_contactShadows.Release();
    m_ssrAccumulator.Release();
    m_hiZ.Release();
    m_occlusion.Release();
    m_ssgi.Release();
    m_decals.Release();
    m_skinning.Release();
    m_sprites.Release();
    m_ctx = {};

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
    pipe(m_ssrPipe);
    for (rhi::Pipeline& p : m_ssrHiZPipe) pipe(p);
    pipe(m_ssrCopyPipe);
    pipe(m_ssrCompositePipe);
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
    // LDR, AO fallback
    tex(m_ldrTex);
    tex(m_whiteTex);
    // Quad
    buf(m_quadVBO);
}

void RenderSystem::EnsureEffectTargets()
{
    const auto& rs = RenderSettings::instance();

    if (!rs.getTaaEnabled()) m_taa.ReleaseTargets();
    if (!rs.getSSAOEnabled()) m_ao.ReleaseTargets();
    if (!rs.getSSREnabled()) m_ssrAccumulator.ReleaseTargets();
    if (!rs.getTaaEnabled() && !rs.getMotionBlurEnabled() && !rs.getSSAOEnabled() && !rs.getSSREnabled() && rs.getSSGIQuality() == 0)
        m_velocityPass.ReleaseTargets();
    if (rs.getSSGIQuality() == 0) m_ssgi.ReleaseTargets();
    if (!rs.getOcclusionCullingEnabled() && rs.getSSGIQuality() == 0 && !(rs.getSSREnabled() && rs.getSSRHiZ())) m_hiZ.ReleaseTargets();

    if (!rs.getBloomEnabled()) m_bloom.ReleaseTargets();
    if (!rs.getMotionBlurEnabled()) m_motionBlur.ReleaseTargets();

    // One set for the three: SSAO and SSR share the linear depth, and the motion blur gather reads it too.
    const bool screenSpace = rs.getSSAOEnabled() || rs.getSSREnabled() || rs.getMotionBlurEnabled();
    if (screenSpace && !m_linearDepthTex)      InitScreenSpace();
    else if (!screenSpace && m_linearDepthTex) DeleteScreenSpace();
}