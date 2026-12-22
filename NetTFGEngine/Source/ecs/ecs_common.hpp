#ifndef ECS_COMMON_H
#define ECS_COMMON_H

#include "netcode/netcode_common.hpp"
#include "ecs.hpp"
#include "Utils/SceneFreeze.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <memory>
#include <algorithm>
#include <cmath>
#include <array>
#include <string>
#include <vector>

class Transform : public IComponent {
public:
    Transform()
        : position(0.0f, 0.0f, 0.0f)
        , rotation(0.0f, 0.0f, 0.0f)
        , scale(1.0f, 1.0f, 1.0f)
        , modelMatrix(1.0f)
        , dirty(true)
    {}

    void setPosition(const glm::vec3& pos) {
        position = pos;
        dirty = true;
    }

    void translate(const glm::vec3& delta) {
        position += delta;
        dirty = true;
    }

    // Smoothly move position toward target using exponential smoothing
    void SmoothPositionToward(const glm::vec3& target, float deltaTime, float speed) {
        if (deltaTime <= 0.0f) return;
        float t = 1.0f - std::exp(-speed * deltaTime);
        position = position + (target - position) * t;
        dirty = true;
    }

    const glm::vec3& getPosition() const { return position; }

    // Rotation (Euler angles in degrees)
    void setRotation(const glm::vec3& rot) {
        rotation = rot;
        dirty = true;
    }

    // Accumulates onto the current rotation instead of overwriting it.
    void rotateAround(float degrees, const glm::vec3& axis) {
        glm::quat currentQuat =
            glm::angleAxis(glm::radians(rotation.x), glm::vec3(1, 0, 0)) *
            glm::angleAxis(glm::radians(rotation.y), glm::vec3(0, 1, 0)) *
            glm::angleAxis(glm::radians(rotation.z), glm::vec3(0, 0, 1));

        glm::quat deltaQuat = glm::angleAxis(glm::radians(degrees), glm::normalize(axis));
        glm::quat resultQuat = deltaQuat * currentQuat;

        // XYZ order, to match updateModelMatrix
        rotation = glm::degrees(glm::eulerAngles(resultQuat));
        dirty = true;
    }

    void rotate(const glm::vec3& delta) {
        rotation += delta;
        dirty = true;
    }

    // Smoothly rotate toward target (Euler degrees) using shortest path per-axis
    void SmoothRotationToward(const glm::vec3& target, float deltaTime, float speed) {
        if (deltaTime <= 0.0f) return;
        float t = 1.0f - std::exp(-speed * deltaTime);
        auto interpAngle = [&](float cur, float tgt) {
            float diff = tgt - cur;
            // remainder() instead of +-360 loops: those never end once |diff| is past ~1e10 (360 is below a float's
            // precision there), which froze the render thread on a garbage angle.
            diff = std::remainder(diff, 360.0f);
            return cur + diff * t;
        };
        rotation.x = interpAngle(rotation.x, target.x);
        rotation.y = interpAngle(rotation.y, target.y);
        rotation.z = interpAngle(rotation.z, target.z);
        dirty = true;
    }

    const glm::vec3& getRotation() const { return rotation; }

    void setScale(const glm::vec3& scl) {
        scale = scl;
        dirty = true;
    }

    void setScale(float uniformScale) {
        scale = glm::vec3(uniformScale);
        dirty = true;
    }

    // Smoothly scale toward target using exponential smoothing
    void SmoothScaleToward(const glm::vec3& target, float deltaTime, float speed) {
        if (deltaTime <= 0.0f) return;
        float t = 1.0f - std::exp(-speed * deltaTime);
        scale = scale + (target - scale) * t;
        dirty = true;
    }

    const glm::vec3& getScale() const { return scale; }

    // Position, rotation and scale relative to the parent (or the world, without one).
    const glm::mat4& getLocalMatrix() {
        if (dirty) {
            updateModelMatrix();
            dirty = false;
        }
        return modelMatrix;
    }

    // Where the entity is in the WORLD: the local matrix, or under a parent the parent's world matrix (and bone, see
    // setParent) times it, as TransformHierarchy::Update last computed it.
    const glm::mat4& getModelMatrix() {
        if (parent == NULL_ENTITY) return getLocalMatrix();
        return worldMatrix;
    }
    glm::vec3 getWorldPosition() { return glm::vec3(getModelMatrix()[3]); }

    // HIERARCHY. Under a parent, position/rotation/scale are relative to it: the entity follows it (a weapon in a hand,
    // a hat on a head, the parts of a vehicle). `bone` >= 0 attaches it to that bone of the parent's skeleton
    // (SkeletonComponent::FindBone) instead of to the parent itself. NULL_ENTITY detaches it: its local values become
    // world values again. TransformHierarchy::Attach does the same keeping the entity where it is in the world.
    // TransformHierarchy::Update (called by the render loop and by TransformHierarchySystem) brings the world matrices
    // up to date; until then a newly parented entity reads its local matrix as its world one.
    void setParent(Entity newParent, int bone = -1) {
        parent = newParent;
        parentBone = newParent == NULL_ENTITY ? -1 : bone;
        worldMatrix = getLocalMatrix();
    }
    Entity getParent() const { return parent; }
    int    getParentBone() const { return parentBone; }

    // TransformHierarchy only.
    void setWorldMatrix(const glm::mat4& world) { worldMatrix = world; }

    // Position, rotation and scale (local) taken from a matrix: translation * rotation * scale, no shear. A negative
    // determinant (mirroring) goes into the X scale.
    void setFromMatrix(const glm::mat4& m) {
        glm::vec3 c0(m[0]), c1(m[1]), c2(m[2]);
        glm::vec3 s(glm::length(c0), glm::length(c1), glm::length(c2));
        if (glm::dot(glm::cross(c0, c1), c2) < 0.0f) s.x = -s.x;
        if (s.x != 0.0f) c0 /= s.x;
        if (s.y != 0.0f) c1 /= s.y;
        if (s.z != 0.0f) c2 /= s.z;
        // R = Rx(a) * Ry(b) * Rz(c), the order of updateModelMatrix. glm is column-major: m[col][row].
        float a, b, c;
        const float sb = glm::clamp(c2.x, -1.0f, 1.0f);
        b = std::asin(sb);
        if (std::abs(sb) < 0.9999f) {
            a = std::atan2(-c2.y, c2.z);
            c = std::atan2(-c1.x, c0.x);
        }
        else {   // gimbal lock: X and Z turn about the same axis
            a = std::atan2(c0.y, c1.y);
            c = 0.0f;
        }
        position = glm::vec3(m[3]);
        rotation = glm::degrees(glm::vec3(a, b, c));
        scale = s;
        dirty = true;
    }

private:
    glm::vec3 position;
    glm::vec3 rotation;
    glm::vec3 scale;
    glm::mat4 modelMatrix;
    bool dirty;

    Entity    parent = NULL_ENTITY;
    int       parentBone = -1;
    glm::mat4 worldMatrix{ 1.0f };

    void updateModelMatrix() {
        modelMatrix = glm::mat4(1.0f);
        modelMatrix = glm::translate(modelMatrix, position);
        modelMatrix = glm::rotate(modelMatrix, glm::radians(rotation.x), glm::vec3(1, 0, 0));
        modelMatrix = glm::rotate(modelMatrix, glm::radians(rotation.y), glm::vec3(0, 1, 0));
        modelMatrix = glm::rotate(modelMatrix, glm::radians(rotation.z), glm::vec3(0, 0, 1));
        modelMatrix = glm::scale(modelMatrix, scale);
    }
};

// World matrices of the entities that have a parent (Transform::setParent).
namespace TransformHierarchy
{
    // Matrix of bone `bone` of `entity`'s skeleton relative to the entity (its model space). The animation module
    // (client) registers it; without one, an entity attached to a bone follows its parent as a whole.
    using BoneResolver = bool (*)(EntityManager& em, Entity entity, int bone, glm::mat4& boneModel);
    inline BoneResolver& Resolver() { static BoneResolver r = nullptr; return r; }
    inline void SetBoneResolver(BoneResolver r) { Resolver() = r; }

    // Parent's world matrix times its bone's, i.e. the space a child's local values are in.
    inline bool ParentSpace(EntityManager& em, Entity parent, int bone, glm::mat4& out)
    {
        Transform* p = em.GetComponent<Transform>(parent);
        if (!p) return false;
        out = p->getModelMatrix();
        glm::mat4 boneModel(1.0f);
        if (bone >= 0 && Resolver() && Resolver()(em, parent, bone, boneModel)) out = out * boneModel;
        return true;
    }

    // Every parented entity's world matrix, parents before children. Cheap with none. A child whose parent is gone is
    // detached where it is (its world values become its local ones); a cycle is broken the same way.
    inline void Update(EntityManager& em)
    {
        // Capacity reused. Per thread: the logic and render worlds may update at the same time.
        thread_local std::vector<Entity> children;
        thread_local std::vector<uint8_t> state;     // per entity id: 0 to do, 1 in progress, 2 done
        children.clear();
        auto query = em.CreateQuery<Transform>();
        for (auto [e, t] : query)
            if (t->getParent() != NULL_ENTITY) children.push_back(e);
        if (children.empty()) return;

        Entity maxId = 0;
        for (Entity e : children) maxId = std::max(maxId, e);
        state.assign(static_cast<size_t>(maxId) + 1, 0);

        // Iterative depth-first: the chain up to the first resolved ancestor, then down it.
        thread_local std::vector<Entity> chain;
        for (Entity start : children) {
            if (state[start] == 2) continue;
            chain.clear();
            // Up from `start` to the first entity that is a root or already resolved (every parented entity is in
            // `children`, so its id fits in `state`).
            Entity e = start;
            while (true) {
                Transform* t = em.GetComponent<Transform>(e);
                if (!t || t->getParent() == NULL_ENTITY || state[e] == 2) break;
                if (state[e] == 1) {   // cycle: cut it here
                    t->setFromMatrix(t->getModelMatrix());
                    t->setParent(NULL_ENTITY);
                    break;
                }
                state[e] = 1;
                chain.push_back(e);
                e = t->getParent();
            }
            // Back down it, parents first.
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                Transform* t = em.GetComponent<Transform>(*it);
                if (!t) continue;
                glm::mat4 space;
                if (t->getParent() != NULL_ENTITY && ParentSpace(em, t->getParent(), t->getParentBone(), space)) {
                    t->setWorldMatrix(space * t->getLocalMatrix());
                }
                else if (t->getParent() != NULL_ENTITY) {   // parent destroyed: stay where it was
                    const glm::mat4 world = t->getModelMatrix();
                    t->setParent(NULL_ENTITY);
                    t->setFromMatrix(world);
                }
                if (*it < state.size()) state[*it] = 2;
            }
            if (start < state.size()) state[start] = 2;
        }
    }

    // setParent keeping the child where it is in the world (keepWorld), or with its local values as they are.
    inline bool Attach(EntityManager& em, Entity child, Entity parent, int bone = -1, bool keepWorld = true)
    {
        Transform* t = em.GetComponent<Transform>(child);
        if (!t || child == parent) return false;
        const glm::mat4 world = t->getModelMatrix();
        if (parent == NULL_ENTITY) {
            t->setParent(NULL_ENTITY);
            if (keepWorld) t->setFromMatrix(world);
            return true;
        }
        glm::mat4 space;
        if (!ParentSpace(em, parent, bone, space)) return false;
        if (keepWorld) t->setFromMatrix(glm::inverse(space) * world);
        t->setParent(parent, bone);
        t->setWorldMatrix(space * t->getLocalMatrix());
        return true;
    }
}

// Keeps the world matrices of parented entities current. RenderSystem updates them itself before drawing; a logic world
// that uses parents (and reads world positions) adds this system before the systems that need them.
class TransformHierarchySystem : public ISystem {
public:
    void Update(EntityManager& entityManager, std::vector<EventEntry>&, bool, float) override {
        TransformHierarchy::Update(entityManager);
    }
};

struct PointLightComponent : public IComponent {
    glm::vec3 color = glm::vec3(1.0f);
    float     intensity = 1.0f;   // candelas
    float     radius = 10.0f;
    float     sourceRadius = 0.15f; // physical size of the emitter (world units): sets the shadow penumbra width
    bool      castShadows = true;
};

// A row/set of unshadowed point lights sharing one colour, intensity and radius, at `offsets` from the entity's
// Transform position (world axes: not rotated or scaled with it). For lights that only make sense together, such as
// the even strip along a laser wall: one entity carries them all, instead of one entity per light, because every ECS
// query scans all entities (each extra entity costs in every system, every frame). RenderSystem expands it into
// individual lights; intensity <= 0 sends none.
struct PointLightGroupComponent : public IComponent {
    std::vector<glm::vec3> offsets;
    glm::vec3 color = glm::vec3(1.0f);
    float     intensity = 0.0f;
    float     radius = 10.0f;
};

// Only the first entity carrying this component is used by RenderSystem; extras are silently ignored.
struct DirectionalLightComponent : public IComponent {
    glm::vec3 direction = glm::normalize(glm::vec3(-0.3f, -1.0f, -0.5f)); // world-space, points TOWARD the scene
    glm::vec3 color = glm::vec3(1.0f);
    float     intensity = 1.0f;   // lux (scene-scale)
    float     angularRadius = 0.015f; // radians the light's disc spans: shadows soften by this x the occluder distance
    bool      castShadows = true;
    float     contactShadowLength = 0.5f;   // reach of the contact shadows (ContactShadows.hpp), world units; 0 = none
};

// Sky cube map that RenderSystem turns into the global environment map (image-based lighting: ambient light and
// reflections for every surface, see RenderSystem_Environment.cpp). It is also the background of the reflection probe
// captures. Set by the game when it builds its scene (InitECSRenderer); only the first entity carrying it is used.
// Without one (or if a face fails to load) the sky is black: probes still work, everything else gets no ambient.
//
// The sky comes either from six face images or from one panorama (the format HDRI sites publish), as asset names
// listed in the scene's .ntfg:
//   faces:    GL order +X, -X, +Y, -Y, +Z, -Z, square and all the same size, authored the usual skybox way: +Y is up,
//             each image as seen from inside the cube, first row = top.
//   equirect: one equirectangular (latitude/longitude) panorama, 2:1, +Y up: top row = straight up, bottom row = straight
//             down, its centre column looking toward -Z and +X to the right of it. Converted to a cube map on load
//             (faces width / 4 wide, at most 2048). Takes precedence over faces when set.
// .hdr images are read as linear HDR radiance; anything else (.png, .jpg...) as sRGB, converted to linear. (.exr is
// not supported: convert it to .hdr.)
// The values are radiance in the lights' units: irradiance from a uniform sky of radiance L is pi * L, so an LDR sky
// near white is far brighter than a sun of intensity 1. Scale it with `intensity`.
// Changing any field (or the directional light) re-builds the environment and re-captures every probe: fine once per
// level, not per frame. Changing `faces` / `equirect` also re-loads the images.
struct EnvironmentSkyComponent : public IComponent {
    std::array<std::string, 6> faces;
    std::string equirect;
    float     intensity = 1.0f;
    glm::vec3 upAxis = glm::vec3(0.0f, 1.0f, 0.0f);   // world direction the cube map's +Y (its "up") is turned to
    float     rotationDegrees = 0.0f;                  // then spun this much around that axis
    bool      drawBackground = true;                   // skybox: seen wherever the frame has no geometry (else black)

    // faces = <base>_px<ext>, <base>_nx<ext>, <base>_py<ext>, <base>_ny<ext>, <base>_pz<ext>, <base>_nz<ext>.
    void setFaces(const std::string& base, const std::string& ext)
    {
        static const char* kSuffix[6] = { "_px", "_nx", "_py", "_ny", "_pz", "_nz" };
        for (int i = 0; i < 6; ++i) faces[i] = base + kSuffix[i] + ext;
        equirect.clear();
    }

    void setEquirect(const std::string& panorama)
    {
        equirect = panorama;
        faces = {};
    }
};

// Reflection probe: RenderSystem renders the static scene into a cube map from this entity's Transform position and
// prefilters it like the sky, so surfaces inside `boxMin..boxMax` reflect the actual level (floor, pillars, lava...)
// instead of just the sky. Captured once when it appears (and again when the probes, the sky or the env map settings
// change, or when `recapture` is set). Only MeshComponents with reflectionProbeVisible are drawn into it: moving
// objects would stay frozen in the reflections where they were at capture time.
// boxMin..boxMax is the influence volume: near its faces the probe fades out over blendDistance into neighbouring
// probes, or the sky (so neighbours should overlap by about blendDistance). The parallax box is the proxy of the
// captured geometry: reflections are re-projected as if the scene lay on its faces, which keeps them anchored to the
// walls/floor as the camera moves; fit it to the room (left empty, min >= max, it is the influence box).
struct ReflectionProbeComponent : public IComponent {
    glm::vec3 boxMin = glm::vec3(-10.0f);
    glm::vec3 boxMax = glm::vec3(10.0f);
    float     blendDistance = 5.0f;
    bool      parallaxCorrection = true;
    glm::vec3 parallaxBoxMin = glm::vec3(0.0f);
    glm::vec3 parallaxBoxMax = glm::vec3(0.0f);
    float     captureNear = 0.1f;
    float     captureFar = 1000.0f;
    bool      recapture = false;         // set to force a new capture next frame (cleared by RenderSystem)
};


// How the camera and the film treat the scene's image (Render pipeline/Passes/Tonemapper.hpp): part of the look of a
// level, unlike RenderSettings, which is the player's. The first one found applies; without any, or with these
// defaults, the image is left alone. May change every frame.
struct PostProcessComponent : public IComponent {
    // Exposure, in stops (+1 = twice as bright), over the setting. With autoExposure the scene's average brightness is
    // brought to middle grey, moving at most from minEV to maxEV stops, at these speeds (per second).
    float exposureCompensation = 0.0f;
    bool  autoExposure = false;
    float autoExposureMinEV = -2.0f, autoExposureMaxEV = 2.0f;
    float autoExposureBrightenSpeed = 1.5f, autoExposureDarkenSpeed = 3.0f;

    // Grading. 1 = unchanged.
    glm::vec3 tint = glm::vec3(1.0f);
    float saturation = 1.0f;
    float contrast = 1.0f;
    // Colour lookup table: an image asset (listed in the scene's .ntfg) with N slices of N x N side by side, e.g. 1024x32,
    // red growing to the right, green downwards, blue from slice to slice. Grade a screenshot with the neutral strip
    // pasted on it in any image editor and export the strip.
    std::string lut;
    float lutStrength = 1.0f;

    // Lens and film, 0 = off .. 1 = strong.
    float vignette = 0.0f;              // darkening of the corners...
    float vignetteRadius = 0.5f;        // ...from this far out (0 = the centre, 1 = the corner)
    float chromaticAberration = 0.0f;
    float grain = 0.0f;

    // The scene holds display colours, not light (2D games, sprites, UI-like scenes): no tonemapping curve, the exact
    // sRGB encoding instead, so an image's pixels reach the screen unchanged (with the player's brightness at 100 %).
    // Bloom and the grading above still apply if set.
    bool displayReferred = false;
};

// An image projected onto the opaque surfaces inside a box: burns, marks, signs, puddles... (Render pipeline/Passes/
// DecalPass.hpp). The box is the Transform's: a cube of side 1 times its scale, the image over its X (right) and Y (up),
// seen from its +Z side. Keep Z thin: whatever passes through the box gets painted, moving objects too. Materials with the
// default shader take it; others by mixing engine/decals.glsl in. May change every frame.
struct DecalComponent : public IComponent {
    bool        enabled = true;
    std::string colorMap;                            // image asset (listed in the scene's .ntfg), alpha = opacity; none: a soft round stain
    std::string normalMap;                           // tangent-space, OpenGL style (green up); none: the surface's normal stays
    glm::vec4   color = glm::vec4(1.0f);             // times the image, linear; a = opacity
    glm::vec3   emissive = glm::vec3(0.0f);          // light it gives off, times its colour (up to 64)
    float       normalStrength = 1.0f;
    float       roughness = 0.8f, metallic = 0.0f;
    float       materialOpacity = 1.0f;              // how much of those two replaces the surface's, over the opacity
    float       angleFade = 0.2f;                    // not on surfaces turned further than this from +Z (cosine)
    int         order = 0;                           // higher = on top
};

// Fog that scatters the scene's lights: shafts of sun between occluders, halos around lamps, mist over the ground
// (Render pipeline/Passes/VolumetricFog.hpp). The first one found applies. May change every frame.
struct VolumetricFogComponent : public IComponent {
    // Share of light lost per world unit at baseHeight: 0.01 hides about two thirds of what is 100 units away.
    float     density = 0.01f;
    // It thins out upwards from baseHeight (distance along upAxis), to a third every heightFalloff units; 0 = the same
    // everywhere.
    glm::vec3 upAxis = glm::vec3(0.0f, 1.0f, 0.0f);
    float     baseHeight = 0.0f;
    float     heightFalloff = 0.0f;
    glm::vec3 albedo = glm::vec3(1.0f);      // colour of the fog itself: the light it scatters is multiplied by it
    // Where the light goes: 0 = everywhere alike, towards 1 = onwards (a glow when looking at the source), < 0 = back.
    float     anisotropy = 0.3f;
    glm::vec3 ambient = glm::vec3(0.0f);     // light from no source in particular...
    float     skyAmbient = 1.0f;             // ...plus this much of the sky's average (EnvironmentSkyComponent)
    float     directionalLightScale = 1.0f;  // how strongly it picks up each kind of light
    float     pointLightScale = 1.0f;
    float     maxDistance = 200.0f;          // the grid's reach from the camera; further away there is no more fog
};

class Camera : public IComponent {
public:
    enum class ProjectionType {
        PERSPECTIVE,
        ORTHOGRAPHIC
    };

    Camera()
        : fov(45.0f)
        , aspectRatio(16.0f / 9.0f)
        , nearPlane(0.1f)
        , farPlane(100.0f)
        , projectionType(ProjectionType::PERSPECTIVE)
        , target(0.0f, 0.0f, 0.0f)
        , up(0.0f, 1.0f, 0.0f)
        , projectionMatrix(1.0f)
        , viewMatrix(1.0f)
        , projectionDirty(true)
        , viewDirty(true)
    {
        updateProjectionMatrix();
    }

    void setPerspective(float fovDegrees, float aspect, float n, float f) {
        fov = fovDegrees;
        aspectRatio = aspect;
        nearPlane = n;
        farPlane = f;
        projectionType = ProjectionType::PERSPECTIVE;
        projectionDirty = true;
    }

    void setOrthographic(float left, float right, float bottom, float top, float n, float f) {
        orthoLeft = left;
        orthoRight = right;
        orthoBottom = bottom;
        orthoTop = top;
        nearPlane = n;
        farPlane = f;
        projectionType = ProjectionType::ORTHOGRAPHIC;
        projectionDirty = true;
    }

    void updateAspectRatio(float aspect) {
        aspectRatio = aspect;
        projectionDirty = true;
    }

    void setTarget(const glm::vec3& tgt) {
        target = tgt;
        viewDirty = true;
    }

    void setUp(const glm::vec3& upVec) {
        up = upVec;
        viewDirty = true;
    }

    const glm::vec3& getTarget() const { return target; }
    const glm::vec3& getUp() const { return up; }

    const glm::mat4& getProjectionMatrix() {
        if (projectionDirty) {
            updateProjectionMatrix();
            projectionDirty = false;
        }
        return projectionMatrix;
    }

    const glm::mat4& getViewMatrix() {
        if (viewDirty) {
            viewDirty = false;
            // View matrix will be updated by CameraSystem using Transform
        }
        return viewMatrix;
    }

    // Called by CameraSystem
    void setViewMatrix(const glm::mat4& view) {
        viewMatrix = view;
    }

    // The next frame is a different shot, not this one a moment later (a jump to another place or target): effects that
    // reuse the previous frame (temporal anti-aliasing, motion blur...) start over instead of mixing the two.
    void cut() { cutPending = true; }
    // RenderSystem, once per frame.
    bool consumeCut() { const bool c = cutPending; cutPending = false; return c; }

    void markViewDirty() {
        viewDirty = true;
    }

    bool isViewDirty() const {
        return viewDirty;
    }

    // Called by CameraSystem: offsets position/target sideways and rolls `up` according to the current trauma, then decays it.
    void applyShake(glm::vec3& position, glm::vec3& tgt, glm::vec3& upVec, float dt) {
        if (shakeTrauma <= 0.0f) return;

        shakeTime += dt;
        const float s = shakeTrauma * shakeTrauma;

        const glm::vec3 forward = glm::normalize(tgt - position);
        const glm::vec3 right = glm::normalize(glm::cross(forward, upVec));
        const glm::vec3 camUp = glm::cross(right, forward);

        const float t = shakeTime * shakeFrequency;
        const glm::vec3 offset = (right * ShakeNoise(t, 1) + camUp * ShakeNoise(t, 2)) * (s * shakeMaxOffset);
        position += offset;
        tgt += offset;

        const float roll = glm::radians(ShakeNoise(t, 3) * s * shakeMaxRollDeg);
        upVec = glm::vec3(glm::rotate(glm::mat4(1.0f), roll, forward) * glm::vec4(upVec, 0.0f));

        shakeTrauma = std::max(0.0f, shakeTrauma - shakeDecay * dt);
    }

    float getFov() const { return fov; }
    float getAspectRatio() const { return aspectRatio; }
    float getNearPlane() const { return nearPlane; }
    float getFarPlane() const { return farPlane; }
    ProjectionType getProjectionType() const { return projectionType; }

	bool getIsResized() const { return isResized; }
	void setIsResized(bool resized) { isResized = resized; }

    // --- Shake (trauma model) -------------------------------------------------
    // Trauma in [0,1] is added by impacts/explosions and decays on its own. The displayed shake is trauma^2 (so small hits are subtle and big ones violent), driven by smooth noise. CameraSystem applies it on top of the Transform each frame without modifying the Transform, so gameplay code that repositions the camera keeps working.
    void  addTrauma(float amount) { shakeTrauma = std::min(1.0f, shakeTrauma + amount); }
    float getTrauma() const { return shakeTrauma; }

    float shakeMaxOffset = 0.5f;     // world units at trauma = 1
    float shakeMaxRollDeg = 2.0f;    // degrees at trauma = 1
    float shakeFrequency = 24.0f;    // noise samples per second
    float shakeDecay = 1.4f;         // trauma lost per second

private:

    bool isResized;
    float fov;
    float aspectRatio;
    float nearPlane;
    float farPlane;
    ProjectionType projectionType;

    float orthoLeft, orthoRight, orthoBottom, orthoTop;

    glm::vec3 target;
    glm::vec3 up;

    glm::mat4 projectionMatrix;
    glm::mat4 viewMatrix;

    bool projectionDirty;
    bool viewDirty;
    bool cutPending = false;

    float shakeTrauma = 0.0f;
    float shakeTime = 0.0f;

    // Smooth 1-D value noise in [-1,1]; `seed` decorrelates the axes.
    static float ShakeNoise(float t, int seed) {
        auto lattice = [seed](int k) {
            unsigned x = static_cast<unsigned>(k) * 374761393u + static_cast<unsigned>(seed) * 668265263u;
            x = (x ^ (x >> 13)) * 1274126177u;
            return static_cast<float>((x ^ (x >> 16)) & 0xFFFFu) / 32767.5f - 1.0f;
        };
        const int   i = static_cast<int>(std::floor(t));
        float       f = t - static_cast<float>(i);
        f = f * f * (3.0f - 2.0f * f);
        return lattice(i) + (lattice(i + 1) - lattice(i)) * f;
    }

    void updateProjectionMatrix() {
        if (projectionType == ProjectionType::PERSPECTIVE) {
            // Clip z in [0, w] (Vulkan, D3D, Metal): depth 0 at the near plane.
            projectionMatrix = glm::perspectiveRH_ZO(glm::radians(fov), aspectRatio, nearPlane, farPlane);
        } else {
            projectionMatrix = glm::orthoRH_ZO(orthoLeft, orthoRight, orthoBottom, orthoTop, nearPlane, farPlane);
        }
    }
};

class Playable : public IComponent {
public:
    int playerId;
    InputBlob input;
    bool isLocal = false;
    // Display name of the player driving this entity (its client id / nickname); empty until the server sends it, and
    // offline. Filled from IGameLogic::SetPlayerNames: by IECSGameLogic in the logic world, by IECSGameRenderer in the
    // render world. Not part of the game state.
    std::string name;
    // Server only: the server time this player was looking at when it produced the input of this tick (VIEW_TIME_SCALE
    // units, already clamped; VIEW_TIME_UNKNOWN offline or before the first stamped input). Pass it to
    // CollisionSystem's queries for actions that should be lag-compensated. Not part of the game state.
    int viewTime = VIEW_TIME_UNKNOWN;

    Playable() : playerId(-1), input(MakeZeroInputBlob()), isLocal(false) {}
    Playable(int pid, InputBlob input, bool isLocal) : playerId(pid), input(input), isLocal(isLocal) {}
};

class CameraSystem : public ISystem {
public:
    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override {

        auto query = entityManager.CreateQuery<Camera, Transform>();

        for (auto [entity, camera, transform] : query) {

            if (camera && transform) {
                glm::vec3 position = transform->getWorldPosition();   // a camera may hang from something
                glm::vec3 target = camera->getTarget();
                glm::vec3 up = camera->getUp();

                // Scene frozen (F9 with --debug): the shake holds its current offset.
                camera->applyShake(position, target, up, SceneFreeze::AnimDt(deltaTime));

                glm::mat4 viewMatrix = glm::lookAt(position, target, up);
                camera->setViewMatrix(viewMatrix);
            }
        }
    }
};



#endif // ECS_COMMON_H