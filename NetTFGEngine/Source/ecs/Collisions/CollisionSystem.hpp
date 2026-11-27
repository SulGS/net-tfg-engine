#ifndef COLLISION_SYSTEM_HPP
#define COLLISION_SYSTEM_HPP

#include "ecs/ecs.hpp"
#include "ICollider.hpp"
#include "ICollider2D.hpp"
#include "ICollider3D.hpp"
#include "ecs/ecs_common.hpp"
#include "LagCompensation.hpp"
#include <set>
#include <map>
#include <utility>

// Result of a raycast. 2D queries leave z at 0.
struct RaycastHit {
    Entity entity = NULL_ENTITY;
    glm::vec3 point{ 0.0f };
    glm::vec3 normal{ 0.0f };   // surface normal at the hit, facing the ray (zero if the ray starts inside)
    float distance = 0.0f;      // along the normalized direction
};

class CollisionSystem : public ISystem {
public:
    CollisionSystem() = default;
    ~CollisionSystem() = default;

    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override;

    std::vector<Entity> QueryPoint2D(EntityManager& entityManager, const glm::vec2& point);
    std::vector<Entity> QueryPoint3D(EntityManager& entityManager, const glm::vec3& point);

    std::vector<Entity> QueryRegion2D(EntityManager& entityManager,
                                      const glm::vec2& min, const glm::vec2& max);
    std::vector<Entity> QueryRegion3D(EntityManager& entityManager,
                                      const glm::vec3& min, const glm::vec3& max);

    bool Raycast2D(EntityManager& entityManager, const glm::vec2& origin,
                   const glm::vec2& direction, float maxDistance,
                   Entity& hitEntity, glm::vec2& hitPoint);
    bool Raycast3D(EntityManager& entityManager, const glm::vec3& origin,
                   const glm::vec3& direction, float maxDistance,
                   Entity& hitEntity, glm::vec3& hitPoint);

    // Spatial queries with filtering and optional lag compensation. They test enabled colliders whose layer is in
    // `layerMask` (triggers included), skipping `ignore` (typically the shooter). With viewTime != VIEW_TIME_UNKNOWN
    // (a Playable::viewTime), colliders marked lagCompensated are tested where they were at that server time; a
    // compensated entity that didn't exist then can't be hit. Results are deterministic: the nearest hit wins, ties go
    // to the lower entity id; overlaps come sorted by entity id.
    bool Raycast2D(EntityManager& entityManager, const glm::vec2& origin, const glm::vec2& direction,
                   float maxDistance, RaycastHit& hit,
                   CollisionLayer layerMask = CollisionLayer::ALL, Entity ignore = NULL_ENTITY,
                   int viewTime = VIEW_TIME_UNKNOWN);
    bool Raycast3D(EntityManager& entityManager, const glm::vec3& origin, const glm::vec3& direction,
                   float maxDistance, RaycastHit& hit,
                   CollisionLayer layerMask = CollisionLayer::ALL, Entity ignore = NULL_ENTITY,
                   int viewTime = VIEW_TIME_UNKNOWN);
    std::vector<Entity> OverlapCircle2D(EntityManager& entityManager, const glm::vec2& center, float radius,
                                        CollisionLayer layerMask = CollisionLayer::ALL, Entity ignore = NULL_ENTITY,
                                        int viewTime = VIEW_TIME_UNKNOWN);
    std::vector<Entity> OverlapSphere3D(EntityManager& entityManager, const glm::vec3& center, float radius,
                                        CollisionLayer layerMask = CollisionLayer::ALL, Entity ignore = NULL_ENTITY,
                                        int viewTime = VIEW_TIME_UNKNOWN);

    // Lag compensation history (server). IECSGameLogic calls it after every simulated tick with the number of the state
    // it produced; it stores the pose of every enabled collider marked lagCompensated.
    void RecordHistory(EntityManager& entityManager, int stateFrame);
    const LagCompensation::History& GetHistory() const { return history; }

private:
    LagCompensation::History history;

    // A collider ready to be tested by the queries: live, or rewound to a view time.
    struct QueryShape {
        Entity entity;
        int type;                 // ColliderType
        glm::vec3 center;
        glm::vec3 halfExtents;    // boxes
        float radius;             // circles and spheres
    };
    std::vector<QueryShape> queryShapes;   // scratch, reused between queries
    void GatherQueryShapes(EntityManager& entityManager, bool want3D, CollisionLayer layerMask, Entity ignore,
                           int viewTime);

    // Per-tick scratch (see Update), kept to reuse capacity.
    struct Proxy2D { glm::vec2 mn, mx; uint32_t index; };
    std::vector<std::pair<Entity, ICollider*>> colliders2D;
    std::vector<std::pair<Entity, ICollider*>> colliders3D;
    std::vector<Transform*> transforms2D;
    std::vector<Transform*> transforms3D;
    std::vector<Proxy2D> proxies2D;
    std::vector<std::pair<uint32_t, uint32_t>> candidatePairs;

    std::set<std::pair<Entity, Entity>> previousCollisions;
    std::set<std::pair<Entity, Entity>> previousTriggers;

    std::set<std::pair<Entity, Entity>> currentCollisions;
    std::set<std::pair<Entity, Entity>> currentTriggers;

    // Sorted so (a,b) and (b,a) map to the same pair.
    std::pair<Entity, Entity> MakePair(Entity a, Entity b) const {
        return (a < b) ? std::make_pair(a, b) : std::make_pair(b, a);
    }

    void CheckCollision(Entity entityA, ICollider* colliderA, Transform* transformA,
                       Entity entityB, ICollider* colliderB, Transform* transformB);

    void InvokeCollisionEnter(Entity a, Entity b, ICollider* colliderA,
                             ICollider* colliderB, const CollisionInfo& info);
    void InvokeCollisionStay(Entity a, Entity b, ICollider* colliderA,
                            ICollider* colliderB, const CollisionInfo& info);
    void InvokeCollisionExit(Entity a, Entity b, ICollider* colliderA,
                            ICollider* colliderB);
    
    void InvokeTriggerEnter(Entity a, Entity b, ICollider* colliderA,
                           ICollider* colliderB);
    void InvokeTriggerStay(Entity a, Entity b, ICollider* colliderA,
                          ICollider* colliderB);
    void InvokeTriggerExit(Entity a, Entity b, ICollider* colliderA,
                          ICollider* colliderB);
};

#endif // COLLISION_SYSTEM_HPP