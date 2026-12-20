#pragma once
#include <glm/glm.hpp>
#include "ecs/Events/ecs_iecs_event_handler.hpp"
#include "ecs/ecs_common.hpp"
#include "ecs/Collisions/BoxCollider2D.hpp"
#include "Events.hpp"
#include "Components.hpp"



class WarnTileHandler : public IEventHandler {
public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {
        auto ev = *reinterpret_cast<const WarnTileEventData*>(event.data);
        auto query = world.GetEntityManager().CreateQuery<TileID>();
        for (auto [entity, tileId] : query)
        {
            if (tileId->id == ev.tileId)
            {
                tileId->warning = true;
                break;
            }
        }
    }
};

class DestroyTileHandler : public IEventHandler {
    static const int MAP_SIZE = 5;
    static const int y_size = MAP_SIZE;
    static const int x_size = MAP_SIZE;

    // Tiles are 80 units wide, centred every 80 units (see InitECSLogic).
    static constexpr float TILE_HALF_SIZE = 40.0f;

    // Returns the neighbour cellId in the given direction, or -1 if out of bounds
    int NeighbourCell(int cellId, CellCardinalDirection dir)
    {
        int cx = cellId / y_size;
        int cy = cellId % y_size;
        switch (dir)
        {
        case CellCardinalDirection::Left:  cx--; break;
        case CellCardinalDirection::Right: cx++; break;
        case CellCardinalDirection::Down:  cy--; break;
        case CellCardinalDirection::Up:    cy++; break;
        default: break;
        }
        if (cx < 0 || cx >= x_size || cy < 0 || cy >= y_size) return -1;
        return cx * y_size + cy;
    }

    bool IsOverActiveTile(EntityManager& em, float posX, float posY)
    {
        auto tileQuery = em.CreateQuery<TileID, Transform>();
        for (auto [entity, tileId, transform] : tileQuery)
        {
            if (!tileId->active) continue;

            glm::vec3 p = transform->getPosition();
            if (posX >= p.x - TILE_HALF_SIZE && posX < p.x + TILE_HALF_SIZE &&
                posY >= p.y - TILE_HALF_SIZE && posY < p.y + TILE_HALF_SIZE)
                return true;
        }
        return false;
    }

public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {
        auto ev = *reinterpret_cast<const DestroyTileEventData*>(event.data);
        EntityManager& em = world.GetEntityManager();

        // Mark tile inactive - renderer and logic sync active flag via GameState_To_ECSWorld
        {
            auto query = em.CreateQuery<TileID>();
            for (auto [entity, tileId] : query)
            {
                if (tileId->id == ev.tileId)
                {
                    tileId->active = false;
                    break;
                }
            }
        }

        // Any ship no longer over an active tile falls into the void.
        if (isServer)
        {
            auto shipQuery = em.CreateQuery<Playable, SpaceShip, Transform>();
            for (auto [entity, play, ship, transform] : shipQuery)
            {
                if (!ship->isAlive) continue;

                glm::vec3 pos = transform->getPosition();
                if (IsOverActiveTile(em, pos.x, pos.y)) continue;

                EventEntry deathEvent;
                deathEvent.event.type = AsteroidEventMask::DEATH;
                DeathEventData deathData;
                deathData.playerId = play->playerId;
                std::memcpy(deathEvent.event.data, &deathData, sizeof(DeathEventData));
                deathEvent.event.len = sizeof(DeathEventData);
                world.GetEvents().push_back(deathEvent);
            }
        }
    }
};

class SpawnBulletHandler : public IEventHandler {
public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {
        const int BULLET_LIFETIME = 30;
        auto spawn_ev = *reinterpret_cast<const SpawnBulletEventData*>(event.data);

        Entity bulletEntity = world.GetEntityManager().CreateEntity();
        Transform* t = world.GetEntityManager().AddComponent<Transform>(bulletEntity, Transform{});
        t->setPosition(glm::vec3(spawn_ev.posX, spawn_ev.posY, 0.0f));
        world.GetEntityManager().AddComponent<ECSBullet>(bulletEntity,
            ECSBullet{ spawn_ev.bulletId, spawn_ev.velX, spawn_ev.velY, spawn_ev.ownerId, BULLET_LIFETIME });

        if (isServer) {
            BoxCollider2D* collider = world.GetEntityManager().AddComponent<BoxCollider2D>(
                bulletEntity, BoxCollider2D{ glm::vec2(1.0f, 1.0f) });
            collider->layer = CollisionLayer::BULLET;
            collider->collidesWith = CollisionLayer::PLAYER | CollisionLayer::WALL;
            collider->SetOnCollisionEnter([&world](Entity self, Entity other, const CollisionInfo& info) {
                Playable* p = world.GetEntityManager().GetComponent<Playable>(other);

                if (!p)
                {
                    // Only walls collide with bullets besides players. Announce it: clients have no colliders and
                    // would otherwise keep drawing this bullet through the wall.
                    ECSBullet* hitBullet = world.GetEntityManager().GetComponent<ECSBullet>(self);
                    if (hitBullet)
                    {
                        EventEntry hitEvent;
                        hitEvent.event.type = AsteroidEventMask::BULLET_HIT_WALL;
                        BulletHitWallEventData hitData;
                        hitData.bulletId = hitBullet->id;
                        std::memcpy(hitEvent.event.data, &hitData, sizeof(BulletHitWallEventData));
                        hitEvent.event.len = sizeof(BulletHitWallEventData);
                        world.GetEvents().push_back(hitEvent);
                    }
                    world.GetEntityManager().DestroyEntity(self);
                    return;
                }

                if (!p || p->playerId == world.GetEntityManager().GetComponent<ECSBullet>(self)->ownerId) {
                    return;
                }

                EntityManager& em = world.GetEntityManager();
                EventEntry eventEntry;
                eventEntry.event.type = AsteroidEventMask::BULLET_COLLIDES;
                BulletCollidesEventData data;
                ECSBullet* ecsb = em.GetComponent<ECSBullet>(self);
                Playable* play = em.GetComponent<Playable>(other);
                data.bulletId = ecsb->id;
                data.playerId = play->playerId;
                std::memcpy(eventEntry.event.data, &data, sizeof(BulletCollidesEventData));
                eventEntry.event.len = sizeof(BulletCollidesEventData);

                world.GetEvents().push_back(eventEntry);
                });
        }
    }
};

class BulletCollidesHandler : public IEventHandler {
public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {

        auto coll_ev = *reinterpret_cast<const BulletCollidesEventData*>(event.data);

        auto query2 = world.GetEntityManager().CreateQuery<Playable, SpaceShip>();

        for (auto [entity, play, ship] : query2) {

            if (play->playerId == coll_ev.playerId && ship->isAlive) {
                // A raised shield takes the hit and breaks (both sides: the event reaches clients too, so their
                // prediction drops it at the same frame); its cooldown, armed when it was raised, starts now.
                if (ship->shieldTicks > 0)
                {
                    ship->shieldTicks = 0;
                }
                // Otherwise it costs one hit, counted on both sides; GamePositionsDelta carries the result every tick, in
                // case a client didn't know about a shield. The server announces the death when none are left (health is
                // already 0 if two bullets land in the same tick: one death is enough).
                else if (ship->health > 0 && --ship->health == 0 && isServer)
                {
                    EventEntry deathEvent;
                    deathEvent.event.type = AsteroidEventMask::DEATH;
                    DeathEventData deathData;
                    deathData.playerId = play->playerId;
                    std::memcpy(deathEvent.event.data, &deathData, sizeof(DeathEventData));
                    deathEvent.event.len = sizeof(DeathEventData);
                    world.GetEvents().push_back(deathEvent);
                }
            }
        }

        auto query = world.GetEntityManager().CreateQuery<Transform, ECSBullet>();
        for (auto [entity, transform, ecsb] : query) {
            if (ecsb->id == coll_ev.bulletId) {
                world.GetEntityManager().DestroyEntity(entity);
            }
        }
    }
};

class BulletHitWallHandler : public IEventHandler {
public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {
        // The server already destroyed it in the collision callback, and by now the id may belong to a new bullet
        // spawned in this same batch: only clients act on it. Hit events precede that tick's spawns (CollisionSystem
        // runs before InputServerSystem), so on clients a reused id's new bullet doesn't exist yet either.
        if (isServer) return;

        auto ev = *reinterpret_cast<const BulletHitWallEventData*>(event.data);
        auto query = world.GetEntityManager().CreateQuery<ECSBullet>();
        for (auto [entity, ecsb] : query) {
            if (ecsb->id == ev.bulletId) {
                world.GetEntityManager().DestroyEntity(entity);
            }
        }
    }
};

class DeathHandler : public IEventHandler {
public:
    void Handle(const GameEventBlob& event, ECSWorld& world, bool isServer) override
    {
        auto death_ev = *reinterpret_cast<const DeathEventData*>(event.data);
        auto query = world.GetEntityManager().CreateQuery<Transform, Playable, SpaceShip>();
        for (auto [entity, transform, play, ship] : query) {
            if (play->playerId == death_ev.playerId) {
                ship->health = 0;
                ship->isAlive = false;
                if (isServer) {
                    auto col = world.GetEntityManager().GetComponent<BoxCollider2D>(entity);
                    if (col) {
                        col->isEnabled = false;
                    }
                }
				break;
            }
        }
    }
};