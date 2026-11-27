#include "CollisionSystem.hpp"
#include "CircleCollider2D.hpp"
#include "BoxCollider2D.hpp"
#include "SphereCollider3D.hpp"
#include "BoxCollider3D.hpp"
#include "CollisionHelpers.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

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
    RaycastHit hit;
    if (!Raycast2D(entityManager, origin, direction, maxDistance, hit)) return false;
    hitEntity = hit.entity;
    hitPoint = glm::vec2(hit.point);
    return true;
}

bool CollisionSystem::Raycast3D(EntityManager& entityManager, const glm::vec3& origin,
                                const glm::vec3& direction, float maxDistance,
                                Entity& hitEntity, glm::vec3& hitPoint) {
    RaycastHit hit;
    if (!Raycast3D(entityManager, origin, direction, maxDistance, hit)) return false;
    hitEntity = hit.entity;
    hitPoint = hit.point;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// Lag compensation: history and rewound queries (see LagCompensation.hpp)
// ---------------------------------------------------------------------------------------------------------------------

namespace {

bool LayerInMask(CollisionLayer layer, CollisionLayer mask) {
    return (static_cast<uint32_t>(layer) & static_cast<uint32_t>(mask)) != 0;
}

// Calls fn(entity, collider, type, center, halfExtents, radius) for every collider of one dimension with a Transform.
// Same world-space shapes as the narrow phase: centre = position + offset, boxes axis-aligned (rotation ignored).
template <typename Fn>
void ForEachCollider(EntityManager& em, bool want3D, Fn&& fn) {
    if (!want3D) {
        auto circles = em.CreateQuery<CircleCollider2D, Transform>();
        for (auto [e, c, t] : circles) {
            const glm::vec3 p = t->getPosition();
            fn(e, static_cast<ICollider*>(c), int(COLLIDER_CIRCLE_2D),
               glm::vec3(p.x + c->offset.x, p.y + c->offset.y, 0.0f), glm::vec3(0.0f), c->radius);
        }
        auto boxes = em.CreateQuery<BoxCollider2D, Transform>();
        for (auto [e, c, t] : boxes) {
            const glm::vec3 p = t->getPosition();
            fn(e, static_cast<ICollider*>(c), int(COLLIDER_BOX_2D),
               glm::vec3(p.x + c->offset.x, p.y + c->offset.y, 0.0f), glm::vec3(c->size, 0.0f), 0.0f);
        }
    }
    else {
        auto spheres = em.CreateQuery<SphereCollider3D, Transform>();
        for (auto [e, c, t] : spheres) {
            fn(e, static_cast<ICollider*>(c), int(COLLIDER_SPHERE_3D),
               t->getPosition() + c->offset, glm::vec3(0.0f), c->radius);
        }
        auto boxes = em.CreateQuery<BoxCollider3D, Transform>();
        for (auto [e, c, t] : boxes) {
            fn(e, static_cast<ICollider*>(c), int(COLLIDER_BOX_3D),
               t->getPosition() + c->offset, c->size, 0.0f);
        }
    }
}

bool IsRound(int type) { return type == COLLIDER_CIRCLE_2D || type == COLLIDER_SPHERE_3D; }

// Ray (normalized dir) against a sphere, or a circle when everything has z = 0. t = 0 with a zero normal when it
// starts inside.
bool RayRound(const glm::vec3& o, const glm::vec3& d, const glm::vec3& c, float r, float& t, glm::vec3& n) {
    const glm::vec3 oc = o - c;
    const float cc = glm::dot(oc, oc) - r * r;
    if (cc <= 0.0f) { t = 0.0f; n = glm::vec3(0.0f); return true; }
    const float b = glm::dot(oc, d);
    if (b > 0.0f) return false;                 // outside and pointing away
    const float disc = b * b - cc;
    if (disc < 0.0f) return false;
    t = -b - std::sqrt(disc);
    if (t < 0.0f) t = 0.0f;
    n = (o + d * t - c) / r;
    return true;
}

// Ray (normalized dir) against an axis-aligned box, on the first `dims` axes. Slab method; the entry axis gives the normal.
bool RayBox(const glm::vec3& o, const glm::vec3& d, const glm::vec3& c, const glm::vec3& h, int dims,
            float& t, glm::vec3& n) {
    float tEnter = 0.0f, tExit = std::numeric_limits<float>::max();
    int enterAxis = -1;
    float enterSign = 0.0f;
    for (int i = 0; i < dims; i++) {
        const float mn = c[i] - h[i], mx = c[i] + h[i];
        if (std::abs(d[i]) < 1e-8f) {
            if (o[i] < mn || o[i] > mx) return false;
            continue;
        }
        const float inv = 1.0f / d[i];
        float t1 = (mn - o[i]) * inv, t2 = (mx - o[i]) * inv;
        float sign = -1.0f;                     // entering through the min face: normal points to -axis
        if (t1 > t2) { std::swap(t1, t2); sign = 1.0f; }
        if (t1 > tEnter) { tEnter = t1; enterAxis = i; enterSign = sign; }
        tExit = std::min(tExit, t2);
        if (tEnter > tExit) return false;
    }
    t = tEnter;
    n = glm::vec3(0.0f);
    if (enterAxis >= 0) n[enterAxis] = enterSign;   // no entry axis: the origin was inside, zero normal
    return true;
}

bool OverlapRound(const glm::vec3& center, float radius, int type, const glm::vec3& c, const glm::vec3& h, float r,
                  int dims) {
    if (IsRound(type)) {
        glm::vec3 delta = center - c;
        if (dims == 2) delta.z = 0.0f;
        const float rs = radius + r;
        return glm::dot(delta, delta) < rs * rs;
    }
    glm::vec3 closest = center;
    for (int i = 0; i < dims; i++) closest[i] = std::clamp(center[i], c[i] - h[i], c[i] + h[i]);
    glm::vec3 delta = center - closest;
    if (dims == 2) delta.z = 0.0f;
    return glm::dot(delta, delta) < radius * radius;
}

} // namespace

void CollisionSystem::RecordHistory(EntityManager& entityManager, int stateFrame) {
    std::vector<LagCompensation::ColliderPose> poses;
    auto add = [&](Entity e, ICollider* col, int type, const glm::vec3& center, const glm::vec3& half, float radius) {
        if (!col->isEnabled || !col->lagCompensated) return;
        poses.push_back({ e, type, center, half, radius });
    };
    ForEachCollider(entityManager, false, add);
    ForEachCollider(entityManager, true, add);
    std::sort(poses.begin(), poses.end(),
        [](const LagCompensation::ColliderPose& a, const LagCompensation::ColliderPose& b) { return a.entity < b.entity; });
    history.Record(stateFrame, std::move(poses));
}

void CollisionSystem::GatherQueryShapes(EntityManager& entityManager, bool want3D, CollisionLayer layerMask,
                                        Entity ignore, int viewTime) {
    queryShapes.clear();
    ForEachCollider(entityManager, want3D,
        [&](Entity e, ICollider* col, int type, const glm::vec3& center, const glm::vec3& half, float radius) {
            if (!col->isEnabled || e == ignore || !LayerInMask(col->layer, layerMask)) return;
            QueryShape s{ e, type, center, half, radius };
            if (col->lagCompensated && viewTime != VIEW_TIME_UNKNOWN) {
                LagCompensation::ColliderPose past;
                switch (history.Sample(e, viewTime, past)) {
                case LagCompensation::SampleResult::Found:
                    if (past.type == type) { s.center = past.center; s.halfExtents = past.halfExtents; s.radius = past.radius; }
                    break;
                case LagCompensation::SampleResult::NotPresent:
                    return;   // didn't exist (as a compensated collider) when the player looked
                case LagCompensation::SampleResult::NoHistory:
                    break;    // live pose
                }
            }
            queryShapes.push_back(s);
        });
}

bool CollisionSystem::Raycast2D(EntityManager& entityManager, const glm::vec2& origin, const glm::vec2& direction,
                                float maxDistance, RaycastHit& hit, CollisionLayer layerMask, Entity ignore,
                                int viewTime) {
    const float len = glm::length(direction);
    if (len < 1e-8f || maxDistance <= 0.0f) return false;
    const glm::vec3 o(origin, 0.0f), d(direction / len, 0.0f);

    GatherQueryShapes(entityManager, false, layerMask, ignore, viewTime);
    bool found = false;
    for (const QueryShape& s : queryShapes) {
        float t; glm::vec3 n;
        const bool ok = IsRound(s.type) ? RayRound(o, d, glm::vec3(s.center.x, s.center.y, 0.0f), s.radius, t, n)
                                        : RayBox(o, d, s.center, s.halfExtents, 2, t, n);
        if (!ok || t > maxDistance) continue;
        if (!found || t < hit.distance || (t == hit.distance && s.entity < hit.entity)) {
            hit.entity = s.entity;
            hit.distance = t;
            hit.point = o + d * t;
            hit.normal = n;
            found = true;
        }
    }
    return found;
}

bool CollisionSystem::Raycast3D(EntityManager& entityManager, const glm::vec3& origin, const glm::vec3& direction,
                                float maxDistance, RaycastHit& hit, CollisionLayer layerMask, Entity ignore,
                                int viewTime) {
    const float len = glm::length(direction);
    if (len < 1e-8f || maxDistance <= 0.0f) return false;
    const glm::vec3 d = direction / len;

    GatherQueryShapes(entityManager, true, layerMask, ignore, viewTime);
    bool found = false;
    for (const QueryShape& s : queryShapes) {
        float t; glm::vec3 n;
        const bool ok = IsRound(s.type) ? RayRound(origin, d, s.center, s.radius, t, n)
                                        : RayBox(origin, d, s.center, s.halfExtents, 3, t, n);
        if (!ok || t > maxDistance) continue;
        if (!found || t < hit.distance || (t == hit.distance && s.entity < hit.entity)) {
            hit.entity = s.entity;
            hit.distance = t;
            hit.point = origin + d * t;
            hit.normal = n;
            found = true;
        }
    }
    return found;
}

std::vector<Entity> CollisionSystem::OverlapCircle2D(EntityManager& entityManager, const glm::vec2& center,
                                                     float radius, CollisionLayer layerMask, Entity ignore,
                                                     int viewTime) {
    std::vector<Entity> result;
    GatherQueryShapes(entityManager, false, layerMask, ignore, viewTime);
    const glm::vec3 c(center, 0.0f);
    for (const QueryShape& s : queryShapes)
        if (OverlapRound(c, radius, s.type, s.center, s.halfExtents, s.radius, 2)) result.push_back(s.entity);
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::vector<Entity> CollisionSystem::OverlapSphere3D(EntityManager& entityManager, const glm::vec3& center,
                                                     float radius, CollisionLayer layerMask, Entity ignore,
                                                     int viewTime) {
    std::vector<Entity> result;
    GatherQueryShapes(entityManager, true, layerMask, ignore, viewTime);
    for (const QueryShape& s : queryShapes)
        if (OverlapRound(center, radius, s.type, s.center, s.halfExtents, s.radius, 3)) result.push_back(s.entity);
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}