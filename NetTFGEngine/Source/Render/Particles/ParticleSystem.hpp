#ifndef PARTICLE_SYSTEM_HPP
#define PARTICLE_SYSTEM_HPP

#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include "ParticleEmitterComponent.hpp"
#include "Render/RenderIncludes.hpp"
#include <glm/glm.hpp>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

// ECS system: simulates ParticleEmitterComponents on the CPU, uploads live particles to a shared instance buffer, and issues one instanced draw call per batch (texture x blend mode). Draw() runs inside RenderSystem after ShadingPass but before BloomPass so emissive particles feed through bloom.
class ParticleSystem : public ISystem {
public:
    // Call once after the RHI device is ready.
    void Init();

    // Simulate all emitters and fill the staging buffers; must be called before Draw().
    void Update(EntityManager& entityManager,
        std::vector<EventEntry>& events,
        bool isServer,
        float deltaTime) override;

    // Upload staging data and draw the billboards over the HDR scene (RGBA16F + D32F), in a pass of its own; call from RenderSystem after ShadingPass. Order: distortion, alpha-blended, additive. Distortion batches refract a copy of the scene taken at the start of this call, so it must be finished.
    // fog, fogDistance: VolumetricFog::Volume() and MaxDistance(), already over `color`; null for none.
    void Draw(const glm::mat4& view, const glm::mat4& projection, rhi::Texture color, rhi::Texture depth,
        rhi::Texture fog = {}, float fogDistance = 0.0f);
    // Draw() has something to draw this frame.
    bool HasVisible() const
    {
        for (const auto& b : m_batches) if (!b.data.empty()) return true;
        return false;
    }

    ~ParticleSystem();

private:
    // Everything that forces a separate draw call: which sheet is bound, how it is combined, and which blend/shader is used.
    struct BatchKey {
        rhi::Texture tex;        // null = procedural disc
        int    alphaMode = 0;    // 0 procedural, else (FlipbookAlpha + 1)
        bool   additive = true;
        bool   distortion = false;

        bool operator==(const BatchKey& o) const {
            return tex == o.tex && alphaMode == o.alphaMode
                && additive == o.additive && distortion == o.distortion;
        }
    };
    struct Batch {
        BatchKey                 key;
        std::vector<GPUParticle> data;   // rebuilt every Update
        int                      first = 0; // index of its first particle in the frame's instance upload (set in Draw)
    };

    rhi::Pipeline m_blendPipe;      // colour sprites (procedural / flipbook), alpha-blended...
    rhi::Pipeline m_additivePipe;   // ...and additive
    rhi::Pipeline m_distPipe;       // screen-space distortion sprites
    rhi::Buffer m_cornerVBO;        // the quad's 6 corners + uv (vertex binding 0; binding 1 = one GPUParticle per instance)
    rhi::Texture m_white;           // bound by procedural batches, which don't sample it
    std::vector<GPUParticle> m_upload; // all batches back to back, uploaded in one go

    std::vector<Batch> m_batches;

    // Fixed-step simulation (see Update): the result is the same at any render frame rate, matching what stepping
    // once per frame gave at 240 FPS. The frame's real deltaTime feeds the accumulator; kMaxFrameDt caps catch-up
    // (at most 24 steps in one frame).
    static constexpr float kSimStep = 1.0f / 240.0f;
    static constexpr float kMaxFrameDt = 0.1f;
    float m_simAccum = 0.0f;

    // Sprite sheets requested by emitters, loaded lazily through the AssetManager. Null = load failed (emitter falls back to the procedural disc).
    std::unordered_map<std::string, rhi::Texture> m_textures;

    // Copy of the HDR scene used as the refraction source by distortion batches.
    rhi::Texture m_sceneTex;
    int    m_sceneW = 0, m_sceneH = 0;

    // RNG — seeded once and shared across emitters; mt19937 for quality/determinism, ready for a future worker thread.
    std::mt19937                          m_rng{ std::random_device{}() };
    std::uniform_real_distribution<float> m_dist{ 0.0f, 1.0f };

    float RandF() { return m_dist(m_rng); }

    // Returns a spawn-offset in emitter-local space (before scale is applied).
    glm::vec3 SampleSpawnPosition(const ParticleEmitterComponent& e);

    // Returns a normalised spawn direction.
    // outConeT is set to the normalised [0,1] distance from the cone axis
    // (0 = centre, 1 = edge); only meaningful for EmitterShape::Cone.
    glm::vec3 SampleSpawnVelocity(const ParticleEmitterComponent& e,
        const glm::vec3& emitterWorldDir,
        float& outConeT);

    void SpawnParticle(ParticleEmitterComponent& e,
        const glm::vec3& emitterWorldPos,
        const glm::vec3& emitterWorldDir,
        float uniformScale);

    // One fixed step (dt = kSimStep) of emission + physics.
    void StepEmitter(ParticleEmitterComponent& e,
        const glm::vec3& emitterWorldPos,
        const glm::vec3& emitterWorldDir,
        float uniformScale,
        float dt);

    // Once per frame, after the steps: live particles -> the emitter's batch staging buffer.
    void BuildStaging(ParticleEmitterComponent& e);

    // Initialise (or re-initialise) the pool and free-list to match
    // e.maxParticles. Safe to call multiple times.
    void EnsurePool(ParticleEmitterComponent& e);

    Batch& GetBatch(const BatchKey& key);
    rhi::Texture GetTexture(const std::string& name);
    // Copies the scene into m_sceneTex, (re)allocated when its size changed.
    void   CopySceneColor(rhi::Texture scene, int w, int h);

    void CreatePipelines();
};

#endif // PARTICLE_SYSTEM_HPP
