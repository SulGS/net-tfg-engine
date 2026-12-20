#pragma once

#include <memory>
#include <vector>
#include <glm/glm.hpp>

#include "ecs/ecs_common.hpp"
#include "Render/MeshComponent.hpp"
#include "Render/Material.hpp"
#include "Render/Mesh.hpp"

// ---- Laser shot + charge-up visuals ---- Volumetric glows raymarched inside a UNIT SPHERE canvas (charge.glb), drawn
// additively; the entity scale stretches it into a long ellipsoid (bolt) or a sphere (orb). See glow_volume.vert.
inline constexpr const char* GLOW_VOLUME_MESH = "charge.glb";

// Bolt canvas: local +X = flight direction. The head sits ~0.7 ahead of the bullet position (on its 2x2 box) and the
// tail trails ~7 units, a bit more than a bullet's 5 units per tick, so the streak always covers the last tick's travel.
inline const glm::vec3 LASER_BOLT_SCALE(7.0f, 1.7f, 1.7f);

// Light a bolt casts on what it flies over; one of the few point lights, so it does the visible work. At ~4 above
// the tiles: floor right under it ~3x albedo, ~10 units away ~0.4x, nothing beyond the radius.
inline constexpr float LASER_BOLT_LIGHT_INTENSITY = 150.0f;
inline constexpr float LASER_BOLT_LIGHT_RADIUS = 40.0f;
inline const glm::vec3 LASER_BOLT_LIGHT_COLOR(1.0f, 0.6f, 0.2f);

// Charge orb canvas radius (the visible glow is smaller). Its distance ahead of the ship is SHIP_MUZZLE_OFFSET
// (Components.hpp), shared with InputServerSystem so the bolt starts where the orb was.
inline constexpr float CHARGE_ORB_RADIUS = 4.2f;

// Adds the bolt's point light (follows the Transform; BulletRenderSystem scales intensity by age/fade, so it starts at 0).
// No shadows on purpose: shadow cube-map slots are few (8) and expensive, and PointLightComponent casts them by default.
inline PointLightComponent* AddLaserBoltLight(EntityManager& em, Entity bullet)
{
    PointLightComponent* light =
        em.AddComponent<PointLightComponent>(bullet, PointLightComponent{});
    light->color = LASER_BOLT_LIGHT_COLOR;
    light->intensity = 0.0f;
    light->radius = LASER_BOLT_LIGHT_RADIUS;
    light->castShadows = false;
    return light;
}

// ---- Laser shield (laser_shield.frag) ---- Same glow canvas, scaled to a sphere around the ship: the shell sits at 0.82 of
// it, ~4.3 units, just clear of the hull (collider half-extents 1.8 x 2.5) and of the charge orb at the muzzle. Cyan/blue,
// so it never reads as the red walls or the orange bolts.
inline constexpr float SHIELD_RADIUS = 5.2f;
inline const glm::vec3 SHIELD_COLOR(0.12f, 0.55f, 1.0f);
inline const glm::vec3 SHIELD_HOT_COLOR(0.65f, 0.92f, 1.0f);

// Its light on the floor/ship; no shadows (few, expensive cube-map slots; see AddLaserBoltLight).
inline constexpr float SHIELD_LIGHT_INTENSITY = 60.0f;
inline constexpr float SHIELD_LIGHT_RADIUS = 22.0f;

// ---- Glow mesh pool ---- Bolts, charge orbs and shields come and go all match long. Building one meant a Material
// (two ShaderLoader cache lookups, glGetUniformLocation) and a Mesh (AssetManager lookup) on the render thread at the
// very frame of the shot; now the finished Mesh goes back to this pool when its entity is destroyed and the next shot
// reuses it, only changing its seed. Filled during the load (PrewarmGlowMeshPool) and destroyed with the world, so
// nothing outlives the scene. Per-frame uniforms (age, fade, progress, power...) are pushed every frame by
// BulletRenderSystem / ChargingBulletRenderSystem / ShieldRenderSystem before RenderSystem draws, so a reused Material
// never shows its previous owner's values.
enum class GlowKind : int { Bolt = 0, Orb, Shield, Count };

class GlowMeshPool : public IComponent {
public:
    std::vector<std::unique_ptr<Mesh>> idle[static_cast<int>(GlowKind::Count)];
};

inline GlowMeshPool* FindGlowMeshPool(EntityManager& em)
{
    auto q = em.CreateQuery<GlowMeshPool>();
    for (auto [e, pool] : q) return pool;
    return nullptr;
}

// A fresh Mesh of that kind with its constant uniforms. Colours are light ADDED to the scene, not a surface colour.
inline Mesh* MakeGlowMesh(GlowKind kind)
{
    std::shared_ptr<Material> mat;
    switch (kind) {
    case GlowKind::Bolt:
        mat = std::make_shared<Material>("glow_volume.vert", "laser_bolt.frag");
        mat->setVec3("uColor", glm::vec3(1.0f, 0.55f, 0.08f));
        mat->setVec3("uHotColor", glm::vec3(1.0f, 0.92f, 0.6f));
        mat->setFloat("uGlowStrength", 1.8f);
        mat->setFloat("uCoreStrength", 3.2f);
        break;
    case GlowKind::Orb:
        mat = std::make_shared<Material>("glow_volume.vert", "laser_charge.frag");
        mat->setVec3("uColor", glm::vec3(1.0f, 0.55f, 0.08f));
        mat->setVec3("uHotColor", glm::vec3(1.0f, 0.92f, 0.6f));
        mat->setFloat("uGlowStrength", 1.8f);
        mat->setFloat("uCoreStrength", 3.2f);
        break;
    default:
        mat = std::make_shared<Material>("glow_volume.vert", "laser_shield.frag");
        mat->setVec3("uColor", SHIELD_COLOR);
        mat->setVec3("uHotColor", SHIELD_HOT_COLOR);
        mat->setFloat("uGlowStrength", 1.4f);
        mat->setFloat("uCoreStrength", 2.4f);
        break;
    }
    return new Mesh(GLOW_VOLUME_MESH, mat);
}

// Creates the pool entity and fills it: enough for every bullet slot and one orb and shield per player.
inline void PrewarmGlowMeshPool(EntityManager& em, int bolts, int orbs, int shields)
{
    GlowMeshPool* pool = FindGlowMeshPool(em);
    if (!pool) pool = em.AddComponent<GlowMeshPool>(em.CreateEntity(), GlowMeshPool{});
    const int counts[] = { bolts, orbs, shields };
    for (int k = 0; k < static_cast<int>(GlowKind::Count); ++k)
        while (static_cast<int>(pool->idle[k].size()) < counts[k])
            pool->idle[k].emplace_back(MakeGlowMesh(static_cast<GlowKind>(k)));
}

// Adds a glow MeshComponent to `entity`, from the pool when it has one. `seed` desyncs the noise between instances.
inline MeshComponent* AddGlowMesh(EntityManager& em, Entity entity, GlowKind kind, float seed)
{
    Mesh* mesh = nullptr;
    if (GlowMeshPool* pool = FindGlowMeshPool(em)) {
        auto& idle = pool->idle[static_cast<int>(kind)];
        if (!idle.empty()) {
            mesh = idle.back().release();
            idle.pop_back();
        }
    }
    if (!mesh) mesh = MakeGlowMesh(kind);
    if (Material* mat = mesh->getMaterial()) mat->setFloat("uSeed", seed);

    MeshComponent* mc = em.AddComponent<MeshComponent>(entity, MeshComponent(mesh));
    mc->castShadows = false;
    mc->additive = true;
    return mc;
}

// Takes the glow Mesh back from an entity about to be destroyed (call right before DestroyEntity). The MeshComponent
// is left with no mesh, which every pass skips, for the frame until the destroy is flushed.
inline void RecycleGlowMesh(EntityManager& em, Entity entity, GlowKind kind)
{
    MeshComponent* mc = em.GetComponent<MeshComponent>(entity);
    if (!mc || !mc->mesh) return;
    GlowMeshPool* pool = FindGlowMeshPool(em);
    if (!pool) return;   // no pool: the mesh just goes with the entity
    pool->idle[static_cast<int>(kind)].push_back(std::move(mc->mesh));
}

// Adds the bolt mesh to a bullet (own age/fade uniforms, see BulletRenderSystem).
inline MeshComponent* AddLaserBoltMesh(EntityManager& em, Entity bullet, int bulletId)
{
    return AddGlowMesh(em, bullet, GlowKind::Bolt, bulletId * 2.7f);
}

// Same for the charge-up orb of a ship (seed = its player id).
inline MeshComponent* AddChargeOrbMesh(EntityManager& em, Entity orb, int playerId)
{
    return AddGlowMesh(em, orb, GlowKind::Orb, playerId * 3.1f);
}

inline MeshComponent* AddShieldMesh(EntityManager& em, Entity shield, int playerId)
{
    return AddGlowMesh(em, shield, GlowKind::Shield, playerId * 4.3f);
}

inline PointLightComponent* AddShieldLight(EntityManager& em, Entity shield)
{
    PointLightComponent* light = em.AddComponent<PointLightComponent>(shield, PointLightComponent{});
    light->color = SHIELD_COLOR;
    light->intensity = 0.0f;
    light->radius = SHIELD_LIGHT_RADIUS;
    light->castShadows = false;
    return light;
}

// ---- Laser wall / spoke beams ---- Colours shared by the beam material (laser_wall.frag, set in CreateLaserWalls)
// and the light the beam casts (LaserWallRenderSystem), so both always agree.
inline const glm::vec3 LASER_WALL_BEAM_COLOR(1.0f, 0.07f, 0.04f);   // halo, normal state
inline const glm::vec3 LASER_WALL_WARN_COLOR(1.0f, 0.5f, 0.04f);    // halo, warning (amber stutter) state
inline const glm::vec3 LASER_WALL_HOT_COLOR(1.0f, 0.7f, 0.55f);     // filament / energise flash

// Light a beam casts on the tiles, pillars and ships around it, meant to read as ONE even strip of light along the
// whole beam: a row of point lights spaced so their sum is flat. With 6 per 40-unit beam (6.7 apart, the same step
// across the pillar into the next beam) about 6 above the tiles, the floor beside the beam varies under 5% along it;
// at beam height (4 above the tiles) the same row would ripple ~25%, hence the lift. Forward+ keeps the cost per pixel
// to the few lights that reach it. Lights of a beam that is down have intensity 0 and are not sent to the GPU.
inline constexpr int   LASER_WALL_LIGHTS_PER_BEAM = 6;
inline constexpr float LASER_WALL_BEAM_HALF_LENGTH = 20.0f;  // laser_beam.glb is +-1 along Z, scaled x20
inline constexpr float LASER_WALL_LIGHT_LIFT = 2.0f;         // above the beam axis (z = 0, tiles at -4)
inline constexpr float LASER_WALL_LIGHT_RADIUS = 18.0f;
inline constexpr float LASER_WALL_LIGHT_INTENSITY = 60.0f;   // per light, beam fully energised
inline constexpr float LASER_WALL_LIGHT_FLASH = 1.5f;        // hot colour added at the energise flash (x flash 0..1)

// The switched-off light row of one beam (unit axis along it), as offsets from the beam centre. One component on the
// beam entity, not one entity per light: every ECS query scans all entities, and 1320 light entities (220 beams x 6)
// made every system slower each frame.
inline PointLightGroupComponent MakeLaserWallLights(const glm::vec3& axis)
{
    PointLightGroupComponent lights;
    lights.offsets.reserve(LASER_WALL_LIGHTS_PER_BEAM);
    const float step = 2.0f * LASER_WALL_BEAM_HALF_LENGTH / LASER_WALL_LIGHTS_PER_BEAM;
    for (int k = 0; k < LASER_WALL_LIGHTS_PER_BEAM; ++k)
    {
        const float along = -LASER_WALL_BEAM_HALF_LENGTH + (k + 0.5f) * step;
        lights.offsets.push_back(axis * along + glm::vec3(0.0f, 0.0f, LASER_WALL_LIGHT_LIFT));
    }
    lights.color = LASER_WALL_BEAM_COLOR;
    lights.intensity = 0.0f;   // LaserWallRenderSystem drives it
    lights.radius = LASER_WALL_LIGHT_RADIUS;
    return lights;
}
