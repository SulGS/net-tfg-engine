#ifndef IECSGAMERENDERER_HPP
#define IECSGAMERENDERER_HPP

#include "netcode/netcode_common.hpp"
#include "netcode/client_window.hpp"
#include "ecs/ecs_gamelogic.hpp"
#include "Platform/AppWindow.hpp"
#include "IGameRenderer.hpp"
#include "Mesh.hpp"
#include "MeshComponent.hpp"
#include "Render/Render pipeline/RenderSystem.hpp"
#include "Animation/AnimationSystem.hpp"
#include "Animation/AnimationComponents.hpp"
#include "Render/Sprites/SpriteComponent.hpp"
#include "Render/Particles/ParticleSystem.hpp"
#include "Render/Particles/ParticleEmitterComponent.hpp"
#include "Render/Particles/ParticlePresets.hpp"
#include "ecs/UI/UIButton.hpp"
#include "ecs/UI/UIElement.hpp"
#include "ecs/UI/UIImage.hpp"
#include "ecs/UI/UIText.hpp"
#include "ecs/UI/UITextField.hpp"
#include "ecs/UI/UIRenderSystem.hpp"
#include "ecs/UI/UIUpdateSystem.hpp"
#include "ecs/UI/UIScrollView.hpp"
#include "ecs/UI/WorldText.hpp"
#include "ecs/UI/WorldTextRenderSystem.hpp"
#include "ecs/UI/DebugOverlay.hpp"
#include "ecs/UI/DefaultFont.hpp"
#include "Utils/LoadPlan.hpp"
#include "Utils/LoadingScreenStyle.hpp"
#include "Utils/AssetManager.hpp"
#include "OpenAL/AudioManager.hpp"
#include "Utils/Input.hpp"
#include "Utils/SceneFreeze.hpp"
#include "Utils/DebugKeys.hpp"
#include "Utils/Debug/Debug.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <functional>
#include <memory>
#include <thread>


class IECSGameRenderer : public IGameRenderer {
protected:
    ECSWorld world;

    int frameCount = 0;

    // Render-side clock: world.Update() gets the real time since the previous Render(), so every render system
    // (particles, fluid uTime, wall/laser animation, camera shake, UI) runs in real time even when the target FPS
    // isn't reached. Capped so a hitch, a minimised window or re-activating this scene doesn't jump ahead.
    static constexpr float kMaxRenderDt = 0.1f;
    std::chrono::steady_clock::time_point lastRenderTime;
    bool hasLastRenderTime = false;

    float NextRenderDeltaTime() {
        const auto now = std::chrono::steady_clock::now();
        float dt = 1.0f / CurrentTargetFPS(); // first frame: nothing to measure yet
        if (hasLastRenderTime)
            dt = std::chrono::duration<float>(now - lastRenderTime).count();
        lastRenderTime = now;
        hasLastRenderTime = true;
        return std::clamp(dt, 0.0f, kMaxRenderDt);
    }

    std::function<void(IECSGameLogic* logic, IECSGameRenderer* renderer)> renderDataTransferToLogicCallback;

    // IGameLogic::GetPlayerNamesVersion last copied into this world's Playables; -1 forces a copy (new world).
    int playerNamesVersion = -1;

    // A game state has been applied to this world since it was built: while SceneFreeze is active no other one is
    // (the first one still is, or the scene would show its pre-state defaults).
    bool stateApplied = false;

    // --- F6 upscaler sweep (debug keys) ---------------------------------------------------------------------------
    // The same frame captured once per upscaler, as Render/<timestamp>_<upscaler>.png. Runs over consecutive frames
    // (the upscaler is applied by the final pass of a whole frame): kUpscaleSweepWarmup frames with the scene frozen
    // first, so the captures don't differ by what moved just before (motion blur, particles), then one frame per
    // upscaler. The upscaler and the freeze state are put back afterwards.
    static constexpr int kUpscaleSweepWarmup = 2;
    static constexpr int kUpscaleSweepCount = 4;
    static constexpr UpscaleMode kUpscaleSweepModes[kUpscaleSweepCount] = {
        UpscaleMode::Nearest, UpscaleMode::Bilinear, UpscaleMode::FSR1, UpscaleMode::NIS };
    static constexpr const char* kUpscaleSweepNames[kUpscaleSweepCount] = { "nearest", "bilinear", "fsr1", "nis" };

    int upscaleSweepFrame = -1;   // -1 = not sweeping; else frames since it started
    UpscaleMode upscaleSweepRestoreMode = UpscaleMode::Bilinear;
    bool upscaleSweepRestoreFreeze = false;
    std::string upscaleSweepBase;

    void StartUpscaleSweep(AppWindow* window) {
        int renderW = 0, renderH = 0;
        RenderSettings::instance().computeRenderSize(window->getWidth(), window->getHeight(), renderW, renderH);
        if (renderW == window->getWidth() && renderH == window->getHeight()) {
            Debug::Warning("DebugKeys") << "F6: render resolution is native (" << renderW << "x" << renderH
                << "), no upscaler is used. Set a lower render resolution first\n";
            return;
        }
        upscaleSweepFrame = 0;
        upscaleSweepRestoreMode = RenderSettings::instance().getUpscaleMode();
        upscaleSweepRestoreFreeze = SceneFreeze::Active();
        upscaleSweepBase = RenderSystem::DumpTimestamp();
        SceneFreeze::Set(true);
        Debug::Info("DebugKeys") << "F6: capturing every upscaler (render " << renderW << "x" << renderH
            << " -> window " << window->getWidth() << "x" << window->getHeight() << ")\n";
    }

    // Before the frame renders: the upscaler of this frame's capture, and the capture request.
    void PrepareUpscaleSweepFrame(RenderSystem* renderSys) {
        if (upscaleSweepFrame < 0) return;
        const int capture = upscaleSweepFrame - kUpscaleSweepWarmup;
        if (capture < 0) return;
        RenderSettings::instance().setUpscaleMode(kUpscaleSweepModes[capture]);
        renderSys->RequestFinalFrameDump(upscaleSweepBase + "_" + kUpscaleSweepNames[capture]);
    }

    // After the frame rendered (and was captured): flags an upscaler that couldn't apply, moves on, ends the sweep.
    void FinishUpscaleSweepFrame(RenderSystem* renderSys) {
        if (upscaleSweepFrame < 0) return;
        const int capture = upscaleSweepFrame - kUpscaleSweepWarmup;
        if (capture >= 0 && renderSys->ActiveUpscaleMode() != kUpscaleSweepModes[capture]) {
            Debug::Warning("DebugKeys") << "F6: " << kUpscaleSweepNames[capture]
                << " can't apply at this resolution ratio (FSR/NIS only upscale, NIS up to 2x): its capture is bilinear\n";
        }
        ++upscaleSweepFrame;
        if (capture == kUpscaleSweepCount - 1) EndUpscaleSweep();
    }

    void EndUpscaleSweep() {
        if (upscaleSweepFrame < 0) return;
        RenderSettings::instance().setUpscaleMode(upscaleSweepRestoreMode);
        SceneFreeze::Set(upscaleSweepRestoreFreeze);
        upscaleSweepFrame = -1;
        Debug::Info("DebugKeys") << "F6: done, Render/" << upscaleSweepBase << "_<upscaler>.png\n";
    }

    // F1..F5 and the F7 sweep: a quality preset applied live, everything it decides rebuilt as if the scene had been
    // loaded with it (not saved to disk):
    //  - render pipeline (lights, shadows, MSAA, SSAO/SSR, env/probes, post): full RenderSystem reinit, as the settings
    //    dropdown does;
    //  - mesh textures (base mip, compression, anisotropy are read at load): re-uploaded in place from the bin.
    static constexpr int kPresetCount = 5;
    static constexpr const char* kPresetNames[kPresetCount] = { "VeryLow", "Low", "Medium", "High", "Ultra" };

    static void ApplyPresetLive(int preset, RenderSystem* renderSys) {
        const auto start = std::chrono::steady_clock::now();
        RenderSettings::instance().setPreset(static_cast<QualityPreset>(preset));
        const size_t meshes = AssetManager::instance().reloadLoaded<MeshBuffer>();
        renderSys->needsReinit = true;
        Debug::Info("DebugKeys") << "Quality preset -> " << kPresetNames[preset] << " (" << meshes
            << " meshes' textures reloaded in "
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() << " ms)\n";
    }

    // --- F7 and F8 sweeps (debug keys) ----------------------------------------------------------------------------
    // The same frozen frame captured once per quality preset (F7, Render/<timestamp>_<preset>.png) or per anti-aliasing
    // technique (F8, Render/<timestamp>_aa_<technique>.png). After each change the frame is only captured once the
    // reflection probes are recaptured at the new settings (RenderSystem::IsEnvironmentSettled), and never before
    // kSettledSweepMinFrames: the reinit, the first passes, and temporal anti-aliasing, which starts from nothing and
    // averages some thirty frames. A probe set that doesn't settle is captured anyway after kSettledSweepMaxFrames, with a
    // warning. Every graphics setting (not just the one swept: also the ones tuned on top of a preset) and the freeze
    // state are put back afterwards.
    enum class SettledSweep { Presets, AntiAliasing };
    static constexpr int kSettledSweepMinFrames = 40;
    static constexpr int kSettledSweepMaxFrames = 600;
    static constexpr int kAntiAliasingCount = static_cast<int>(AntiAliasing::MSAA8x) + 1;
    static constexpr const char* kAntiAliasingNames[kAntiAliasingCount] = { "off", "fxaa", "taa", "msaa2x", "msaa4x", "msaa8x" };

    SettledSweep settledSweep = SettledSweep::Presets;
    int settledSweepIndex = -1;    // value being captured; -1 = not sweeping
    int settledSweepWait = 0;      // frames rendered since it was applied
    bool settledSweepCaptureNow = false;
    std::string settledSweepRestore;   // RenderSettings::snapshot() from before the sweep
    bool settledSweepRestoreFreeze = false;
    std::string settledSweepBase;      // of the file names

    bool SweepRunning() const { return upscaleSweepFrame >= 0 || settledSweepIndex >= 0; }

    const char* SettledSweepKey() const { return settledSweep == SettledSweep::Presets ? "F7" : "F8"; }
    int SettledSweepCount() const { return settledSweep == SettledSweep::Presets ? kPresetCount : kAntiAliasingCount; }
    const char* SettledSweepName() const
    {
        return settledSweep == SettledSweep::Presets ? kPresetNames[settledSweepIndex] : kAntiAliasingNames[settledSweepIndex];
    }

    void ApplySettledSweepValue(RenderSystem* renderSys) {
        settledSweepWait = 0;
        if (settledSweep == SettledSweep::Presets) {
            ApplyPresetLive(settledSweepIndex, renderSys);
        }
        else {   // RenderSystem reinits by itself if the sample count changes
            RenderSettings::instance().setAntiAliasing(static_cast<AntiAliasing>(settledSweepIndex));
            Debug::Info("DebugKeys") << "Anti-aliasing -> " << SettledSweepName() << "\n";
        }
    }

    void StartSettledSweep(SettledSweep what, RenderSystem* renderSys) {
        settledSweep = what;
        settledSweepRestore = RenderSettings::instance().snapshot();
        settledSweepRestoreFreeze = SceneFreeze::Active();
        settledSweepBase = RenderSystem::DumpTimestamp() + (what == SettledSweep::Presets ? "_" : "_aa_");
        SceneFreeze::Set(true);
        settledSweepIndex = 0;
        settledSweepCaptureNow = false;
        Debug::Info("DebugKeys") << SettledSweepKey() << ": capturing every "
            << (what == SettledSweep::Presets ? "quality preset" : "anti-aliasing technique") << "\n";
        ApplySettledSweepValue(renderSys);
    }

    // Before the frame renders: the capture request, once the current value has settled.
    void PrepareSettledSweepFrame(RenderSystem* renderSys) {
        if (settledSweepIndex < 0 || !settledSweepCaptureNow) return;
        renderSys->RequestFinalFrameDump(settledSweepBase + SettledSweepName());
    }

    // After the frame rendered: next value once this one was captured, or whether the next frame can be the capture.
    void FinishSettledSweepFrame(RenderSystem* renderSys) {
        if (settledSweepIndex < 0) return;
        if (settledSweepCaptureNow) {
            settledSweepCaptureNow = false;
            if (++settledSweepIndex >= SettledSweepCount()) { EndSettledSweep(renderSys); return; }
            ApplySettledSweepValue(renderSys);
            return;
        }
        ++settledSweepWait;
        if (settledSweepWait < kSettledSweepMinFrames) return;
        if (renderSys->IsEnvironmentSettled()) {
            settledSweepCaptureNow = true;
        }
        else if (settledSweepWait >= kSettledSweepMaxFrames) {
            Debug::Warning("DebugKeys") << SettledSweepKey() << ": " << SettledSweepName() << ": reflection probes still not "
                "settled after " << settledSweepWait << " frames, capturing anyway\n";
            settledSweepCaptureNow = true;
        }
    }

    void EndSettledSweep(RenderSystem* renderSys) {
        if (settledSweepIndex < 0) return;
        settledSweepIndex = -1;
        settledSweepCaptureNow = false;
        if (!RenderSettings::instance().restoreSnapshot(settledSweepRestore))
            Debug::Error("DebugKeys") << SettledSweepKey() << ": couldn't restore the graphics settings from before the sweep\n";
        SceneFreeze::Set(settledSweepRestoreFreeze);
        if (renderSys && settledSweep == SettledSweep::Presets) {
            AssetManager::instance().reloadLoaded<MeshBuffer>();
            renderSys->needsReinit = true;
        }
        Debug::Info("DebugKeys") << SettledSweepKey() << ": done, Render/" << settledSweepBase << "*.png\n";
    }

    // Player names aren't in the game state blob GameState_To_ECSWorld reads: copied from the logic, only when they change.
    void SyncPlayerNames() {
        IGameLogic* logic = GetGameLogic();
        if (!logic) return;
        const int version = logic->GetPlayerNamesVersion();
        if (version == playerNamesVersion) return;
        playerNamesVersion = version;   // read before the names: a change in between is just copied again next frame

        const std::map<int, std::string> names = logic->GetPlayerNames();
        auto query = world.GetEntityManager().CreateQuery<Playable>();
        for (auto [entity, play] : query) {
            auto it = names.find(play->playerId);
            play->name = it != names.end() ? it->second : std::string();
        }
    }

public:

    virtual void InitECSRenderer(const GameStateBlob& state, AppWindow* window) = 0;

    virtual void GameState_To_ECSWorld(const GameStateBlob& state) = 0;

    // Public access to this renderer's EntityManager. AudioSourceComponent,
    // UIImage, MeshComponent etc. all live here (registered in Init() below),
    // not in the logic world — see Client::GetRendererEntityManager().
    EntityManager& GetEntityManager() { return world.GetEntityManager(); }

    // The game's part of the load plan. By default InitECSRenderer() as one step; a scene with a long setup overrides
    // this to cut it into several (labels are shown to the player: generic, no asset names). Runs between the engine's
    // own steps below: after the world's base components exist, before the render systems are created.
    virtual void BuildECSLoadPlan(LoadPlan& plan, const GameStateBlob& state, AppWindow* window) {
        auto initial = std::make_shared<GameStateBlob>(state);
        plan.Add(GetLoadingScreenStyle().sceneBuildLabel, 1.0f, [this, initial, window]() { InitECSRenderer(*initial, window); });
    }

    void BuildLoadPlan(LoadPlan& plan, const GameStateBlob& state, AppWindow* window) override {
        const LoadingScreenStyle style = GetLoadingScreenStyle();
        plan.Add(style.sceneSetupLabel, 0.1f, [this]() { InitWorldBase(); });
        BuildECSLoadPlan(plan, state, window);
        plan.Add(style.renderSetupLabel, 0.5f, [this, window]() { InitRenderSystems(window); });
        plan.Add(style.interfaceSetupLabel, 0.1f, [this, window]() { InitInterface(window); });
    }

    // Everything at once (the same steps back to back), for callers that don't go through the render loop's plan.
    void Init(const GameStateBlob& state, AppWindow* window) override {
        LoadPlan plan;
        BuildLoadPlan(plan, state, window);
        while (!plan.Done()) {
            plan.Run(std::chrono::hours(1));
            if (!plan.Done()) std::this_thread::yield();   // a polled step is waiting on a worker
        }
    }

    // Polled step that waits for the mesh prefetch the client's activation started (AssetManager::prefetch) without
    // blocking: loadAsset on a mesh still being prefetched would wait for the worker inside the render thread, with
    // no window events pumped. Put it before the steps that create those meshes.
    static void AddPrefetchWait(LoadPlan& plan, std::string label, float weight) {
        auto most = std::make_shared<size_t>(0);
        plan.AddPolled(std::move(label), weight, [most]() -> float {
            const size_t left = AssetManager::instance().prefetchesInFlight();
            if (left == 0) return 1.0f;
            *most = std::max(*most, left);
            return 1.0f - float(left) / float(*most);
        });
    }

private:
    void InitWorldBase() {
        world.Reset();
        hasLastRenderTime = false;
        playerNamesVersion = -1;
        stateApplied = false;
        EndUpscaleSweep();   // scene rebuilt mid-sweep: settings back as they were
        EndSettledSweep(nullptr);   // (the new scene loads its textures with the restored settings)

        world.GetEntityManager().RegisterComponentType<Transform>();
        world.GetEntityManager().RegisterComponentType<Playable>();
        world.GetEntityManager().RegisterComponentType<MeshComponent>();
        world.GetEntityManager().RegisterComponentType<Camera>();

        world.GetEntityManager().RegisterComponentType<UIElement>();
        world.GetEntityManager().RegisterComponentType<UIButton>();
        world.GetEntityManager().RegisterComponentType<UIImage>();
        world.GetEntityManager().RegisterComponentType<UIText>();
        world.GetEntityManager().RegisterComponentType<UITextField>();
		world.GetEntityManager().RegisterComponentType<UISlider>();
		world.GetEntityManager().RegisterComponentType<UIDropdown>();
		UIScroll::Register(world.GetEntityManager());
        world.GetEntityManager().RegisterComponentType<WorldText>();

        world.GetEntityManager().RegisterComponentType<DirectionalLightComponent>();
        world.GetEntityManager().RegisterComponentType<PointLightComponent>();
        world.GetEntityManager().RegisterComponentType<PointLightGroupComponent>();
        world.GetEntityManager().RegisterComponentType<EnvironmentSkyComponent>();
        world.GetEntityManager().RegisterComponentType<PostProcessComponent>();
        world.GetEntityManager().RegisterComponentType<DecalComponent>();
        world.GetEntityManager().RegisterComponentType<VolumetricFogComponent>();
        world.GetEntityManager().RegisterComponentType<ReflectionProbeComponent>();

        world.GetEntityManager().RegisterComponentType<AudioSourceComponent>();
        world.GetEntityManager().RegisterComponentType<AudioListenerComponent>();

        world.GetEntityManager().RegisterComponentType<ParticleEmitterComponent>();
        // Skeletons, animators, IK and sprites (Animation/, Render/Sprites/).
        AnimationSystem::RegisterComponents(world.GetEntityManager());

        DebugOverlay::Register(world.GetEntityManager());

        world.AddSystem(std::make_unique<DestroyingSystem>());
    }

    void InitRenderSystems(AppWindow* window) {
        // Built after InitECSRenderer so it draws over whatever the scene added.
        DebugOverlay::Build(world.GetEntityManager());
        world.AddSystem(std::make_unique<DebugOverlaySystem>());

        // Before the camera: a camera that hangs from an animated bone follows it this frame.
        world.AddSystem(std::make_unique<AnimationSystem>());
        world.AddSystem(std::make_unique<CameraSystem>());
        world.AddSystem(std::make_unique<ParticleSystem>());
        world.AddSystem(std::make_unique<RenderSystem>());
        world.AddSystem(std::make_unique<WorldTextRenderSystem>());   // over the 3D frame, under the UI
        world.AddSystem(std::make_unique<UIRenderSystem>(1920,1080));

        AudioManager::SetEntityManager(&world.GetEntityManager());

        ParticleSystem* particleSys = world.GetSystem<ParticleSystem>();
        particleSys->Init();

        RenderSystem* renderSys = world.GetSystem<RenderSystem>();
        int renderW, renderH;
        RenderSettings::instance().computeRenderSize(window->getWidth(), window->getHeight(), renderW, renderH);
        renderSys->Init(renderW, renderH, window->getWidth(), window->getHeight());
        renderSys->SetParticleSystem(particleSys);


        UIRenderSystem* uir = world.GetSystem<UIRenderSystem>();
        world.GetSystem<WorldTextRenderSystem>()->SetFontManager(uir->GetFontManager());
    }

    void InitInterface(AppWindow* window) {
        UIRenderSystem* uir = world.GetSystem<UIRenderSystem>();
        world.AddSystem(std::make_unique<UIUpdateSystem>(1920, 1080, window->getWindow(), uir->GetFontManager()));

        LoadDefaultUIFont(uir);

        rhi::D().LogMemory("World set up");
    }

public:

    // Destroys every component in this world, dropping AssetManager ref-counts and GPU resources; must run on the render thread and takes the same EntityManager mutex as Render().
    void ReleaseECSAssets() override {
        world.GetEntityManager().acquireMutex();
        rhi::Device& d = rhi::D();
        // Nothing of this world may stay bound while its textures/buffers/programs are deleted (see the OpenGL
        // backend's ResetBindings).
        d.ResetBindings();
        d.LogMemory("World teardown, before");
        // GPU idle before and after the mass delete: no queued frame still references what is deleted, and the driver
        // has retired the deletions before the next world draws. The Radeon 520 (driver 21.19) crashed inside the
        // driver in the next world's first draw after a match was torn down (use-after-free-looking write address).
        d.Finish();
        world.Reset();
        d.Finish();
        d.LogMemory("World teardown, after");
        d.LogErrors("World teardown");
        world.GetEntityManager().releaseMutex();
    }

    void Render(const GameStateBlob& state, AppWindow* window) override {
        // Held for the whole frame: any other thread that reaches this world takes it too. (Not the audio thread any more:
        // it gets the frame's sounds through AudioManager::PublishFrame at the end.)
        EntityManager& em = world.GetEntityManager();
        em.acquireMutex();

        // Debug keys: only when launched with --debug, and the plain F keys only without Ctrl/Alt held, which are
        // left for the combinations (Utils/DebugKeys.hpp).
        const bool debugKeys = DebugKeys::Enabled();

        // F9: freeze / unfreeze the scene, see Utils/SceneFreeze.hpp.
        if (DebugKeys::Tapped(GLFW_KEY_F9)) {
            SceneFreeze::Toggle();
            Debug::Info("SceneFreeze") << (SceneFreeze::Active() ? "Scene frozen\n" : "Scene running\n");
        }

        if (!SceneFreeze::Active() || !stateApplied) {
            GameState_To_ECSWorld(state);
            stateApplied = true;
        }
        SyncPlayerNames();

        RenderSystem* renderSys = world.GetSystem<RenderSystem>();

        // F12: dump this frame's image after every render pass plus all render targets to Render/<timestamp>/.
        if (DebugKeys::Tapped(GLFW_KEY_F12))
            renderSys->RequestDebugDump();
        // F11: only the final frame, without the HUD/UI, to Render/<timestamp>.png.
        if (DebugKeys::Tapped(GLFW_KEY_F11))
            renderSys->RequestFinalFrameDump();

        // F6: one capture per upscaler (StartUpscaleSweep). F7 and F8: one per quality preset and per
        // anti-aliasing technique (StartSettledSweep).
        // One sweep at a time, and F1..F5 wait for it to end.
        if (!SweepRunning() && DebugKeys::Tapped(GLFW_KEY_F6))
            StartUpscaleSweep(window);
        if (!SweepRunning() && DebugKeys::Tapped(GLFW_KEY_F7))
            StartSettledSweep(SettledSweep::Presets, renderSys);
        if (!SweepRunning() && DebugKeys::Tapped(GLFW_KEY_F8))
            StartSettledSweep(SettledSweep::AntiAliasing, renderSys);
        PrepareUpscaleSweepFrame(renderSys);
        PrepareSettledSweepFrame(renderSys);

        // F1..F5: quality preset Very low..Ultra, live (ApplyPresetLive).
        if (debugKeys && !SweepRunning()) {
            for (int i = 0; i < kPresetCount; ++i) {
                if (!DebugKeys::Tapped(GLFW_KEY_F1 + i)) continue;
                ApplyPresetLive(i, renderSys);
                break;
            }
        }

        // Checked every frame rather than on wasResized(): the render resolution setting can change without the
        // window doing so. Resize() is a no-op when nothing changed. The flag is still consumed so it doesn't linger.
        window->wasResized();
        {
            const int outW = window->getWidth();
            const int outH = window->getHeight();
            int renderW, renderH;
            RenderSettings::instance().computeRenderSize(outW, outH, renderW, renderH);
            if (renderW != renderSys->GetScreenWidth() || renderH != renderSys->GetScreenHeight()
                || outW != renderSys->GetOutputWidth() || outH != renderSys->GetOutputHeight())
                renderSys->Resize(renderW, renderH, outW, outH);
        }

        auto activeCamera = em.CreateQuery<Camera, Transform>();

        for (auto [entity, camera, transform] : activeCamera) {
            if (window->getHeight() > 0)
                camera->updateAspectRatio(static_cast<float>(window->getWidth()) / window->getHeight());
            break; // Only one camera supported for now
        }

        UIRenderSystem* ui_system = world.GetSystem<UIRenderSystem>();
        ui_system->UpdateScreenSize(window->getLogicalWidth(), window->getLogicalHeight());

        UIUpdateSystem* ui_update = world.GetSystem<UIUpdateSystem>();
        ui_update->UpdateScreenSize(window->getLogicalWidth(), window->getLogicalHeight());

        auto t1 = std::chrono::high_resolution_clock::now();
        // Minimized: keep game/audio systems advancing, skip only GPU drawing.
        world.Update(false, NextRenderDeltaTime(), window->isMinimized());
        FinishUpscaleSweepFrame(renderSys);
        FinishSettledSweepFrame(renderSys);

		for (auto& system : world.GetSystems()) {
			if (system.get()->requestRenderReinit) {
				system.get()->requestRenderReinit = false;
				renderSys->needsReinit = true;
			}
		}

        // The callback reads/writes BOTH worlds, so it runs under both mutexes, always taken in this order (renderer, then
        // logic; nothing takes them the other way round). Unlocked it raced the game tick and the network thread's
        // rollbacks, which create/destroy logic entities (activeEntities resized and component maps rehashed mid-query).
        if (renderDataTransferToLogicCallback) {
            IECSGameLogic* logic = dynamic_cast<IECSGameLogic*>(GetGameLogic());
            if (logic) {
                auto logicLock = logic->world.GetEntityManager().Lock();
                renderDataTransferToLogicCallback(logic, this);
            }
        }

        // This frame's sounds and listener to the audio thread, which no longer locks this world (OpenAL/AudioManager.hpp).
        AudioManager::PublishFrame(em);

        em.releaseMutex();

        auto t2 = std::chrono::high_resolution_clock::now();

        frameCount++;

        if (frameCount >= CurrentTargetFPS() * 25) {
            frameCount = 0;
        }
    }

};

#endif /* IGameRenderer_hpp */