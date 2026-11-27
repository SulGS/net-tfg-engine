#ifndef LAG_COMPENSATION_TEST_HPP
#define LAG_COMPENSATION_TEST_HPP

// Self-test and measurement of the lag compensation (GameServer --lagcomp-test). No window, no network: it drives the
// same pieces the server uses (CollisionSystem::RecordHistory, LagCompensation::ClampViewTime, the rewound raycast)
// with a synthetic latency model.
//
// Part 1 checks the queries (ray against box/circle, masks, ignore, rewind, clamping).
// Part 2 measures: a target strafes at Last Chance's top ship speed with its hitbox, and a shooter with PERFECT aim
// fires instant (hitscan) shots at where it sees the target. "Where it sees it" follows the netcode: the client draws
// the interpolated server state, and its input is applied input-delay ticks ahead (see InputDelayCalculator), so the
// shot is checked L ticks after what the shooter saw, with
//     L = inputDelay + oneWay + interpolation,  inputDelay = ceil(oneWay) + 2,  oneWay = RTT / 2 (in ticks),
// and the interpolation uniform in [0, 1) tick. Without compensation every miss is the target's motion during L;
// with it, misses only appear once L exceeds LagCompensation::kMaxRewindTicks.

#include <cmath>
#include <cstdio>
#include <random>
#include <ostream>
#include <iomanip>
#include "CollisionSystem.hpp"
#include "BoxCollider2D.hpp"
#include "CircleCollider2D.hpp"
#include "BoxCollider3D.hpp"
#include "SphereCollider3D.hpp"

namespace LagCompensationTest {

inline int Run(std::ostream& out) {
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        out << (ok ? "  [OK]   " : "  [FAIL] ") << what << "\n";
        if (!ok) failures++;
    };

    // ------------------------------------------------------------------ part 1: queries
    out << "Lag compensation self-test\n\nQueries:\n";
    {
        ECSWorld world;
        EntityManager& em = world.GetEntityManager();
        em.RegisterComponentType<Transform>();
        em.RegisterComponentType<BoxCollider2D>();
        em.RegisterComponentType<CircleCollider2D>();
        em.RegisterComponentType<BoxCollider3D>();
        em.RegisterComponentType<SphereCollider3D>();
        world.AddSystem(std::make_unique<CollisionSystem>());
        CollisionSystem& cs = *world.GetSystem<CollisionSystem>();

        auto makeBox = [&](glm::vec3 pos, glm::vec2 half, CollisionLayer layer, bool comp) {
            Entity e = em.CreateEntity();
            em.AddComponent<Transform>(e, Transform{})->setPosition(pos);
            BoxCollider2D* c = em.AddComponent<BoxCollider2D>(e, BoxCollider2D{ half });
            c->layer = layer;
            c->lagCompensated = comp;
            return e;
        };
        const Entity shooter = makeBox({ 0, 0, 0 }, { 1, 1 }, CollisionLayer::PLAYER, true);
        const Entity target  = makeBox({ 10, 0, 0 }, { 1, 1 }, CollisionLayer::PLAYER, true);
        const Entity wall    = makeBox({ 20, 0, 0 }, { 1, 5 }, CollisionLayer::WALL, false);
        Entity circle = em.CreateEntity();
        em.AddComponent<Transform>(circle, Transform{})->setPosition({ 0, 10, 0 });
        em.AddComponent<CircleCollider2D>(circle, CircleCollider2D{ 2.0f })->layer = CollisionLayer::ENEMY;
        (void)wall;

        RaycastHit hit;
        check(cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 100, hit, CollisionLayer::ALL, shooter) && hit.entity == target
              && std::abs(hit.distance - 9.0f) < 1e-4f && hit.normal == glm::vec3(-1, 0, 0),
              "ray hits the nearest box at its face (distance 9, normal -x), shooter ignored");
        check(cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 100, hit, CollisionLayer::WALL, shooter) && hit.entity == wall,
              "layer mask skips the player and finds the wall behind it");
        check(!cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 5, hit, CollisionLayer::ALL, shooter),
              "max distance stops short of the target");
        check(cs.Raycast2D(em, { 0, 0 }, { 0, 1 }, 100, hit, CollisionLayer::ALL, shooter) && hit.entity == circle
              && std::abs(hit.distance - 8.0f) < 1e-4f, "ray hits a circle (distance 8)");
        check(!cs.Raycast2D(em, { 0, 0 }, { -1, 0 }, 100, hit, CollisionLayer::ALL, shooter), "ray pointing away misses");
        check(cs.OverlapCircle2D(em, { 10, 2.5f }, 2.0f, CollisionLayer::ALL) == std::vector<Entity>{ target },
              "circle overlap finds the box it touches");

        // Rewind: the target moves +3 in y per tick; record states 1..5.
        for (int f = 1; f <= 5; f++) {
            em.GetComponent<Transform>(target)->setPosition({ 10, 3.0f * (f - 1), 0 });
            cs.RecordHistory(em, f);
        }
        // Present (state 5): target at y = 12. A ray along y = 0 misses it now...
        check(!cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 15, hit, CollisionLayer::PLAYER, shooter),
              "without view time the ray tests the live pose (target gone from y = 0)");
        // ...but hits it as it was at state 1 (y = 0), and at state 1.25 (y = 0.75, still within half height 1).
        check(cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 15, hit, CollisionLayer::PLAYER, shooter, 1 * VIEW_TIME_SCALE)
              && hit.entity == target, "rewound to state 1 the ray hits the target where it was");
        check(cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 15, hit, CollisionLayer::PLAYER, shooter,
              VIEW_TIME_SCALE + VIEW_TIME_SCALE / 4) && hit.entity == target,
              "sub-tick view time interpolates between recorded states");
        check(!cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 15, hit, CollisionLayer::PLAYER, shooter, 2 * VIEW_TIME_SCALE),
              "rewound to state 2 (y = 3) the same ray misses");
        // An entity created after state 1 can't be hit when rewound to state 1.
        const Entity late = makeBox({ 5, 0, 0 }, { 1, 1 }, CollisionLayer::PLAYER, true);
        em.GetComponent<Transform>(late)->setPosition({ 5, 0, 0 });
        check(cs.Raycast2D(em, { 0, 0 }, { 1, 0 }, 15, hit, CollisionLayer::PLAYER, shooter, 1 * VIEW_TIME_SCALE)
              && hit.entity == target, "a compensated entity that didn't exist at the view time is skipped");

        check(LagCompensation::ClampViewTime(VIEW_TIME_UNKNOWN, 100) == VIEW_TIME_UNKNOWN, "unknown view time stays unknown");
        check(LagCompensation::ClampViewTime(200 * VIEW_TIME_SCALE, 100) == 100 * VIEW_TIME_SCALE,
              "a view time in the future is clamped to the present");
        check(LagCompensation::ClampViewTime(10 * VIEW_TIME_SCALE, 100)
              == (100 - LagCompensation::kMaxRewindTicks) * VIEW_TIME_SCALE, "an old view time is clamped to the maximum rewind");
    }

    // ------------------------------------------------------------------ part 2: measurement
    out << "\nHitscan accuracy with perfect aim (target strafing at 3 u/tick, hitbox 3.6 x 5.0, " << TICKS_PER_SECOND
        << " ticks/s, max rewind " << LagCompensation::kMaxRewindMs << " ms):\n\n";
    out << "  RTT (ms)  input delay  shot vs view (ms)  hits without  hits with\n";

    const float tickMs = 1000.0f / TICKS_PER_SECOND;
    const int rtts[] = { 0, 20, 50, 100, 150, 250 };
    for (int rtt : rtts) {
        ECSWorld world;
        EntityManager& em = world.GetEntityManager();
        em.RegisterComponentType<Transform>();
        em.RegisterComponentType<BoxCollider2D>();
        world.AddSystem(std::make_unique<CollisionSystem>());
        CollisionSystem& cs = *world.GetSystem<CollisionSystem>();

        const Entity shooter = em.CreateEntity();
        em.AddComponent<Transform>(shooter, Transform{})->setPosition({ 0, 0, 0 });
        em.AddComponent<BoxCollider2D>(shooter, BoxCollider2D{ glm::vec2(1.8f, 2.5f) })->layer = CollisionLayer::PLAYER;
        const Entity target = em.CreateEntity();
        Transform* tt = em.AddComponent<Transform>(target, Transform{});
        BoxCollider2D* tc = em.AddComponent<BoxCollider2D>(target, BoxCollider2D{ glm::vec2(1.8f, 2.5f) });
        tc->layer = CollisionLayer::PLAYER;
        tc->lagCompensated = true;

        std::mt19937 rng(12345u + static_cast<unsigned>(rtt));
        std::uniform_real_distribution<float> uni(0.0f, 1.0f);
        const float oneWay = (rtt / 2.0f) / tickMs;                          // ticks
        const int inputDelay = static_cast<int>(std::ceil(oneWay)) + 2;     // InputDelayCalculator's formula

        // Target strafes around (60, 0): a new random heading every 10-40 ticks, pulled back towards the centre.
        glm::vec2 pos(60.0f, 0.0f), vel(0.0f);
        int turnIn = 0, shots = 0, hitsWithout = 0, hitsWith = 0;
        double lagSumMs = 0.0;
        const int kTicks = 30000;
        for (int frame = 1; frame <= kTicks; frame++) {
            // Simulate tick `frame - 1`, producing state `frame`.
            if (--turnIn <= 0) {
                const float a = uni(rng) * 6.2831853f;
                glm::vec2 dir(std::cos(a), std::sin(a));
                dir += (glm::vec2(60.0f, 0.0f) - pos) * 0.05f;
                vel = glm::normalize(dir) * 3.0f;
                turnIn = 10 + static_cast<int>(uni(rng) * 30.0f);
            }
            pos += vel;
            tt->setPosition({ pos.x, pos.y, 0.0f });
            cs.RecordHistory(em, frame);

            // A shot every 7 ticks, simulated at `frame` (present = state frame), aimed at what the client drew.
            if (frame > 40 && frame % 7 == 0) {
                const float lagTicks = inputDelay + oneWay + uni(rng);
                const int viewTime = static_cast<int>((frame - lagTicks) * VIEW_TIME_SCALE);
                LagCompensation::ColliderPose seen;
                if (cs.GetHistory().Sample(target, viewTime, seen) != LagCompensation::SampleResult::Found) continue;
                const glm::vec2 aim(seen.center);
                shots++;
                lagSumMs += lagTicks * tickMs;
                RaycastHit hit;
                if (cs.Raycast2D(em, { 0, 0 }, aim, 200.0f, hit, CollisionLayer::PLAYER, shooter) && hit.entity == target)
                    hitsWithout++;
                const int clamped = LagCompensation::ClampViewTime(viewTime, frame);
                if (cs.Raycast2D(em, { 0, 0 }, aim, 200.0f, hit, CollisionLayer::PLAYER, shooter, clamped) && hit.entity == target)
                    hitsWith++;
            }
        }
        char line[160];
        std::snprintf(line, sizeof(line), "  %8d  %11d  %17.0f  %11.1f%%  %8.1f%%\n", rtt, inputDelay,
            shots ? lagSumMs / shots : 0.0, shots ? 100.0 * hitsWithout / shots : 0.0, shots ? 100.0 * hitsWith / shots : 0.0);
        out << line;
        if (rtt <= 100) check(shots > 0 && hitsWith == shots, "  with compensation every perfectly aimed shot hits (RTT <= 100 ms)");
    }

    out << "\n" << (failures == 0 ? "All checks passed." : "Some checks FAILED.") << "\n";
    return failures == 0 ? 0 : 1;
}

} // namespace LagCompensationTest

#endif // LAG_COMPENSATION_TEST_HPP
