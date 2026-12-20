#pragma once

#include <cmath>
#include <glm/glm.hpp>

#include "ecs/ecs_common.hpp"
#include "Render/Particles/ParticleEmitterComponent.hpp"
#include "Render/Particles/ParticlePresets.hpp"
#include "../Components.hpp"

// Damage seen on the ship itself, from the replicated SpaceShip::health: dark smoke from two hits left, fire on top of it
// with the last one. Two emitters per ship, always there and switched on and off, so particles already in the air fade
// out on their own. Emitter scale is 1: sizes below are world units (a ship is ~3.6 long).

// Thicker, bigger and darker than the idle engine smoke, and on also while the ship moves, so the two don't get confused.
inline ParticleEmitterComponent MakeDamageSmoke()
{
    ParticleEmitterComponent e;
    e.enabled = false;
    e.emissionRate = 75.0f;        // enough to leave an unbroken trail at cruise speed (~56 units/s)
    e.startLifetime = 1.5f;
    e.lifetimeVariance = 0.4f;
    e.startSpeed = 0.8f;
    e.speedVariance = 0.5f;
    e.drag = 0.6f;
    e.gravityModifier = -0.9f;   // rises towards the top of the screen (gravity is world -Y)
    e.startSize = 1.2f;
    e.sizeVariance = 0.3f;
    e.endSize = 2.8f;
    ParticlePresets::SetColorRamp(e, {
        { 0.00f, glm::vec4(0.030f, 0.028f, 0.026f, 0.0f) },
        { 0.02f, glm::vec4(0.012f, 0.011f, 0.010f, 0.65f) },
        { 0.50f, glm::vec4(0.016f, 0.015f, 0.014f, 0.35f) },
        { 1.00f, glm::vec4(0.040f, 0.040f, 0.040f, 0.0f) },
    });
    e.shape = EmitterShape::Sphere;
    e.shapeRadius = 0.6f;
    e.maxParticles = 150;
    e.turbulenceStrength = 1.0f;
    e.additiveBlend = false;
    e.noiseAmount = 1.1f;
    e.spinSpeed = 0.7f;
    return e;
}

inline ParticleEmitterComponent MakeDamageFire()
{
    ParticleEmitterComponent e;
    e.enabled = false;
    e.emissionRate = 150.0f;
    e.emissionVariance = 40.0f;   // uneven: licks instead of a steady jet
    e.startLifetime = 0.5f;
    e.lifetimeVariance = 0.2f;
    e.startSpeed = 0.8f;
    e.speedVariance = 0.6f;
    e.gravityModifier = -1.2f;
    e.startSize = 0.95f;
    e.sizeVariance = 0.3f;
    e.endSize = 0.25f;
    ParticlePresets::SetColorRamp(e, {
        { 0.00f, glm::vec4(3.5f, 1.9f, 0.6f, 0.0f) },
        { 0.04f, glm::vec4(3.2f, 1.4f, 0.32f, 0.5f) },
        { 0.45f, glm::vec4(2.0f, 0.55f, 0.08f, 0.5f) },
        { 0.80f, glm::vec4(0.7f, 0.10f, 0.01f, 0.3f) },
        { 1.00f, glm::vec4(0.15f, 0.02f, 0.0f, 0.0f) },
    });
    e.shape = EmitterShape::Sphere;
    e.shapeRadius = 0.7f;
    e.maxParticles = 120;
    e.turbulenceStrength = 3.0f;
    e.additiveBlend = true;
    e.noiseAmount = 1.0f;
    e.spinSpeed = 2.0f;
    return e;
}

inline void CreateShipDamageEmitters(EntityManager& em, int playerId)
{
    for (const bool fire : { false, true })
    {
        Entity e = em.CreateEntity();
        em.AddComponent<Transform>(e, Transform{});
        em.AddComponent<ShipDamageEmitter>(e, ShipDamageEmitter{ playerId, fire });
        em.AddComponent<ParticleEmitterComponent>(e, fire ? MakeDamageFire() : MakeDamageSmoke());
    }
}

class ShipDamageRenderSystem : public ISystem
{
    static constexpr float BACK_OFFSET = 1.0f;   // behind the centre, towards the engines: the nose stays visible to aim
    static constexpr float HEIGHT = 1.0f;        // over the hull, so the ship doesn't hide it

public:
    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override
    {
        auto shipQuery = entityManager.CreateQuery<Transform, Playable, SpaceShip>();
        auto emitterQuery = entityManager.CreateQuery<Transform, ParticleEmitterComponent, ShipDamageEmitter>();

        for (auto [emitterEntity, emitterTransform, emitter, damage] : emitterQuery)
        {
            for (auto [shipEntity, shipTransform, play, ship] : shipQuery)
            {
                if (play->playerId != damage->playerId) continue;

                const float yaw = glm::radians(static_cast<float>(shipTransform->getRotation().z));
                emitterTransform->setPosition(shipTransform->getPosition()
                    + glm::vec3(-std::cos(yaw) * BACK_OFFSET, -std::sin(yaw) * BACK_OFFSET, HEIGHT));
                emitter->enabled = ship->isAlive && ship->health <= (damage->isFire ? SHIP_FIRE_HEALTH : SHIP_SMOKE_HEALTH);
                break;
            }
        }
    }
};
