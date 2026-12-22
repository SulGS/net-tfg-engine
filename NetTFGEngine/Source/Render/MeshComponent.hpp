#ifndef MESH_COMPONENT_HPP
#define MESH_COMPONENT_HPP

// Kept out of ecs/ecs_common.hpp so the shared/headless ECS (and GameServer) never sees Mesh, and through it OpenGL.

#include <memory>
#include "ecs/ecs.hpp"
#include "Render/Mesh.hpp"

class MeshComponent : public IComponent {
public:
    std::unique_ptr<Mesh> mesh;
    bool enabled;
	bool castShadows = true;
	// Light-only mesh (beams, glows). Skipped by GBuffer/shadow/opaque passes and summed by RenderSystem::AdditivePass:
	// (SRC_ALPHA, ONE), depth test without write, so order doesn't matter. Unlit shader: it gets the
	// per-draw block (DrawUniforms.hpp) and, if it has the parameter, uCameraPos; of the frame group only the
	// camera and the fog (engine/fog.glsl), no lights or shadows.
	bool additive = false;
	// Drawn into reflection probe captures (see ReflectionProbeComponent). Turn off for anything that moves.
	bool reflectionProbeVisible = true;
	// Two free vec4 per mesh that its shader reads as INSTANCE_PARAMS0/1 (Render pipeline/InstancedVariant.hpp): per
	// instance in a batched draw, as uInstanceParams0/1 otherwise. Lets meshes sharing one Material differ (the laser
	// beams' power/warning/flash) and still be drawn in one call.
	glm::vec4 instanceParams[2] = { glm::vec4(0.0f), glm::vec4(0.0f) };
	// Skinned / morphed glb (Render/MeshDeform.hpp): the entity whose SkeletonComponent poses it. NULL_ENTITY = this
	// entity's own. Clothes, armour or hair skinned to a body point at the body's entity.
	Entity skeleton = NULL_ENTITY;
    MeshComponent() : mesh(nullptr), enabled(true), castShadows(true) {}
    MeshComponent(Mesh* m) : mesh(m), enabled(true), castShadows(true) {}
};

#endif // MESH_COMPONENT_HPP
