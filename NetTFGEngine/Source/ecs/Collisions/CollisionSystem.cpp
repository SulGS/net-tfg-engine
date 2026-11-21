#include "CollisionSystem.hpp"
#include "CircleCollider2D.hpp"
#include "BoxCollider2D.hpp"
#include "SphereCollider3D.hpp"
#include "BoxCollider3D.hpp"
#include "CollisionHelpers.hpp"
#include <algorithm>

void CollisionSystem::Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) {
    currentCollisions.clear();
    currentTriggers.clear();

    // Members, not locals: their capacity is reused every tick instead of reallocated.
    colliders2D.clear();
    colliders3D.clear();
    transforms2D.clear();
    transforms3D.clear();

    auto query2D = entityManager.CreateQuery<CircleCollider2D, Transform>();
    for (auto [entity, collider, transform] : query2D) {
        if (!collider->isEnabled) continue;

        collider->transform = transform;

        colliders2D.push_back({entity, collider});
        transforms2D.push_back(transform);
    }

    auto query2DBox = entityManager.CreateQuery<BoxCollider2D, Transform>();
    for (auto [entity, collider, transform] : query2DBox) {
        if (!collider->isEnabled) continue;

        collider->transform = transform;

        colliders2D.push_back({entity, collider});
        transforms2D.push_back(transform);
    }
    
    auto query3D = entityManager.CreateQuery<SphereCollider3D, Transform>();
    for (auto [entity, collider, transform] : query3D) {
        if (!collider->isEnabled) continue;

        collider->transform = transform;

        colliders3D.push_back({entity, collider});
        transforms3D.push_back(transform);
    }

    auto query3DBox = entityManager.CreateQuery<BoxCollider3D, Transform>();
    for (auto [entity, collider, transform] : query3DBox) {
        if (!collider->isEnabled) continue;

        collider->transform = transform;

        colliders3D.push_back({entity, collider});
        transforms3D.push_back(transform);
    }
    
    // Broad phase (2D): sweep and prune along X with a Y overlap test. Every 2D narrow phase (circle/box, box/box) works
    // on the same axis-aligned bounds as GetMin/GetMax, so pairs whose bounds don't touch can never collide and are
    // skipped without a virtual call. Inclusive comparisons: box-box counts touching edges as a hit. Candidates are
    // then sorted by (i, j), the order of the old all-pairs loop, so the callbacks fire in exactly the same order (the
    // simulation must stay deterministic between client prediction and server). ~350 colliders (ships, bullets, walls):
    // from ~60k pairs per tick to the few hundred whose bounds overlap.
    {
        const size_t n = colliders2D.size();
        proxies2D.clear();
        proxies2D.reserve(n);
        for (size_t i = 0; i < n; i++) {
            const ICollider2D* c = static_cast<const ICollider2D*>(colliders2D[i].second);
            proxies2D.push_back({ c->GetMin(), c->GetMax(), static_cast<uint32_t>(i) });
        }
        std::sort(proxies2D.begin(), proxies2D.end(), [](const Proxy2D& a, const Proxy2D& b) {
            return a.mn.x < b.mn.x || (a.mn.x == b.mn.x && a.index < b.index);
        });

        candidatePairs.clear();
        for (size_t a = 0; a < proxies2D.size(); a++) {
            const Proxy2D& pa = proxies2D[a];
            for (size_t b = a + 1; b < proxies2D.size(); b++) {
                const Proxy2D& pb = proxies2D[b];
                if (pb.mn.x > pa.mx.x) break;   // sorted by min x: nothing further can overlap pa on X
                if (pb.mx.y < pa.mn.y || pb.mn.y > pa.mx.y) continue;
                candidatePairs.push_back(pa.index < pb.index
                    ? std::make_pair(pa.index, pb.index) : std::make_pair(pb.index, pa.index));
            }
        }
        std::sort(candidatePairs.begin(), candidatePairs.end());

        for (const auto& [i, j] : candidatePairs) {
            auto [entityA, colliderA] = colliders2D[i];
            auto [entityB, colliderB] = colliders2D[j];

            if (!colliderA->CanCollideWith(colliderB->layer) ||
                !colliderB->CanCollideWith(colliderA->layer)) {
                continue;
            }

            CheckCollision(entityA, colliderA, transforms2D[i],
                          entityB, colliderB, transforms2D[j]);
        }
    }

    for (size_t i = 0; i < colliders3D.size(); i++) {
        auto [entityA, colliderA] = colliders3D[i];

        for (size_t j = i + 1; j < colliders3D.size(); j++) {
            auto [entityB, colliderB] = colliders3D[j];

            if (!colliderA->CanCollideWith(colliderB->layer) ||
                !colliderB->CanCollideWith(colliderA->layer)) {
                continue;
            }

            CheckCollision(entityA, colliderA, transforms3D[i],
                          entityB, colliderB, transforms3D[j]);
        }
    }
    
    for (const auto& pair : previousCollisions) {
        if (currentCollisions.find(pair) == currentCollisions.end()) {
            // Collision ended
            ICollider* colliderA = entityManager.GetComponent<ICollider>(pair.first);
            ICollider* colliderB = entityManager.GetComponent<ICollider>(pair.second);
            
            if (colliderA && colliderB) {
                InvokeCollisionExit(pair.first, pair.second, colliderA, colliderB);
            }
        }
    }
    
    for (const auto& pair : previousTriggers) {
        if (currentTriggers.find(pair) == currentTriggers.end()) {
            // Trigger ended
            ICollider* colliderA = entityManager.GetComponent<ICollider>(pair.first);
            ICollider* colliderB = entityManager.GetComponent<ICollider>(pair.second);
            
            if (colliderA && colliderB) {
                InvokeTriggerExit(pair.first, pair.second, colliderA, colliderB);
            }
        }
    }
    
    previousCollisions = currentCollisions;
    previousTriggers = currentTriggers;
}

void CollisionSystem::CheckCollision(Entity entityA, ICollider* colliderA, Transform* transformA,
                                     Entity entityB, ICollider* colliderB, Transform* transformB) {
    CollisionInfo info;
    info.otherEntity = entityB;

    if (!colliderA->CheckCollision(colliderB, info)) {
        return;
    }

    auto pair = MakePair(entityA, entityB);
    bool isNewCollision = (previousCollisions.find(pair) == previousCollisions.end() &&
                           previousTriggers.find(pair) == previousTriggers.end());

    if (colliderA->isTrigger || colliderB->isTrigger) {
        // Trigger collision
        currentTriggers.insert(pair);
        
        if (isNewCollision) {
            InvokeTriggerEnter(entityA, entityB, colliderA, colliderB);
        } else {
            InvokeTriggerStay(entityA, entityB, colliderA, colliderB);
        }
    } else {
        // Solid collision
        currentCollisions.insert(pair);
        
        if (isNewCollision) {
            InvokeCollisionEnter(entityA, entityB, colliderA, colliderB, info);
        } else {
            InvokeCollisionStay(entityA, entityB, colliderA, colliderB, info);
        }
    }
}

void CollisionSystem::InvokeCollisionEnter(Entity a, Entity b, ICollider* colliderA,
                                           ICollider* colliderB, const CollisionInfo& info) {
    if (colliderA->onCollisionEnter) {
        CollisionInfo infoA = info;
        infoA.otherEntity = b;
        colliderA->onCollisionEnter(a, b, infoA);
    }
    
    if (colliderB->onCollisionEnter) {
        CollisionInfo infoB = info;
        infoB.otherEntity = a;
        infoB.normal = -infoB.normal; // Flip normal for other collider
        colliderB->onCollisionEnter(b, a, infoB);
    }
}

void CollisionSystem::InvokeCollisionStay(Entity a, Entity b, ICollider* colliderA,
                                          ICollider* colliderB, const CollisionInfo& info) {
    if (colliderA->onCollisionStay) {
        CollisionInfo infoA = info;
        infoA.otherEntity = b;
        colliderA->onCollisionStay(a, b, infoA);
    }
    
    if (colliderB->onCollisionStay) {
        CollisionInfo infoB = info;
        infoB.otherEntity = a;
        infoB.normal = -infoB.normal;
        colliderB->onCollisionStay(b, a, infoB);
    }
}

void CollisionSystem::InvokeCollisionExit(Entity a, Entity b, ICollider* colliderA,
                                          ICollider* colliderB) {
    if (colliderA->onCollisionExit) {
        colliderA->onCollisionExit(a, b);
    }
    
    if (colliderB->onCollisionExit) {
        colliderB->onCollisionExit(b, a);
    }
}

void CollisionSystem::InvokeTriggerEnter(Entity a, Entity b, ICollider* colliderA,
                                         ICollider* colliderB) {
    if (colliderA->onTriggerEnter) {
        colliderA->onTriggerEnter(a, b);
    }
    
    if (colliderB->onTriggerEnter) {
        colliderB->onTriggerEnter(b, a);
    }
}

void CollisionSystem::InvokeTriggerStay(Entity a, Entity b, ICollider* colliderA,
                                        ICollider* colliderB) {
    if (colliderA->onTriggerStay) {
        colliderA->onTriggerStay(a, b);
    }
    
    if (colliderB->onTriggerStay) {
        colliderB->onTriggerStay(b, a);
    }
}

void CollisionSystem::InvokeTriggerExit(Entity a, Entity b, ICollider* colliderA,
                                        ICollider* colliderB) {
    if (colliderA->onTriggerExit) {
        colliderA->onTriggerExit(a, b);
    }
    
    if (colliderB->onTriggerExit) {
        colliderB->onTriggerExit(b, a);
    }
}

// Not yet using spatial partitioning; O(n) scan per query.
std::vector<Entity> CollisionSystem::QueryPoint2D(EntityManager& entityManager, const glm::vec2& point) {
    std::vector<Entity> result;
    
    auto query = entityManager.CreateQuery<ICollider2D, Transform>();
    for (auto [entity, collider, transform] : query) {
        if (!collider->isEnabled) continue;
        
        if (CollisionHelpers::PointInAABB2D(point, collider->GetMin(), collider->GetMax())) {
            // TODO: More precise check for non-box colliders
            result.push_back(entity);
        }
    }
    
    return result;
}

std::vector<Entity> CollisionSystem::QueryPoint3D(EntityManager& entityManager, const glm::vec3& point) {
    std::vector<Entity> result;
    
    auto query = entityManager.CreateQuery<ICollider3D, Transform>();
    for (auto [entity, collider, transform] : query) {
        if (!collider->isEnabled) continue;
        
        if (CollisionHelpers::PointInAABB3D(point, collider->GetMin(), collider->GetMax())) {
            // TODO: More precise check for non-box colliders
            result.push_back(entity);
        }
    }
    
    return result;
}

std::vector<Entity> CollisionSystem::QueryRegion2D(EntityManager& entityManager,
                                                    const glm::vec2& min, const glm::vec2& max) {
    std::vector<Entity> result;
    
    auto query = entityManager.CreateQuery<ICollider2D, Transform>();
    for (auto [entity, collider, transform] : query) {
        if (!collider->isEnabled) continue;
        
        if (CollisionHelpers::AABBOverlap2D(min, max, collider->GetMin(), collider->GetMax())) {
            result.push_back(entity);
        }
    }
    
    return result;
}

std::vector<Entity> CollisionSystem::QueryRegion3D(EntityManager& entityManager,
                                                    const glm::vec3& min, const glm::vec3& max) {
    std::vector<Entity> result;
    
    auto query = entityManager.CreateQuery<ICollider3D, Transform>();
    for (auto [entity, collider, transform] : query) {
        if (!collider->isEnabled) continue;
        
        if (CollisionHelpers::AABBOverlap3D(min, max, collider->GetMin(), collider->GetMax())) {
            result.push_back(entity);
        }
    }
    
    return result;
}

bool CollisionSystem::Raycast2D(EntityManager& entityManager, const glm::vec2& origin,
                                const glm::vec2& direction, float maxDistance,
                                Entity& hitEntity, glm::vec2& hitPoint) {
    // TODO: Implement proper 2D raycast
    return false;
}

bool CollisionSystem::Raycast3D(EntityManager& entityManager, const glm::vec3& origin,
                                const glm::vec3& direction, float maxDistance,
                                Entity& hitEntity, glm::vec3& hitPoint) {
    // TODO: Implement proper 3D raycast using helpers
    return false;
}