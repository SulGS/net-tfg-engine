#pragma once
// ANIMATION SYSTEM: runs in the renderer's world before the camera and RenderSystem (IECSGameRenderer adds it). Every
// frame, with the render clock (frozen with the scene, SceneFreeze):
//   1. each AnimatorComponent advances: bones and morphs into the SkeletonComponent, sprite frames into the
//      SpriteComponent, property curves onto the entity, root motion onto its Transform, events to its callback;
//   2. parented entities follow their parents (TransformHierarchy), so IK targets attached to things are current;
//   3. each IKComponent bends its skeleton's pose; model-space bone matrices are rebuilt;
//   4. the hierarchy again, so what hangs from a bone follows the final pose.
// RenderSystem then skins the meshes from the poses.
//
// Properties a curve can drive (anything else goes to AnimatorComponent::onProperty):
//   position.x/y/z, rotation.x/y/z (degrees), scale.x/y/z, scale (uniform)        Transform
//   color.r/g/b/a, flipX, flipY, frame, visible                                   SpriteComponent
//   visible, params0.x/y/z/w, params1.x/y/z/w                                     MeshComponent (instanceParams)
//   light.intensity, light.radius, light.color.r/g/b                              PointLightComponent
//   morph.<name>                                                                  SkeletonComponent morph weight

#include "ecs/ecs.hpp"

class AnimationSystem : public ISystem {
public:
    AnimationSystem();
    void Update(EntityManager& em, std::vector<EventEntry>& events, bool isServer, float deltaTime) override;

    // Registers the animation and sprite components in a world (IECSGameRenderer does it for its own).
    static void RegisterComponents(EntityManager& em);

private:
    uint64_t m_frame = 0;
};
