#version 450

// Shared vertex shader for the volumetric glows (laser_bolt.frag, laser_charge.frag). The mesh is a UNIT SPHERE canvas
// (charge.glb) stretched by the entity transform. The fragment shader raymarches in LOCAL space, where the canvas is
// always the unit sphere, so it only needs the fragment's local position and the camera position in that space.

layout(location = 0) in vec3 aPos;

#include "engine/draw.glsl"   // uModel, uView, uProjection
layout(set = 2, binding = 2, std140) uniform GlowVertexParams {
    vec3 uCameraPosLocal; // camera in the mesh's local space, set by RenderSystem::AdditivePass (inverted on the CPU)
};

layout(location = 0) out vec3 vLocalPos; // point on the canvas sphere, unit-sphere space
layout(location = 1) out vec3 vCamLocal; // camera in the same space (constant across the mesh)

void main()
{
    vLocalPos = aPos;
    vCamLocal = uCameraPosLocal;
    gl_Position = uProjection * uView * uModel * vec4(aPos, 1.0);
}
