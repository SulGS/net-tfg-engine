#pragma once

#include <glm/glm.hpp>
#include <fstream>
#include <string>
#include <algorithm>
#include <cctype>
#include <vector>
#include <utility>
#include <cstdio>
#include <sstream>

#include "Utils/UserDataPath.hpp"
#include "Utils/Debug/Debug.hpp"

enum class QualityPreset
{
    VeryLow,
    Low,
    Medium,
    High,
    Ultra
};

// How the final pass scales the render resolution image to the window when they differ.
// Nearest: nearest-neighbour (blocky, pixel-exact), up or down.
// Bilinear: plain bilinear sample (also what FSR1 falls back to when downscaling).
// FSR1: AMD FidelityFX Super Resolution 1 (EASU upscale + RCAS sharpen), only when the render resolution is lower.
// NIS: NVIDIA Image Scaling (NVScaler, directional scale + adaptive sharpen in one compute pass), only when the render
// resolution is lower and at most 2x smaller per axis (the SDK's limit); needs compute shaders (GL 4.3).
// Explicit values: they are what render_settings.cfg stores ("upscaleMode"), so new modes go at the end.
enum class UpscaleMode
{
    Bilinear = 0,
    FSR1     = 1,
    Nearest  = 2,
    NIS      = 3,
};

// How edges are smoothed; one technique at a time.
// FXAA: a filter on the finished image. The cheapest; softens a little and does nothing for what flickers in motion.
// TAA: averages frames drawn with sub-pixel offsets (Passes/TemporalAA.hpp). Also calms highlights and noise inside
// surfaces; needs the GBuffer, which the two lowest presets don't draw for anything else.
// MSAA: several samples per pixel on the edges of the geometry only. The sharpest in motion, and the most expensive.
// Explicit values: they are what render_settings.cfg stores ("antiAliasing"), so new ones go at the end.
enum class AntiAliasing
{
    None   = 0,
    FXAA   = 1,
    TAA    = 2,
    MSAA2x = 3,
    MSAA4x = 4,
    MSAA8x = 5,
};

// Windowed: normal decorated window. Borderless: undecorated window sized to
// cover the monitor (a.k.a. "borderless fullscreen"), keeps alt-tab fast.
// Fullscreen: exclusive fullscreen via glfwSetWindowMonitor.
enum class WindowMode
{
    Windowed,
    Borderless,
    Fullscreen
};

// Global singleton. [Init-time] settings must be set before RenderSystem::Init() (or re-Init() to apply); [Runtime] settings can change anytime.
class RenderSettings
{
public:
    static RenderSettings& instance()
    {
        static RenderSettings inst;
        return inst;
    }

    RenderSettings(const RenderSettings&) = delete;
    RenderSettings& operator=(const RenderSettings&) = delete;
    RenderSettings(RenderSettings&&) = delete;
    RenderSettings& operator=(RenderSettings&&) = delete;

    // QUALITY PRESET
    void          setPreset(QualityPreset preset) { m_preset = preset; applyPreset(); }
    QualityPreset getPreset()               const { return m_preset; }

    int  texBaseMip()     const { return m_baseMip; }
    bool texCompression() const { return m_useCompression; }

    // RUNTIME — RENDER LOOP: caps ClientWindow's render thread rate (see renderLoop()). Not part of applyPreset():
    // a quality tier shouldn't dictate frame rate, and resetToPreset() must not change it.
    // 0 = no limit (the loop never waits; VSync, if on, still caps it at the refresh rate).
    void setTargetFPS(int v) { m_targetFPS = (v <= 0) ? 0 : std::clamp(v, 1, 360); }
    int  getTargetFPS() const { return m_targetFPS; }
    bool isFPSUnlimited() const { return m_targetFPS <= 0; }

    // RUNTIME — WINDOW: just persisted state here; ClientWindow/AppWindow
    // (which own the GLFW window) apply it. Deliberately not part of
    // applyPreset(), same reasoning as targetFPS above.
    void       setWindowMode(WindowMode v) { m_windowMode = v; }
    WindowMode getWindowMode() const { return m_windowMode; }

    // RUNTIME — WINDOW: window resolution, only used in Windowed mode (Borderless/Fullscreen are always the
    // monitor's native size). AppWindow::setWindowedSize() applies it and clamps it to the monitor.
    void setWindowResolution(int w, int h) { m_windowWidth = std::max(320, w); m_windowHeight = std::max(240, h); }
    int  getWindowWidth()  const { return m_windowWidth; }
    int  getWindowHeight() const { return m_windowHeight; }

    // RUNTIME — RENDER RESOLUTION: height of the internal render targets; the width follows the window's aspect
    // ratio so pixels stay square, and the final pass scales the image to the window. 0 = native (same as the
    // window). Applied next frame by IECSGameRenderer (RenderSystem::Resize), no reinit needed.
    void setRenderHeight(int v) { m_renderHeight = (v <= 0) ? 0 : std::clamp(v, 144, 4320); }
    int  getRenderHeight() const { return m_renderHeight; }

    // Internal render size for an output (window framebuffer) of outW x outH.
    void computeRenderSize(int outW, int outH, int& renderW, int& renderH) const
    {
        if (m_renderHeight <= 0 || outW <= 0 || outH <= 0) { renderW = outW; renderH = outH; return; }
        renderH = m_renderHeight;
        renderW = std::max(1, static_cast<int>(static_cast<long long>(outW) * renderH / outH));
    }

    // RUNTIME — UPSCALING: filter that scales a lower render resolution up to the window (see UpscaleMode). Not part
    // of applyPreset(), like the render resolution it goes with. Sharpness, per upscaler: 0 = none .. 1 = maximum.
    void        setUpscaleMode(UpscaleMode v) { m_upscaleMode = v; }
    UpscaleMode getUpscaleMode() const { return m_upscaleMode; }

    void  setFSRSharpness(float v) { m_fsrSharpness = std::clamp(v, 0.0f, 1.0f); }
    float getFSRSharpness() const { return m_fsrSharpness; }

    void  setNISSharpness(float v) { m_nisSharpness = std::clamp(v, 0.0f, 1.0f); }
    float getNISSharpness() const { return m_nisSharpness; }

    // RUNTIME — POST-PROCESS RESOLUTION: with a render resolution below the window's, scale the finished HDR scene first and
    // run motion blur, bloom and tone mapping at the window's (RenderSystem::HandOverScene), instead of scaling the final
    // image with the upscaler above, which then has nothing left to do. Sharper effects, at their full cost. Off: for
    // trying things, and what a temporal upscaler needs.
    void setPostAtOutputResolution(bool v) { m_postAtOutputResolution = v; }
    bool getPostAtOutputResolution() const { return m_postAtOutputResolution; }

    // RUNTIME — WINDOW: same as above; AppWindow applies it via
    // setVSync(). Off by default so the targetFPS pacer above is the only
    // frame cap unless the player opts back into vsync.
    void setVsyncEnabled(bool v) { m_vsyncEnabled = v; }
    bool getVsyncEnabled() const { return m_vsyncEnabled; }

    // RESTART — GRAPHICS API: which RHI backend the next launch uses (0 = Vulkan, 1 = OpenGL). Vulkan by default; if
    // it can't start, the engine falls back to OpenGL for that session without changing this setting. --renderer on
    // the command line overrides it for one launch. Not part of applyPreset().
    static constexpr int kRendererVulkan = 0;
    static constexpr int kRendererOpenGL = 1;
    void setRenderBackend(int v) { m_renderBackend = (v == kRendererOpenGL) ? kRendererOpenGL : kRendererVulkan; }
    int  getRenderBackend() const { return m_renderBackend; }

    // RUNTIME — DEBUG: shows an FPS/network-latency overlay. Not part of
    // applyPreset(): purely a developer/player toggle, unrelated to quality.
    void setDebugModeEnabled(bool v) { m_debugModeEnabled = v; }
    bool getDebugModeEnabled() const { return m_debugModeEnabled; }

    // INIT-TIME SETTINGS
    void setMaxLights(int v) { m_maxLights = v; }
    int  getMaxLights()      const { return m_maxLights; }

    void setMaxShadowLights(int v) { m_maxShadowLights = v; }
    int  getMaxShadowLights()const { return m_maxShadowLights; }

    void  setAnisotropy(float v) { m_anisotropy = v; }
    float getAnisotropy()    const { return m_anisotropy; }

    // RUNTIME — POINT LIGHT SHADOWS

    // Point light cubemap shadow resolution (width == height); call RenderSystem::ReInitShadows() after changing.
    void setShadowResolution(int v) { m_shadowRes = v; }
    int  getShadowResolution()const { return m_shadowRes; }

    void setPointShadowsEnabled(bool v) { m_shadowsEnabled = v; }
    bool getPointShadowsEnabled()  const { return m_shadowsEnabled; }

    void  setShadowNearPlane(float v) { m_shadowNearPlane = v; }
    float getShadowNearPlane()  const { return m_shadowNearPlane; }

    void  setShadowBiasFactor(float v) { m_shadowBiasFactor = v; }
    float getShadowBiasFactor()  const { return m_shadowBiasFactor; }

    void  setShadowBiasUnits(float v) { m_shadowBiasUnits = v; }
    float getShadowBiasUnits()   const { return m_shadowBiasUnits; }

    // RUNTIME — DIRECTIONAL LIGHT SHADOW: independent of point light shadows (getDirShadowsEnabled is a separate master toggle); resolution and cascade count need ReInitShadows() after changing.

    void setDirShadowsEnabled(bool v) { m_dirShadowsEnabled = v; }
    bool getDirShadowsEnabled() const { return m_dirShadowsEnabled; }

    // Directional shadow map resolution (independent of point light res).
    // Call RenderSystem::ReInitShadows() after changing.
    void setDirShadowResolution(int v) { m_dirShadowRes = v; }
    int  getDirShadowResolution() const { return m_dirShadowRes; }

    // Cascaded shadow maps: the camera view from its near plane out to the shadow distance (world units, capped by the
    // camera's far plane) is split into slices, each with its own map of getDirShadowResolution()^2. Both come from a
    // single detail level (0 = very low .. 4 = ultra, same tiers as the presets) so the menu offers one choice; needs
    // ReInitShadows() after changing (the cascade count sizes the texture array).
    static constexpr int kMaxDirShadowCascades = 4;
    static constexpr int kDirShadowDetailLevels = 5;

    void setDirShadowDetail(int v) { m_dirShadowDetail = std::clamp(v, 0, kDirShadowDetailLevels - 1); }
    int  getDirShadowDetail() const { return m_dirShadowDetail; }

    int getDirShadowCascades() const
    {
        static constexpr int kCascades[kDirShadowDetailLevels] = { 1, 2, 3, 4, 4 };
        return kCascades[m_dirShadowDetail];
    }
    float getDirShadowDistance() const
    {
        static constexpr float kDistance[kDirShadowDetailLevels] = { 40.0f, 80.0f, 120.0f, 160.0f, 200.0f };
        return kDistance[m_dirShadowDetail];
    }

    // RUNTIME — SHADOW FILTER: taps per pixel of the PCSS filters (point and directional), 0 = very low .. 4 = ultra
    // like the presets. Uniforms, so changing it needs nothing else. The blocker search is the same for both.
    static constexpr int kShadowFilterLevels = 5;
    void setShadowFilterQuality(int v) { m_shadowFilterQuality = std::clamp(v, 0, kShadowFilterLevels - 1); }
    int  getShadowFilterQuality() const { return m_shadowFilterQuality; }
    int getShadowBlockerSamples() const { static constexpr int k[] = { 8, 8, 8, 12, 16 };  return k[m_shadowFilterQuality]; }
    int getPointShadowPCFSamples() const { static constexpr int k[] = { 8, 12, 16, 24, 32 }; return k[m_shadowFilterQuality]; }
    int getDirShadowPCFSamples() const { static constexpr int k[] = { 8, 12, 16, 20, 24 };   return k[m_shadowFilterQuality]; }

    // RUNTIME — HDR / TONEMAPPING
    void  setExposure(float v) { m_exposure = v; }
    float getExposure()         const { return m_exposure; }

    void setFilmicEnabled(bool v) { m_filmicEnabled = v; }
    bool getFilmicEnabled()     const { return m_filmicEnabled; }

    void  setFilmicShoulder(float v) { m_filmicShoulder = v; }
    float getFilmicShoulder()        const { return m_filmicShoulder; }

    void  setFilmicLinearStrength(float v) { m_filmicLinearStrength = v; }
    float getFilmicLinearStrength()  const { return m_filmicLinearStrength; }

    void  setFilmicLinearAngle(float v) { m_filmicLinearAngle = v; }
    float getFilmicLinearAngle()     const { return m_filmicLinearAngle; }

    void  setFilmicToeStrength(float v) { m_filmicToeStrength = v; }
    float getFilmicToeStrength()     const { return m_filmicToeStrength; }

    void  setFilmicToeNumerator(float v) { m_filmicToeNumerator = v; }
    float getFilmicToeNumerator()    const { return m_filmicToeNumerator; }

    void  setFilmicToeDenominator(float v) { m_filmicToeDenominator = v; }
    float getFilmicToeDenominator()  const { return m_filmicToeDenominator; }

    void  setFilmicLinearWhite(float v) { m_filmicLinearWhite = v; }
    float getFilmicLinearWhite()     const { return m_filmicLinearWhite; }

    void  setGamma(float v) { m_gamma = v; }
    float getGamma()  const { return m_gamma; }

    // RUNTIME — BLOOM
    void setBloomEnabled(bool v) { m_bloomEnabled = v; }
    bool getBloomEnabled()       const { return m_bloomEnabled; }

    void  setBloomThreshold(float v) { m_bloomThreshold = v; }
    float getBloomThreshold()    const { return m_bloomThreshold; }

    void  setBloomStrength(float v) { m_bloomStrength = v; }
    float getBloomStrength()     const { return m_bloomStrength; }

    // How wide the glow spreads: each one is a halving of the image (BloomPass::Settings::levels).
    void setBloomPasses(int v) { m_bloomPasses = v; }
    int  getBloomPasses()        const { return m_bloomPasses; }

    // RUNTIME — ANTI-ALIASING (see the enum). RenderSystem reinits by itself when the sample count changes.
    void setAntiAliasing(AntiAliasing v) { m_antiAliasing = v; }
    AntiAliasing getAntiAliasing()     const { return m_antiAliasing; }
    bool getTaaEnabled()               const { return m_antiAliasing == AntiAliasing::TAA; }
    bool getFXAAEnabled()              const { return m_antiAliasing == AntiAliasing::FXAA; }
    // Samples per pixel of the scene: 1 without MSAA. The GPU may allow fewer (RenderSystem::Init).
    int  getMsaaSamples()              const
    {
        switch (m_antiAliasing) {
        case AntiAliasing::MSAA2x: return 2;
        case AntiAliasing::MSAA4x: return 4;
        case AntiAliasing::MSAA8x: return 8;
        default:                   return 1;
        }
    }

    // TAA: 0 = as it comes out, a little soft .. 1.
    void  setTaaSharpness(float v) { m_taaSharpness = std::clamp(v, 0.0f, 1.0f); }
    float getTaaSharpness()            const { return m_taaSharpness; }

    // FXAA
    void  setFXAASubpix(float v) { m_fxaaSubpix = v; }
    float getFXAASubpix()              const { return m_fxaaSubpix; }

    void  setFXAAEdgeThreshold(float v) { m_fxaaEdgeThreshold = v; }
    float getFXAAEdgeThreshold()       const { return m_fxaaEdgeThreshold; }

    void  setFXAAEdgeThresholdMin(float v) { m_fxaaEdgeThresholdMin = v; }
    float getFXAAEdgeThresholdMin()    const { return m_fxaaEdgeThresholdMin; }

    // RUNTIME — SSAO: computed from the GBuffer right after GBufferPass and multiplied into the lighting like the
    // material AO map (emissive untouched). Radius is in world units; samples is clamped to the kernel size (64).
    void setSSAOEnabled(bool v) { m_ssaoEnabled = v; }
    bool getSSAOEnabled()        const { return m_ssaoEnabled; }

    void setSSAOSamples(int v) { m_ssaoSamples = std::clamp(v, 4, 64); }
    int  getSSAOSamples()        const { return m_ssaoSamples; }

    void  setSSAORadius(float v) { m_ssaoRadius = v; }
    float getSSAORadius()        const { return m_ssaoRadius; }

    void  setSSAOIntensity(float v) { m_ssaoIntensity = v; }
    float getSSAOIntensity()     const { return m_ssaoIntensity; }

    // Resolution divisor of the SSAO targets relative to the render resolution: 1 = full, 2 = half, 4 = quarter.
    // Applied next frame (RenderSystem recreates the screen-space targets), no reinit needed.
    void setSSAOResolutionScale(int v) { m_ssaoResolutionScale = ClampScreenSpaceScale(v); }
    int  getSSAOResolutionScale() const { return m_ssaoResolutionScale; }

    // RUNTIME — SSR: view-space ray march against the GBuffer depth, added on top of the shaded HDR scene before the
    // particles. maxDistance/thickness are in world units; surfaces rougher than maxRoughness get no reflection.
    void setSSREnabled(bool v) { m_ssrEnabled = v; }
    bool getSSREnabled()         const { return m_ssrEnabled; }

    void setSSRSteps(int v) { m_ssrSteps = std::clamp(v, 8, 256); }
    int  getSSRSteps()           const { return m_ssrSteps; }

    // Resolution divisor of the SSR trace (and its scene copy), same meaning as the SSAO one.
    void setSSRResolutionScale(int v) { m_ssrResolutionScale = ClampScreenSpaceScale(v); }
    int  getSSRResolutionScale() const { return m_ssrResolutionScale; }

    void  setSSRMaxDistance(float v) { m_ssrMaxDistance = v; }
    float getSSRMaxDistance()    const { return m_ssrMaxDistance; }

    void  setSSRThickness(float v) { m_ssrThickness = v; }
    float getSSRThickness()      const { return m_ssrThickness; }

    void  setSSRMaxRoughness(float v) { m_ssrMaxRoughness = v; }
    float getSSRMaxRoughness()   const { return m_ssrMaxRoughness; }

    void  setSSRIntensity(float v) { m_ssrIntensity = v; }
    float getSSRIntensity()      const { return m_ssrIntensity; }

    // RUNTIME — ENVIRONMENT LIGHTING (image-based lighting): a prefiltered cube map of the sky (EnvironmentSkyComponent)
    // and of each ReflectionProbeComponent's capture gives every surface ambient light (diffuse, from spherical
    // harmonics) and reflections (specular, split-sum GGX). This is what metals reflect when SSR is off or misses; with
    // SSR on, its hits replace that share.
    void setEnvLightingEnabled(bool v) { m_envLightingEnabled = v; }
    bool getEnvLightingEnabled()       const { return m_envLightingEnabled; }

    // Scales the whole environment term, reflections and ambient light alike.
    void  setEnvIntensity(float v) { m_envIntensity = std::max(0.0f, v); }
    float getEnvIntensity()            const { return m_envIntensity; }

    // One quality tier (0 = very low .. 4 = ultra, like the presets) for what a player can't judge separately: the cube
    // face size of the sky/probe maps and whether reflection probes are captured at all. Changing it re-captures
    // everything over the next frames. Memory: (1 + probes) x 6 faces x res^2 x 8 B x 4/3 (the arena's 25 probes:
    // ~27 MB at 128, ~110 MB at 256, ~440 MB at 512).
    static constexpr int kEnvQualityLevels = 5;
    void setEnvQuality(int v) { m_envQuality = std::clamp(v, 0, kEnvQualityLevels - 1); }
    int  getEnvQuality()               const { return m_envQuality; }

    int getEnvMapResolution() const
    {
        static constexpr int kRes[kEnvQualityLevels] = { 64, 128, 128, 256, 512 };
        return kRes[m_envQuality];
    }
    bool getEnvProbesEnabled() const { return m_envQuality >= 2; }   // below: sky reflections only

    // Debug: surfaces show only the environment term (no direct lights, no emissive). Not saved.
    void setEnvDebugView(bool v) { m_envDebugView = v; }
    bool getEnvDebugView()             const { return m_envDebugView; }

    // RUNTIME — CONTACT SHADOWS of the directional light (Passes/ContactShadows.hpp), as long as its component says.
    void setContactShadowsEnabled(bool v) { m_contactShadowsEnabled = v; }
    bool getContactShadowsEnabled()    const { return m_contactShadowsEnabled; }

    // RUNTIME — DECALS: whether a scene's DecalComponents are drawn (Passes/DecalPass.hpp). Nothing without them; with one in
    // view the GBuffer is needed.
    void setDecalsEnabled(bool v) { m_decalsEnabled = v; }
    bool getDecalsEnabled()            const { return m_decalsEnabled; }

    // RUNTIME — SSGI: light bounced between the surfaces on screen (Passes/ScreenSpaceGI.hpp). 0 = off, 1 = low .. 3 = high
    // (rays per pixel and how far each is followed). Off in every preset: it changes the look of a scene tuned without it.
    static constexpr int kSSGIQualityLevels = 4;
    void  setSSGIQuality(int v) { m_ssgiQuality = std::clamp(v, 0, kSSGIQualityLevels - 1); }
    int   getSSGIQuality()             const { return m_ssgiQuality; }
    void  setSSGIIntensity(float v) { m_ssgiIntensity = std::max(0.0f, v); }
    float getSSGIIntensity()           const { return m_ssgiIntensity; }

    // RUNTIME — HIERARCHICAL Z (Passes/HiZPyramid.hpp). SSR rays that cross empty space in big steps and never jump over
    // something thin, instead of steps of a fixed length (SSRSteps is then the most they can take); and skipping the meshes
    // hidden behind others (Passes/OcclusionCuller.hpp).
    void setSSRHiZ(bool v) { m_ssrHiZ = v; }
    bool getSSRHiZ()                   const { return m_ssrHiZ; }
    void setOcclusionCullingEnabled(bool v) { m_occlusionCulling = v; }
    bool getOcclusionCullingEnabled()  const { return m_occlusionCulling; }

    // RenderSystem reinits by itself when it changes — ASYNC COMPUTE: the passes that can, on the GPU's compute queue, next
    // to the shadow maps (rhi::ComputePassDesc::async). The image is the same. Nothing where there is no such queue
    // (OpenGL, most integrated GPUs).
    void setAsyncComputeEnabled(bool v) { m_asyncCompute = v; }
    bool getAsyncComputeEnabled()      const { return m_asyncCompute; }

    // RUNTIME — VOLUMETRIC FOG: whether a scene's VolumetricFogComponent is drawn, and the size of its grid (0 = low .. 3 =
    // ultra, VolumetricFog::kQualityLevels). Costs nothing in a scene without one. Needs compute shaders.
    void setVolumetricsEnabled(bool v) { m_volumetricsEnabled = v; }
    bool getVolumetricsEnabled()       const { return m_volumetricsEnabled; }
    void setVolumetricsQuality(int v) { m_volumetricsQuality = std::clamp(v, 0, 3); }
    int  getVolumetricsQuality()       const { return m_volumetricsQuality; }
    // The sun's shafts through the fog as sharp as its shadows: each pixel follows its own ray over the shadow map (6 to 16
    // samples at half resolution, by the quality above) instead of the grid's.
    void setVolumetricsSharpShadows(bool v) { m_volumetricsSharpShadows = v; }
    bool getVolumetricsSharpShadows()  const { return m_volumetricsSharpShadows; }

    // RUNTIME — MOTION BLUR: camera + per-object, reconstructed from a velocity buffer (McGuire-style tile/neighbour
    // max, so blur spills past silhouettes). Strength is the shutter time as a fraction of a 1/60 s frame (0.5 = the
    // classic 180° shutter at 60 FPS); the blur length is independent of the actual frame rate. Samples per pixel.
    void setMotionBlurEnabled(bool v) { m_motionBlurEnabled = v; }
    bool getMotionBlurEnabled()        const { return m_motionBlurEnabled; }

    void  setMotionBlurStrength(float v) { m_motionBlurStrength = std::max(0.0f, v); }
    float getMotionBlurStrength()      const { return m_motionBlurStrength; }

    void setMotionBlurSamples(int v) { m_motionBlurSamples = std::clamp(v, 4, 32); }
    int  getMotionBlurSamples()        const { return m_motionBlurSamples; }

    // PERSISTENCE: render_settings.cfg holds every field (normal load/save path); render_quality.cfg holds just the preset index as a fallback when the other is missing. Loading is automatic in the constructor, on first use of the singleton.

    // Reads render_settings.cfg. Returns false when it is missing, empty,
    // unreadable or malformed, in which case NOTHING is applied and the
    // caller keeps whatever it had.
    bool loadSettings()
    {
        std::ifstream f(settingsPath());
        if (!f.is_open())
            return false;
        return readSettings(f);
    }

    // Anti-aliasing from a file that still has the separate settings. The file always held all of them, chosen or not: the
    // values the preset used to have mean the player never touched them, and get what the preset uses now.
    void migrateAntiAliasing(int msaa, bool fxaa, int taa)
    {
        static constexpr int  kOldMsaa[5] = { 1, 1, 2, 4, 8 };
        static constexpr bool kOldFxaa[5] = { false, true, true, true, true };
        const int p = static_cast<int>(m_preset);
        if (taa == 1) setAntiAliasing(AntiAliasing::TAA);
        else if (taa < 0 && msaa == kOldMsaa[p] && fxaa == kOldFxaa[p]) return;
        else if (msaa >= 8) setAntiAliasing(AntiAliasing::MSAA8x);
        else if (msaa >= 4) setAntiAliasing(AntiAliasing::MSAA4x);
        else if (msaa >= 2) setAntiAliasing(AntiAliasing::MSAA2x);
        else setAntiAliasing(fxaa ? AntiAliasing::FXAA : AntiAliasing::None);
    }

    // Every setting as text, the render_settings.cfg format (debug F7 and F8 put them back after their sweeps).
    std::string snapshot() const
    {
        std::ostringstream o;
        o.precision(9);
        writeSettings(o);
        return o.str();
    }
    // Back to a snapshot(). Same rules as loadSettings: nothing applied if it doesn't parse.
    bool restoreSnapshot(const std::string& text)
    {
        std::istringstream i(text);
        return readSettings(i);
    }

    // loadSettings / restoreSnapshot body: `key value` pairs, validated as a whole before anything is applied.
    bool readSettings(std::istream& f)
    {
        // Phase 1 — read and validate the whole file before applying anything, so a file that turns to garbage halfway doesn't leave a mix of saved and preset values.
        std::vector<std::pair<std::string, double>> entries;

        std::string key;
        while (f >> key)
        {
            double value = 0.0;
            if (!(f >> value))
                return false;              // key with no value, or not a number
            entries.emplace_back(key, value);
        }

        if (!f.eof())                      // stopped for a reason other than EOF
            return false;
        if (entries.empty())
            return false;

        // Phase 2 — apply. The preset goes first because applyPreset()
        // rewrites every field; the remaining keys then refine it.
        for (const auto& e : entries)
        {
            if (e.first != "preset")
                continue;

            const int index = static_cast<int>(e.second);
            if (index < 0 || index > 4)
                return false;

            m_preset = static_cast<QualityPreset>(index);
            applyPreset();
            break;
        }

        // Up to v0.5.0 the anti-aliasing was these separate settings (and "taa" only in development builds after it).
        bool hasAntiAliasing = false, oldFxaa = false;
        int  oldMsaa = 0, oldTaa = -1;   // 0 / -1: not in the file

        int applied = 0;

        for (const auto& e : entries)
        {
            const std::string& k = e.first;
            const double  d = e.second;
            const bool    b = (d != 0.0);
            const int     i = static_cast<int>(d);
            const float   v = static_cast<float>(d);

            if (k == "preset") { /* ya aplicado arriba */ }
            else if (k == "targetFPS")            setTargetFPS(i);
            else if (k == "windowMode")
            {
                if (i >= 0 && i <= 2) setWindowMode(static_cast<WindowMode>(i));
            }
            else if (k == "windowWidth")          setWindowResolution(i, m_windowHeight);
            else if (k == "windowHeight")         setWindowResolution(m_windowWidth, i);
            else if (k == "renderHeight")         setRenderHeight(i);
            else if (k == "upscaleMode")
            {
                if (i >= 0 && i <= static_cast<int>(UpscaleMode::NIS)) setUpscaleMode(static_cast<UpscaleMode>(i));
            }
            else if (k == "postAtOutput")         setPostAtOutputResolution(b);
            else if (k == "fsrSharpness")         setFSRSharpness(v);
            else if (k == "nisSharpness")         setNISSharpness(v);
            else if (k == "vsync")                setVsyncEnabled(b);
            else if (k == "renderer")             setRenderBackend(i);
            else if (k == "debugMode")            setDebugModeEnabled(b);
            else if (k == "maxLights")            setMaxLights(i);
            else if (k == "maxShadowLights")      setMaxShadowLights(i);
            else if (k == "antiAliasing")
            {
                if (i >= 0 && i <= static_cast<int>(AntiAliasing::MSAA8x)) { setAntiAliasing(static_cast<AntiAliasing>(i)); hasAntiAliasing = true; }
            }
            else if (k == "msaaSamples")          oldMsaa = i;
            else if (k == "anisotropy")           setAnisotropy(v);

            else if (k == "pointShadows")         setPointShadowsEnabled(b);
            else if (k == "shadowRes")            setShadowResolution(i);
            else if (k == "shadowNear")           setShadowNearPlane(v);
            else if (k == "shadowBiasFactor")     setShadowBiasFactor(v);
            else if (k == "shadowBiasUnits")      setShadowBiasUnits(v);

            else if (k == "dirShadows")           setDirShadowsEnabled(b);
            else if (k == "dirShadowRes")         setDirShadowResolution(i);
            else if (k == "dirShadowDetail")      setDirShadowDetail(i);
            else if (k == "shadowFilter")         setShadowFilterQuality(i);

            else if (k == "exposure")             setExposure(v);
            else if (k == "filmic")               setFilmicEnabled(b);
            else if (k == "filmicShoulder")       setFilmicShoulder(v);
            else if (k == "filmicLinearStrength") setFilmicLinearStrength(v);
            else if (k == "filmicLinearAngle")    setFilmicLinearAngle(v);
            else if (k == "filmicToeStrength")    setFilmicToeStrength(v);
            else if (k == "filmicToeNumerator")   setFilmicToeNumerator(v);
            else if (k == "filmicToeDenominator") setFilmicToeDenominator(v);
            else if (k == "filmicLinearWhite")    setFilmicLinearWhite(v);
            else if (k == "gamma")                setGamma(v);

            else if (k == "bloom")                setBloomEnabled(b);
            else if (k == "bloomThreshold")       setBloomThreshold(v);
            else if (k == "bloomStrength")        setBloomStrength(v);
            else if (k == "bloomPasses")          setBloomPasses(i);

            else if (k == "contactShadows")       setContactShadowsEnabled(b);
            else if (k == "volumetrics")          setVolumetricsEnabled(b);
            else if (k == "decals")               setDecalsEnabled(b);
            else if (k == "ssgiQuality")          setSSGIQuality(i);
            else if (k == "ssgiIntensity")        setSSGIIntensity(v);
            else if (k == "ssrHiZ")               setSSRHiZ(b);
            else if (k == "occlusionCulling")     setOcclusionCullingEnabled(b);
            else if (k == "asyncCompute")         setAsyncComputeEnabled(b);
            else if (k == "volumetricsQuality")   setVolumetricsQuality(i);
            else if (k == "volumetricsSharp")     setVolumetricsSharpShadows(b);
            else if (k == "taa")                  oldTaa = b ? 1 : 0;
            else if (k == "taaSharpness")         setTaaSharpness(v);
            else if (k == "fxaa")                 oldFxaa = b;
            else if (k == "fxaaSubpix")           setFXAASubpix(v);
            else if (k == "fxaaEdgeThreshold")    setFXAAEdgeThreshold(v);
            else if (k == "fxaaEdgeThresholdMin") setFXAAEdgeThresholdMin(v);

            else if (k == "ssao")                 setSSAOEnabled(b);
            else if (k == "ssaoSamples")          setSSAOSamples(i);
            else if (k == "ssaoResolutionScale")  setSSAOResolutionScale(i);
            else if (k == "ssaoRadius")           setSSAORadius(v);
            else if (k == "ssaoIntensity")        setSSAOIntensity(v);

            else if (k == "ssr")                  setSSREnabled(b);
            else if (k == "ssrSteps")             setSSRSteps(i);
            else if (k == "ssrResolutionScale")   setSSRResolutionScale(i);
            else if (k == "ssrMaxDistance")       setSSRMaxDistance(v);
            else if (k == "ssrThickness")         setSSRThickness(v);
            else if (k == "ssrMaxRoughness")      setSSRMaxRoughness(v);
            else if (k == "ssrIntensity")         setSSRIntensity(v);

            else if (k == "envLighting")          setEnvLightingEnabled(b);
            else if (k == "envIntensity")         setEnvIntensity(v);
            else if (k == "envQuality")           setEnvQuality(i);

            else if (k == "motionBlur")           setMotionBlurEnabled(b);
            else if (k == "motionBlurStrength")   setMotionBlurStrength(v);
            else if (k == "motionBlurSamples")    setMotionBlurSamples(i);

            else continue;                 // unknown key: ignored on purpose,
            // so an older or newer file still
            // loads instead of being rejected

            ++applied;
        }

        // Nothing recognised at all: treat it as garbage rather than as a
        // successful load of zero settings.
        if (!hasAntiAliasing && (oldMsaa > 0 || oldTaa >= 0)) migrateAntiAliasing(oldMsaa, oldFxaa, oldTaa);
        return applied > 0;
    }

    bool saveSettings() const
    {
        std::ofstream f(settingsPath());
        if (!f.is_open())
            return false;
        writeSettings(f);
        f.flush();
        return f.good();
    }

    // saveSettings / snapshot body.
    void writeSettings(std::ostream& f) const
    {
        // preset first: on load it is applied before everything else, and the
        // remaining keys override it field by field.
        f << "preset " << static_cast<int>(m_preset) << "\n";

        f << "targetFPS " << m_targetFPS << "\n";
        f << "windowMode " << static_cast<int>(m_windowMode) << "\n";
        f << "windowWidth " << m_windowWidth << "\n";
        f << "windowHeight " << m_windowHeight << "\n";
        f << "renderHeight " << m_renderHeight << "\n";
        f << "upscaleMode " << static_cast<int>(m_upscaleMode) << "\n";
        f << "postAtOutput " << (m_postAtOutputResolution ? 1 : 0) << "\n";
        f << "fsrSharpness " << m_fsrSharpness << "\n";
        f << "nisSharpness " << m_nisSharpness << "\n";
        f << "vsync " << (m_vsyncEnabled ? 1 : 0) << "\n";
        f << "renderer " << m_renderBackend << "\n";
        f << "debugMode " << (m_debugModeEnabled ? 1 : 0) << "\n";

        f << "maxLights " << m_maxLights << "\n";
        f << "maxShadowLights " << m_maxShadowLights << "\n";
        f << "antiAliasing " << static_cast<int>(m_antiAliasing) << "\n";
        f << "anisotropy " << m_anisotropy << "\n";

        f << "pointShadows " << (m_shadowsEnabled ? 1 : 0) << "\n";
        f << "shadowRes " << m_shadowRes << "\n";
        f << "shadowNear " << m_shadowNearPlane << "\n";
        f << "shadowBiasFactor " << m_shadowBiasFactor << "\n";
        f << "shadowBiasUnits " << m_shadowBiasUnits << "\n";

        f << "dirShadows " << (m_dirShadowsEnabled ? 1 : 0) << "\n";
        f << "dirShadowRes " << m_dirShadowRes << "\n";
        f << "dirShadowDetail " << m_dirShadowDetail << "\n";
        f << "shadowFilter " << m_shadowFilterQuality << "\n";

        f << "exposure " << m_exposure << "\n";
        f << "filmic " << (m_filmicEnabled ? 1 : 0) << "\n";
        f << "filmicShoulder " << m_filmicShoulder << "\n";
        f << "filmicLinearStrength " << m_filmicLinearStrength << "\n";
        f << "filmicLinearAngle " << m_filmicLinearAngle << "\n";
        f << "filmicToeStrength " << m_filmicToeStrength << "\n";
        f << "filmicToeNumerator " << m_filmicToeNumerator << "\n";
        f << "filmicToeDenominator " << m_filmicToeDenominator << "\n";
        f << "filmicLinearWhite " << m_filmicLinearWhite << "\n";
        f << "gamma " << m_gamma << "\n";

        f << "bloom " << (m_bloomEnabled ? 1 : 0) << "\n";
        f << "bloomThreshold " << m_bloomThreshold << "\n";
        f << "bloomStrength " << m_bloomStrength << "\n";
        f << "bloomPasses " << m_bloomPasses << "\n";

        f << "taaSharpness " << m_taaSharpness << "\n";
        f << "fxaaSubpix " << m_fxaaSubpix << "\n";
        f << "fxaaEdgeThreshold " << m_fxaaEdgeThreshold << "\n";
        f << "fxaaEdgeThresholdMin " << m_fxaaEdgeThresholdMin << "\n";

        f << "ssao " << (m_ssaoEnabled ? 1 : 0) << "\n";
        f << "ssaoSamples " << m_ssaoSamples << "\n";
        f << "ssaoResolutionScale " << m_ssaoResolutionScale << "\n";
        f << "ssaoRadius " << m_ssaoRadius << "\n";
        f << "ssaoIntensity " << m_ssaoIntensity << "\n";

        f << "ssr " << (m_ssrEnabled ? 1 : 0) << "\n";
        f << "ssrSteps " << m_ssrSteps << "\n";
        f << "ssrResolutionScale " << m_ssrResolutionScale << "\n";
        f << "ssrMaxDistance " << m_ssrMaxDistance << "\n";
        f << "ssrThickness " << m_ssrThickness << "\n";
        f << "ssrMaxRoughness " << m_ssrMaxRoughness << "\n";
        f << "ssrIntensity " << m_ssrIntensity << "\n";

        f << "envLighting " << (m_envLightingEnabled ? 1 : 0) << "\n";
        f << "envIntensity " << m_envIntensity << "\n";
        f << "envQuality " << m_envQuality << "\n";

        f << "contactShadows " << (m_contactShadowsEnabled ? 1 : 0) << "\n";
        f << "volumetrics " << (m_volumetricsEnabled ? 1 : 0) << "\n";
        f << "volumetricsQuality " << m_volumetricsQuality << "\n";
        f << "volumetricsSharp " << (m_volumetricsSharpShadows ? 1 : 0) << "\n";
        f << "decals " << (m_decalsEnabled ? 1 : 0) << "\n";
        f << "ssgiQuality " << m_ssgiQuality << "\n";
        f << "ssgiIntensity " << m_ssgiIntensity << "\n";
        f << "ssrHiZ " << (m_ssrHiZ ? 1 : 0) << "\n";
        f << "occlusionCulling " << (m_occlusionCulling ? 1 : 0) << "\n";
        f << "asyncCompute " << (m_asyncCompute ? 1 : 0) << "\n";

        f << "motionBlur " << (m_motionBlurEnabled ? 1 : 0) << "\n";
        f << "motionBlurStrength " << m_motionBlurStrength << "\n";
        f << "motionBlurSamples " << m_motionBlurSamples << "\n";
    }

    void savePreset() const
    {
        std::ofstream f(cfgPath());
        if (f.is_open())
            f << static_cast<int>(m_preset) << "\n";
    }

    bool save() const
    {
        savePreset();
        const bool ok = saveSettings();
        logApplied("Saved");
        return ok;
    }

    // One line with what is in effect, for the log: written at startup and on every save from the settings menu, so a
    // tester's log says what its frame times were measured with. "preset" is the base the fine-tuning started from.
    std::string describe() const
    {
        static const char* kPreset[] = { "VeryLow", "Low", "Medium", "High", "Ultra" };
        static const char* kWindow[] = { "Windowed", "Borderless", "Fullscreen" };
        static const char* kAntiAliasing[] = { "off", "FXAA", "TAA", "MSAA 2x", "MSAA 4x", "MSAA 8x" };
        static const char* kUpscale[] = { "Bilinear", "FSR1", "Nearest", "NIS" };
        auto pick = [](const char* const* names, int count, int i) { return (i >= 0 && i < count) ? names[i] : "?"; };
        auto onOff = [](bool b) { return b ? "on" : "off"; };

        std::ostringstream o;
        o << "preset " << pick(kPreset, 5, static_cast<int>(m_preset))
          << " | " << pick(kWindow, 3, static_cast<int>(m_windowMode));
        if (m_windowMode == WindowMode::Windowed)
            o << " " << m_windowWidth << "x" << m_windowHeight;
        o << " | render height " << (m_renderHeight > 0 ? std::to_string(m_renderHeight) : std::string("native"))
          << " (" << pick(kUpscale, 4, static_cast<int>(m_upscaleMode)) << ")"
          << " | VSync " << onOff(m_vsyncEnabled)
          << " | FPS limit " << (m_targetFPS > 0 ? std::to_string(m_targetFPS) : std::string("none"))
          << " | AA " << pick(kAntiAliasing, 6, static_cast<int>(m_antiAliasing))
          << " | aniso " << m_anisotropy << "x"
          << " | textures mip " << m_baseMip << (m_useCompression ? " compressed" : " uncompressed")
          << " | point shadows " << (m_shadowsEnabled ? std::to_string(m_shadowRes) + " x" + std::to_string(m_maxShadowLights) : std::string("off"))
          << " | dir shadows " << (m_dirShadowsEnabled ? std::to_string(m_dirShadowRes) + " detail " + std::to_string(m_dirShadowDetail) : std::string("off"))
          << " | shadow filter " << m_shadowFilterQuality
          << " | SSAO " << (m_ssaoEnabled ? std::to_string(m_ssaoSamples) + " samples 1/" + std::to_string(m_ssaoResolutionScale) : std::string("off"))
          << " | SSR " << (m_ssrEnabled ? std::to_string(m_ssrSteps) + (m_ssrHiZ ? " steps Hi-Z 1/" : " steps 1/") + std::to_string(m_ssrResolutionScale) : std::string("off"))
          << " | bloom " << (m_bloomEnabled ? std::to_string(m_bloomPasses) + " passes" : std::string("off"))
          << " | contact shadows " << onOff(m_contactShadowsEnabled)
          << " | volumetrics " << (m_volumetricsEnabled ? std::to_string(m_volumetricsQuality) : std::string("off"))
          << " | decals " << onOff(m_decalsEnabled)
          << " | SSGI " << (m_ssgiQuality > 0 ? std::to_string(m_ssgiQuality) : std::string("off"))
          << " | occlusion culling " << onOff(m_occlusionCulling)
          << " | async compute " << onOff(m_asyncCompute)
          << " | motion blur " << (m_motionBlurEnabled ? std::to_string(m_motionBlurSamples) + " samples" : std::string("off"))
          << " | env " << (m_envLightingEnabled ? std::to_string(getEnvMapResolution()) + (getEnvProbesEnabled() ? " + probes" : " sky only") : std::string("off"))
          << " | max lights " << m_maxLights;
        return o.str();
    }

    // First run only (no render_quality.cfg nor render_settings.cfg yet): picks the starting preset for this GPU and
    // saves it, instead of everyone starting in High. Alpha test 2026-11-11: High was unplayable on all five integrated
    // GPUs (16-22 FPS) and every one of those testers had to lower it by hand after some bad matches.
    //   Older Intel integrated (HD / UHD 6xx): Very Low, rendered at 720 and upscaled.
    //   Other integrated (Radeon Vega/610M/780M, Intel Xe/Iris): Low, rendered at 720 and upscaled.
    //   Dedicated with less than 4 GB: Low.        Anything else: High.
    // Returns true if it chose one. GL context current (render thread), before the first scene's RenderSystem::Init.
    bool autoDetectIfFirstRun(const std::string& renderer, bool integrated, long long videoMemoryBytes, int windowHeight)
    {
        {
            std::ifstream preset(cfgPath());
            std::ifstream custom(settingsPath());
            if (preset.is_open() || custom.is_open())
                return false;
        }

        const bool oldIntel = integrated &&
            (renderer.find("HD Graphics") != std::string::npos || renderer.find("UHD Graphics 6") != std::string::npos);

        QualityPreset preset = QualityPreset::High;
        bool lowerRenderHeight = false;
        if (oldIntel) {
            preset = QualityPreset::VeryLow;
            lowerRenderHeight = true;
        }
        else if (integrated) {
            preset = QualityPreset::Low;
            lowerRenderHeight = true;
        }
        else if (videoMemoryBytes > 0 && videoMemoryBytes < (4LL << 30)) {
            preset = QualityPreset::Low;
        }

        m_preset = preset;
        applyPreset();

        // 720 is where the alpha's integrated GPUs became playable. NIS only goes up to 2x per axis, so above a
        // 1440-line window it's FSR1.
        if (lowerRenderHeight && windowHeight > 720) {
            setRenderHeight(720);
            setUpscaleMode(windowHeight <= 1440 ? UpscaleMode::NIS : UpscaleMode::FSR1);
        }

        Debug::Info("RenderSettings") << "First run on \"" << renderer << "\" (" << (integrated ? "integrated" : "dedicated")
            << ", " << (videoMemoryBytes >> 20) << " MB): starting preset " << static_cast<int>(preset)
            << (lowerRenderHeight && windowHeight > 720 ? ", render height 720" : "") << "\n";
        save();
        return true;
    }

    // Back to the current preset's table values, throwing away any
    // fine-tuning, and removes render_settings.cfg so the next launch falls
    // back to render_quality.cfg instead of resurrecting what was discarded.
    void resetToPreset()
    {
        applyPreset();
        std::remove(settingsPath().c_str());
    }

private:
    // Same text as the last line logged: "Guardar cambios" followed by "Volver" saves twice, log it once.
    mutable std::string m_lastLogged;

    void logApplied(const char* what) const
    {
        std::string d = describe();
        if (d == m_lastLogged)
            return;
        Debug::Info("RenderSettings") << what << ": " << d << "\n";
        m_lastLogged = std::move(d);
    }

    // Resolved on every use (not cached) so they pick up the product name set by Debug::Initialize.
    static std::string cfgPath()      { return UserDataPath::File("render_quality.cfg"); }
    static std::string settingsPath() { return UserDataPath::File("render_settings.cfg"); }

    RenderSettings()
    {
        // The preset is the floor: it fills in every field.
        m_preset = loadPresetFromFile();
        applyPreset();

        // And render_settings.cfg refines it. If it is missing or corrupt,
        // loadSettings() applies nothing and we keep the preset values.
        const bool custom = loadSettings();
        logApplied(custom ? "Loaded (render_settings.cfg)" : "Loaded (preset only)");
    }

    static QualityPreset loadPresetFromFile()
    {
        std::ifstream f(cfgPath());
        if (!f.is_open())
            return QualityPreset::High;

        std::string line;
        std::getline(f, line);
        line.erase(std::remove_if(line.begin(), line.end(),
            [](unsigned char c) { return std::isspace(c); }), line.end());

        if (line.empty())
            return QualityPreset::High;

        if (line.size() == 1 && std::isdigit((unsigned char)line[0]))
        {
            int v = line[0] - '0';
            if (v >= 0 && v <= 4)
                return static_cast<QualityPreset>(v);
        }

        return QualityPreset::High;
    }

    void applyPreset()
    {
        switch (m_preset)
        {
        case QualityPreset::VeryLow:
            m_baseMip = 3;
            m_useCompression = true;
            m_maxLights = 64;
            m_maxShadowLights = 0;
            m_anisotropy = 1.0f;
            m_shadowsEnabled = false;
            m_shadowRes = 128;
            m_shadowNearPlane = 0.5f;
            m_shadowBiasFactor = 2.0f;
            m_shadowBiasUnits = 4.0f;
            m_dirShadowsEnabled = false;
            m_dirShadowRes = 256;
            m_dirShadowDetail = 0;
            m_shadowFilterQuality = 0;
            applyToneDefaults();
            m_bloomEnabled = false;
            m_ssaoEnabled = false;
            m_ssrEnabled = false;
            applyScreenSpaceDefaults(16, 4, 32, 4, false, 8);
            applyEnvDefaults(0);
            applyModernDefaults(0);
            break;

        case QualityPreset::Low:
            m_baseMip = 2;
            m_useCompression = true;
            m_maxLights = 128;
            m_maxShadowLights = 2;
            m_anisotropy = 2.0f;
            m_shadowsEnabled = false;
            m_shadowRes = 256;
            m_shadowNearPlane = 0.3f;
            m_shadowBiasFactor = 2.0f;
            m_shadowBiasUnits = 4.0f;
            m_dirShadowsEnabled = true;
            m_dirShadowRes = 512;
            m_dirShadowDetail = 1;
            m_shadowFilterQuality = 1;
            applyToneDefaults();
            m_bloomEnabled = false;
            m_ssaoEnabled = false;
            m_ssrEnabled = false;
            applyScreenSpaceDefaults(16, 4, 32, 4, false, 8);
            applyEnvDefaults(1);
            applyModernDefaults(1);
            break;

        case QualityPreset::Medium:
            m_baseMip = 1;
            m_useCompression = true;
            m_maxLights = 256;
            m_maxShadowLights = 4;
            m_anisotropy = 4.0f;
            m_shadowsEnabled = true;
            m_shadowRes = 512;
            m_shadowNearPlane = 0.2f;
            m_shadowBiasFactor = 2.0f;
            m_shadowBiasUnits = 4.0f;
            m_dirShadowsEnabled = true;
            m_dirShadowRes = 1024;
            m_dirShadowDetail = 2;
            m_shadowFilterQuality = 2;
            applyToneDefaults();
            m_bloomEnabled = true;
            m_bloomThreshold = 0.65f;
            m_bloomStrength = 0.25f;
            m_bloomPasses = 3;
            m_ssaoEnabled = true;
            m_ssrEnabled = false;
            applyScreenSpaceDefaults(16, 2, 32, 4, false, 8);
            applyEnvDefaults(2);
            applyModernDefaults(2);
            break;

        case QualityPreset::High:
            m_baseMip = 0;
            m_useCompression = true;
            m_maxLights = 512;
            m_maxShadowLights = 8;
            m_anisotropy = 8.0f;
            m_shadowsEnabled = true;
            m_shadowRes = 1024;
            m_shadowNearPlane = 0.1f;
            m_shadowBiasFactor = 2.0f;
            m_shadowBiasUnits = 4.0f;
            m_dirShadowsEnabled = true;
            m_dirShadowRes = 2048;
            m_dirShadowDetail = 3;
            m_shadowFilterQuality = 3;
            applyToneDefaults();
            m_bloomEnabled = true;
            m_bloomThreshold = 0.65f;
            m_bloomStrength = 0.25f;
            m_bloomPasses = 5;
            m_ssaoEnabled = true;
            m_ssrEnabled = true;
            applyScreenSpaceDefaults(32, 2, 48, 2, true, 12);
            applyEnvDefaults(3);
            applyModernDefaults(3);
            break;

        case QualityPreset::Ultra:
            m_baseMip = 0;
            m_useCompression = false;
            m_maxLights = 1024;
            m_maxShadowLights = 16;
            m_anisotropy = 16.0f;
            m_shadowsEnabled = true;
            m_shadowRes = 2048;
            m_shadowNearPlane = 0.05f;
            m_shadowBiasFactor = 2.0f;
            m_shadowBiasUnits = 4.0f;
            m_dirShadowsEnabled = true;
            m_dirShadowRes = 4096;
            m_dirShadowDetail = 4;
            m_shadowFilterQuality = 4;
            applyToneDefaults();
            m_bloomEnabled = true;
            m_bloomThreshold = 0.65f;
            m_bloomStrength = 0.25f;
            m_bloomPasses = 8;
            m_ssaoEnabled = true;
            m_ssrEnabled = true;
            applyScreenSpaceDefaults(64, 1, 96, 1, true, 16);
            applyEnvDefaults(4);
            applyModernDefaults(4);
            break;
        }
    }

    // Tone mapping is the same in every preset (2026-11-21): it decides how the scene looks, not how much it costs (one
    // curve per pixel), so a preset change must not make the image darker or brighter. Before, VeryLow/Low used Reinhard
    // (much lighter shadows and midtones than this filmic curve) and Ultra had exposure 1.2.
    void applyToneDefaults()
    {
        m_exposure = 1.0f;
        m_gamma = 2.2f;
        m_filmicEnabled = true;
        m_filmicShoulder = 0.22f;
        m_filmicLinearStrength = 0.30f;
        m_filmicLinearAngle = 0.10f;
        m_filmicToeStrength = 0.20f;
        m_filmicToeNumerator = 0.01f;
        m_filmicToeDenominator = 0.30f;
        m_filmicLinearWhite = 11.2f;
    }

    // Screen-space resolution divisors: only 1, 2 or 4 (anything in between snaps down).
    static int ClampScreenSpaceScale(int v) { return v >= 4 ? 4 : (v >= 2 ? 2 : 1); }

    // SSAO/SSR/motion blur tuning shared by every preset; only the sample/step counts, the SSAO/SSR resolution
    // divisors (and whether motion blur is on) scale with quality.
    void applyScreenSpaceDefaults(int ssaoSamples, int ssaoScale, int ssrSteps, int ssrScale,
                                  bool motionBlur, int motionBlurSamples)
    {
        m_ssaoResolutionScale = ClampScreenSpaceScale(ssaoScale);
        m_ssrResolutionScale = ClampScreenSpaceScale(ssrScale);
        m_motionBlurEnabled = motionBlur;
        m_motionBlurSamples = motionBlurSamples;
        m_motionBlurStrength = 0.5f;
        m_ssaoSamples = ssaoSamples;
        m_ssaoRadius = 1.5f;
        m_ssaoIntensity = 1.5f;
        m_ssrSteps = ssrSteps;
        m_ssrMaxDistance = 60.0f;
        m_ssrThickness = 1.5f;
        m_ssrMaxRoughness = 0.6f;
        m_ssrIntensity = 1.0f;
    }

    // Passes of Passes/ by preset (0 = very low .. 4 = ultra).
    void applyModernDefaults(int tier)
    {
        // Low doesn't draw the GBuffer, so there TAA would cost drawing the scene twice. MSAA is left to the player.
        static constexpr AntiAliasing kAA[5] = { AntiAliasing::None, AntiAliasing::FXAA, AntiAliasing::TAA, AntiAliasing::TAA, AntiAliasing::TAA };
        m_antiAliasing = kAA[tier];
        m_taaSharpness = 0.25f;
        m_contactShadowsEnabled = tier >= 3;
        m_volumetricsEnabled = tier >= 2;
        static constexpr int kVolumetrics[5] = { 0, 0, 0, 2, 3 };
        m_volumetricsQuality = kVolumetrics[tier];
        m_volumetricsSharpShadows = false;   // ~+1 ms; only thin layers of mist show the difference
        m_decalsEnabled = true;
        m_ssgiQuality = 0;
        m_ssgiIntensity = 1.0f;
        m_ssrHiZ = false;
        m_occlusionCulling = false;
        m_asyncCompute = false;
    }

    // Environment lighting is on in every preset (a handful of texture reads per pixel); only its quality tier scales.
    void applyEnvDefaults(int quality)
    {
        m_envLightingEnabled = true;
        m_envIntensity = 1.0f;
        m_envQuality = std::clamp(quality, 0, kEnvQualityLevels - 1);
    }

    // Quality preset
    QualityPreset m_preset = QualityPreset::High;
    int           m_baseMip = 0;
    bool          m_useCompression = true;

    // Render loop
    int m_targetFPS = 144;

    // Window
    WindowMode m_windowMode = WindowMode::Windowed;
    int        m_windowWidth = 1280;
    int        m_windowHeight = 720;
    int        m_renderHeight = 0;   // 0 = native
    UpscaleMode m_upscaleMode = UpscaleMode::FSR1;
    bool        m_postAtOutputResolution = false;
    float       m_fsrSharpness = 0.8f;
    float       m_nisSharpness = 0.5f;   // the SDK's neutral value (its sample app and driver default)
    bool       m_vsyncEnabled = false;
    int        m_renderBackend = kRendererVulkan;

    // Debug overlay (FPS / network latency)
    bool m_debugModeEnabled = false;

    // Init-time
    int   m_maxLights = 512;
    int   m_maxShadowLights = 8;
    float m_anisotropy = 8.0f;

    // Runtime — point light shadows
    int   m_shadowRes = 1024;
    bool  m_shadowsEnabled = true;
    float m_shadowNearPlane = 0.1f;
    float m_shadowBiasFactor = 2.0f;
    float m_shadowBiasUnits = 4.0f;

    // Runtime — directional light shadow frustum
    bool  m_dirShadowsEnabled = true;  // independent toggle
    int   m_dirShadowRes = 2048;       // independent resolution
    int   m_dirShadowDetail = 3;       // cascades + distance tier, see getDirShadowCascades()
    int   m_shadowFilterQuality = 3;   // PCSS taps tier, see getPointShadowPCFSamples()

    // HDR / Tonemapping
    float m_exposure = 1.0f;
    bool  m_filmicEnabled = true;
    float m_filmicShoulder = 0.22f;
    float m_filmicLinearStrength = 0.30f;
    float m_filmicLinearAngle = 0.10f;
    float m_filmicToeStrength = 0.20f;
    float m_filmicToeNumerator = 0.01f;
    float m_filmicToeDenominator = 0.30f;
    float m_filmicLinearWhite = 11.2f;
    float m_gamma = 2.2f;

    // Bloom
    bool  m_bloomEnabled = true;
    float m_bloomThreshold = 1.0f;
    float m_bloomStrength = 0.04f;
    int   m_bloomPasses = 4;

    // Anti-aliasing
    AntiAliasing m_antiAliasing = AntiAliasing::TAA;
    float m_taaSharpness = 0.25f;

    // FXAA
    float m_fxaaSubpix = 0.75f;
    float m_fxaaEdgeThreshold = 0.125f;
    float m_fxaaEdgeThresholdMin = 0.0833f;

    // SSAO
    bool  m_ssaoEnabled = true;
    int   m_ssaoSamples = 32;
    int   m_ssaoResolutionScale = 2;
    float m_ssaoRadius = 1.5f;
    float m_ssaoIntensity = 1.5f;

    // SSR
    bool  m_ssrEnabled = true;
    int   m_ssrSteps = 48;
    int   m_ssrResolutionScale = 2;
    float m_ssrMaxDistance = 60.0f;
    float m_ssrThickness = 1.5f;
    float m_ssrMaxRoughness = 0.6f;
    float m_ssrIntensity = 1.0f;

    // Environment lighting (IBL)
    bool  m_envLightingEnabled = true;
    float m_envIntensity = 1.0f;
    int   m_envQuality = 3;
    bool  m_envDebugView = false;

    // Contact shadows
    bool  m_contactShadowsEnabled = true;

    // Volumetric fog
    bool  m_volumetricsEnabled = true;
    int   m_volumetricsQuality = 2;
    bool  m_volumetricsSharpShadows = false;

    // Decals, SSGI, hierarchical Z, async compute
    bool  m_decalsEnabled = true;
    int   m_ssgiQuality = 0;
    float m_ssgiIntensity = 1.0f;
    bool  m_ssrHiZ = false;
    bool  m_occlusionCulling = false;
    bool  m_asyncCompute = false;

    // Motion blur
    bool  m_motionBlurEnabled = true;
    float m_motionBlurStrength = 0.5f;
    int   m_motionBlurSamples = 12;
};
