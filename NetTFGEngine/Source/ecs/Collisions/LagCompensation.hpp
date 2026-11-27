#ifndef LAG_COMPENSATION_HPP
#define LAG_COMPENSATION_HPP

// Lag compensation ("favour the shooter"), server side.
//
// A client draws remote entities from the interpolated SERVER state, so what a player aims at is the world as it was a
// little while ago: the input delay (the client simulates ahead of the server) plus the interpolation. An instant
// action (a hitscan shot, a melee swing) checked against the server's CURRENT colliders then misses targets the player
// clearly hit on screen. The fix: every input carries the server time the client was drawing (InputEntry::viewTime,
// stamped from ClientWindow), the server keeps a short history of the colliders marked ICollider::lagCompensated, and
// CollisionSystem's queries (Raycast2D/3D, OverlapCircle2D, OverlapSphere3D) accept that time and test those colliders
// where they were then. Everything else (walls, pickups, the shooter itself) is tested where it is now.
//
// Flow, per tick on the server:
//   1. ServerNetcode sets IGameLogic::frame and calls SimulateFrame(frame).
//   2. IECSGameLogic::ProcessInputs copies each player's viewTime, clamped by ClampViewTime, into Playable::viewTime.
//   3. Game systems pass Playable::viewTime to the queries above (only for actions that should be compensated).
//   4. After the update, IECSGameLogic records the compensated colliders as state frame + 1 (CollisionSystem::RecordHistory),
//      the same number the deltas of this tick carry, i.e. the frame number the clients will draw.
//
// Limits, on purpose:
//   - Server only: the result depends on what OTHER clients saw, which no client can predict. A compensated hit must
//     reach the clients as a server event (like any authoritative action), never be predicted.
//   - Rewind is capped (kMaxRewindMs): a client claiming an older view time gets the cap, and one claiming a future
//     time gets the present. Beyond the cap the victim's "I was already behind cover" outweighs the shooter's view.
//   - Shapes are rewound by position and size (the colliders are axis-aligned boxes, circles and spheres, as in the
//     narrow phase); between two recorded ticks the pose is interpolated linearly, like the client interpolates.

#include <glm/glm.hpp>
#include <array>
#include <vector>
#include <algorithm>
#include <cstdint>
#include "ecs/ecs.hpp"
#include "ICollider.hpp"
#include "netcode/netcode_common.hpp"

namespace LagCompensation {

    // Longest rewind accepted. At 30 ticks/s that is 9 ticks: covers the input delay seen in the alpha test (3-8 ticks
    // on Wi-Fi) plus a tick of interpolation, and stays within what is usually considered fair (Overwatch uses ~250 ms,
    // Valorant compensates its whole interpolation + latency window up to a similar order).
    constexpr int kMaxRewindMs = 300;
    constexpr int kMaxRewindTicks = (kMaxRewindMs * TICKS_PER_SECOND + 999) / 1000;

    // Recorded ticks kept: comfortably more than kMaxRewindTicks + 1 (interpolation needs the tick after).
    constexpr int kHistoryFrames = 32;
    static_assert(kHistoryFrames > kMaxRewindTicks + 1, "history shorter than the maximum rewind");

    // The view time to use for an input simulated at `simFrame` (whose present is state simFrame): unknown stays
    // unknown (no compensation), otherwise clamped to [present - kMaxRewindTicks, present].
    inline int ClampViewTime(int viewTime, int simFrame) {
        if (viewTime == VIEW_TIME_UNKNOWN || viewTime < 0) return VIEW_TIME_UNKNOWN;
        const int present = simFrame * VIEW_TIME_SCALE;
        return std::clamp(viewTime, present - kMaxRewindTicks * VIEW_TIME_SCALE, present);
    }

    // One collider at one tick. 2D shapes use x/y and ignore z.
    struct ColliderPose {
        Entity entity = NULL_ENTITY;
        int type = 0;                     // ColliderType
        glm::vec3 center{ 0.0f };         // world space, offset included
        glm::vec3 halfExtents{ 0.0f };    // boxes
        float radius = 0.0f;              // circles and spheres
    };

    enum class SampleResult {
        Found,        // `out` holds the pose at that time
        NotPresent,   // the history covers that time but the entity had no compensated collider then (spawned later)
        NoHistory     // that time isn't recorded (too old, too new, or nothing recorded yet): use the live pose
    };

    class History {
    public:
        // `poses` sorted by entity (RecordHistory builds them in that order). Overwrites the oldest slot.
        void Record(int frame, std::vector<ColliderPose>&& poses) {
            Slot& s = slots[static_cast<size_t>(frame) % kHistoryFrames];
            s.frame = frame;
            s.poses = std::move(poses);
            if (frame > newestFrame) newestFrame = frame;
        }

        void Clear() {
            for (Slot& s : slots) { s.frame = -1; s.poses.clear(); }
            newestFrame = -1;
        }

        int NewestFrame() const { return newestFrame; }

        // Pose of `entity` at `viewTime` (VIEW_TIME_SCALE units), interpolated between the two recorded ticks around it.
        SampleResult Sample(Entity entity, int viewTime, ColliderPose& out) const {
            if (viewTime == VIEW_TIME_UNKNOWN || newestFrame < 0) return SampleResult::NoHistory;
            const int f0 = viewTime / VIEW_TIME_SCALE;
            const int sub = viewTime % VIEW_TIME_SCALE;
            // Later than anything recorded: live colliders. Exactly the newest tick IS recorded and is used, since game
            // systems that ran before the query this tick may already have moved the live ones past what clients saw.
            if (f0 > newestFrame) return SampleResult::NoHistory;

            const Slot* s0 = Find(f0);
            if (!s0) return SampleResult::NoHistory;
            const ColliderPose* p0 = FindPose(*s0, entity);
            const Slot* s1 = sub > 0 ? Find(f0 + 1) : nullptr;
            const ColliderPose* p1 = s1 ? FindPose(*s1, entity) : nullptr;

            if (!p0 && !p1) return SampleResult::NotPresent;
            if (!p0 || !p1 || p0->type != p1->type) {
                out = p0 ? *p0 : *p1;   // spawned or despawned between the two ticks: the one that exists
                return SampleResult::Found;
            }
            const float t = static_cast<float>(sub) / VIEW_TIME_SCALE;
            out = *p0;
            out.center = glm::mix(p0->center, p1->center, t);
            out.halfExtents = glm::mix(p0->halfExtents, p1->halfExtents, t);
            out.radius = p0->radius + (p1->radius - p0->radius) * t;
            return SampleResult::Found;
        }

    private:
        struct Slot {
            int frame = -1;
            std::vector<ColliderPose> poses;
        };
        std::array<Slot, kHistoryFrames> slots{};
        int newestFrame = -1;

        const Slot* Find(int frame) const {
            if (frame < 0) return nullptr;
            const Slot& s = slots[static_cast<size_t>(frame) % kHistoryFrames];
            return s.frame == frame ? &s : nullptr;
        }

        static const ColliderPose* FindPose(const Slot& s, Entity entity) {
            auto it = std::lower_bound(s.poses.begin(), s.poses.end(), entity,
                [](const ColliderPose& p, Entity e) { return p.entity < e; });
            return (it != s.poses.end() && it->entity == entity) ? &*it : nullptr;
        }
    };

} // namespace LagCompensation

#endif // LAG_COMPENSATION_HPP
