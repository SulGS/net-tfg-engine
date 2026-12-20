#pragma once

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "ecs/ecs_common.hpp"
#include "Render/MeshComponent.hpp"
#include "Utils/SceneFreeze.hpp"
#include "../Components.hpp"
#include "LaserVisuals.hpp"

// Drives tile/wall/spoke/pillar visibility from replicated state, and each wall's beam animation (laser_wall.frag)
// easing toward solid/warning/off via LaserWallVisual. Purely render-side, never synced or predicted.
class LaserWallRenderSystem : public ISystem
{
    // Quick to energise so the wall still reads as a snap; slower to die so the
    // beam visibly collapses instead of vanishing.
    const float POWER_RISE_TIME = 0.20f;
    const float POWER_FALL_TIME = 0.30f;
    const float WARNING_BLEND_TIME = 0.15f;  // fade to/from the amber look
    const float WARNING_POWER = 0.5f;        // width/brightness of the amber preview beam
    const float WARNING_RAMP_TIME = 3.0f;    // = WARNING_THRESHOLD in ArenaSystem.hpp; how long the stutter takes to go from mostly-off to mostly-on
    const float FLASH_DECAY_TIME = 0.35f;

    float time = 0.0f; // render-side clock for the beam shader ("uTime")

    // CPU twins of laser_wall.frag's hash11 / valueNoise1, so the lights dip and stutter in step with the beam.
    static float Fract(float x) { return x - std::floor(x); }
    static float Hash11(float p)
    {
        p = Fract(p * 0.1031f);
        p *= p + 33.33f;
        p *= p + p;
        return Fract(p);
    }
    static float ValueNoise1(float x)
    {
        const float i = std::floor(x);
        float f = x - i;
        f = f * f * (3.0f - 2.0f * f);
        return glm::mix(Hash11(i), Hash11(i + 1.0f), f);
    }
    static float SmoothStep(float e0, float e1, float x)
    {
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // The beam's light row (LASER_WALL_* in LaserVisuals.hpp) follows what laser_wall.frag draws: colour blended to
    // amber while warning, the hot colour on top at the energise flash, brightness from power (width x brightness, as
    // the shader scales both) times the warning stutter and the supply dips. The shader's spatial shimmer/bands are
    // left out: per light they would read as separate flickering bulbs instead of one strip.
    void UpdateWallLights(PointLightGroupComponent* lights, const LaserWallVisual* vis)
    {
        float level = 0.0f;
        glm::vec3 color = LASER_WALL_BEAM_COLOR;
        if (vis->power > 0.002f)
        {
            const float tension = std::min(vis->warnTime / WARNING_RAMP_TIME, 1.0f);
            const float stutterOn = SmoothStep(0.0f, 0.12f,
                ValueNoise1(time * 11.0f + vis->seed * 17.0f) - glm::mix(0.75f, 0.25f, tension));
            const float stutter = glm::mix(1.0f, 0.2f + 0.8f * stutterOn, vis->warning);
            const float mains = 1.0f - 0.28f * SmoothStep(0.82f, 1.0f, ValueNoise1(time * 13.0f + vis->seed * 31.0f));
            level = vis->power * (0.25f + 0.75f * vis->power) * stutter * mains;
            color = glm::mix(LASER_WALL_BEAM_COLOR, LASER_WALL_WARN_COLOR, vis->warning)
                  + LASER_WALL_HOT_COLOR * (vis->flash * LASER_WALL_LIGHT_FLASH);
        }
        if (lights)
        {
            lights->color = color;
            lights->intensity = LASER_WALL_LIGHT_INTENSITY * level;
        }
    }

    static float MoveToward(float current, float target, float maxDelta)
    {
        if (current < target) return std::min(current + maxDelta, target);
        return std::max(current - maxDelta, target);
    }

    // Eases one wall/spoke toward what the replicated state says (solid /
    // warning / off), toggles its mesh, and pushes the result to the shader.
    void AnimateWall(MeshComponent* mesh, LaserWallVisual* vis, PointLightGroupComponent* lights, bool solid, bool warning, float deltaTime)
    {
        // Just energised: white-hot burst that decays.
        if (solid && !vis->wasSolid) vis->flash = 1.0f;
        vis->wasSolid = solid;
        vis->flash = std::max(0.0f, vis->flash - deltaTime / FLASH_DECAY_TIME);

        const float targetPower = solid ? 1.0f : (warning ? WARNING_POWER : 0.0f);
        const float riseFall = (targetPower > vis->power) ? POWER_RISE_TIME : POWER_FALL_TIME;
        vis->power = MoveToward(vis->power, targetPower, deltaTime / riseFall);

        vis->warning = MoveToward(vis->warning, warning ? 1.0f : 0.0f, deltaTime / WARNING_BLEND_TIME);
        vis->warnTime = warning ? vis->warnTime + deltaTime : 0.0f;

        // Scene frozen (F9, --debug): the settled look (full/warning/off power, no energise flash) rather than wherever the ease was.
        if (SceneFreeze::SnapEasing())
        {
            vis->flash = 0.0f;
            vis->power = targetPower;
            vis->warning = warning ? 1.0f : 0.0f;
        }

        // Fully faded out: stop drawing it altogether (also skips the uniform uploads).
        mesh->enabled = vis->power > 0.002f;
        UpdateWallLights(lights, vis);
        if (!mesh->enabled || !mesh->mesh) return;

        // Per beam: all the beams share one Material and are drawn in one instanced call, so their state travels with
        // the mesh (laser_wall.vert reads it as INSTANCE_PARAMS0; .x of params1 is the seed, set at creation).
        mesh->instanceParams[0] = glm::vec4(vis->power, vis->warning,
            std::min(vis->warnTime / WARNING_RAMP_TIME, 1.0f), vis->flash);

        // uTime is shared: once per frame, on the first beam drawn.
        if (!timePushed) {
            if (Material* mat = mesh->mesh->getMaterial()) mat->setFloat("uTime", time);
            timePushed = true;
        }
    }

    bool timePushed = false;

public:
    void Update(
        EntityManager& entityManager,
        std::vector<EventEntry>& events,
        bool isServer,
        float deltaTime
    ) override
    {
        const int x_size = 5;
        const int y_size = 5;

        // Scene frozen (F9, --debug): beam shader clock, wall easing and tile fall all stand still (Utils/SceneFreeze.hpp).
        deltaTime = SceneFreeze::AnimDt(deltaTime);
        time += deltaTime;
        timePushed = false;

        // Build active tile set
        std::unordered_set<int> activeTileIds;
        {
            auto tileActiveQuery = entityManager.CreateQuery<TileID>();
            for (auto [entity, tileId] : tileActiveQuery)
                if (tileId->active) activeTileIds.insert(tileId->id);
        }

        // Tiles: active flag drives visibility, warning drives fall
        {
            auto tileQuery = entityManager.CreateQuery<TileID, MeshComponent, Transform>();
            for (auto [entity, tileId, mesh, transform] : tileQuery)
            {
                mesh->enabled = tileId->active;

                if (tileId->active && tileId->warning)
                {
                    tileId->warningFallAccum += deltaTime;
                    float drop = tileId->warningFallAccum * tileId->warningFallAccum * 6.0f;
                    glm::vec3 pos = transform->getPosition();
                    transform->setPosition(glm::vec3(pos.x, pos.y, -4.0f - drop));
                }
                else if (tileId->active && !tileId->warning)
                {
                    tileId->warningFallAccum = 0.0f;
                    glm::vec3 pos = transform->getPosition();
                    transform->setPosition(glm::vec3(pos.x, pos.y, -4.0f));
                }
            }
        }

        // Walls and spokes
        {
            auto laserWallQuery = entityManager.CreateQuery<LaserWallID, MeshComponent, LaserWallVisual>();
            for (auto [entity, lwID, mesh, visual] : laserWallQuery)
            {
                bool isSpoke = entityManager.GetComponent<CenterSpoke>(entity) != nullptr;

                // solid = beam should be energised; warning = about to be
                // (disabled but flagged). Same rules as before, only the
                // result now feeds the animation instead of mesh->enabled.
                bool solid = false;
                bool warning = false;

                if (isSpoke)
                {
                    // Single-owner: no neighbour concept, only its own cell matters.
                    if (activeTileIds.count(lwID->cellId))
                    {
                        solid = lwID->enabled;
                        warning = lwID->warning && !lwID->enabled;
                    }
                }
                else
                {
                    // Shared edge: one entity per boundary, stored under whichever cell was visited first, so visibility
                    // must be judged symmetrically — see ClassifyWallEdge.
                    WallEdgeState edgeState = ClassifyWallEdge(lwID->cellId, lwID->dir, activeTileIds);

                    if (edgeState == WallEdgeState::SoleBorder)
                    {
                        solid = true;
                    }
                    else if (edgeState == WallEdgeState::Interior)
                    {
                        solid = lwID->enabled;
                        warning = lwID->warning && !lwID->enabled;
                    }
                }

                AnimateWall(mesh, visual, entityManager.GetComponent<PointLightGroupComponent>(entity), solid, warning, deltaTime);
            }
        }

        // Pillars: hidden when ALL their cells are inactive
        {
            auto pillarQuery = entityManager.CreateQuery<PillarID, MeshComponent>();
            for (auto [entity, pid, mesh] : pillarQuery)
            {
                if (pid->cellsIsIn.empty()) { mesh->enabled = false; continue; }
                bool allGone = true;
                for (int cellId : pid->cellsIsIn)
                    if (activeTileIds.count(cellId)) { allGone = false; break; }
                mesh->enabled = !allGone;
            }
        }
    }
};
