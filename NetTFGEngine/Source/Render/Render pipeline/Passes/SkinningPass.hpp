#pragma once
// SKINNING: deforms every deformable mesh (MeshDeform.hpp) that has a skeleton to follow, before anything is drawn:
// morph weights first, then the joint matrices (bone model matrix * inverse bind), into the Mesh's own vertex buffer.
// Every pass (GBuffer, shadows, shading, probes, custom materials) then draws those vertices as if they were the mesh's.
// The skeleton is the SkeletonComponent of the mesh's entity, or of MeshComponent::skeleton (clothes or armour skinned to
// a body). A compute shader where there is one; the CPU otherwise.

#include "PassUtils.hpp"
#include "ecs/ecs.hpp"

class SkinningPass
{
public:
    void Init();
    void Release();
    // Before the frame's first draw, outside any pass.
    void Execute(EntityManager& em);
    int  DeformedCount() const { return m_count; }

private:
    rhi::Pipeline m_pipe;
    int           m_count = 0;
};
