#pragma once
// What every mesh shader of the engine agrees on: which slots belong to the FRAME group (lights, shadows, environment:
// RenderSystem binds it once per viewpoint) and to the SURFACE group (a submesh's textures and glTF factors, built at
// load, MeshSurfaces.hpp), the vertex layouts, and the pipelines built from them.
//
// The numbers are the layout(set, binding) of the shaders (see DefaultShader.hpp).

#include "Render/RenderIncludes.hpp"

namespace RenderLayouts
{
    // Set 0, the frame group
    inline constexpr int kUboFrame = 0, kUboDirLight = 1;
    inline constexpr int kSsboLights = 2, kSsboShadows = 3, kSsboEnvProbes = 4, kSsboLightGrid = 5;
    inline constexpr int kTexPointShadow = 6;      // samplerCubeArray, raw depth
    inline constexpr int kTexPointShadowCmp = 7;   // samplerCubeArrayShadow
    inline constexpr int kTexDirShadow = 8;        // sampler2DArray, raw depth
    inline constexpr int kTexDirShadowCmp = 9;     // sampler2DArrayShadow
    inline constexpr int kTexSSAO = 10;            // sampler2D
    inline constexpr int kTexEnvPrefiltered = 11;  // samplerCubeArray
    inline constexpr int kTexEnvBrdfLut = 12;      // sampler2D
    inline constexpr int kTexFog = 13;             // sampler3D
    inline constexpr int kTexContactShadow = 14;   // sampler2D, full resolution
    inline constexpr int kTexDecals = 15;          // sampler2DArray, full resolution (DecalPass.hpp)
    // Set 1, the surface group
    inline constexpr int kTexAlbedo = 0, kTexNormal = 1, kTexMetalRough = 2, kTexOcclusion = 3, kTexEmissive = 4;
    inline constexpr int kUboFactors = 5;

    rhi::BindGroupLayout Frame();
    rhi::BindGroupLayout Surface();
    // Every program a mesh is drawn with, the engine's and the game's.
    rhi::ProgramLayout   MeshProgram();

    // Vertex of a MeshBuffer (binding 0; binding 1 = the same layout for last frame's position, location 4), and the same
    // plus one InstancedVariant::Instance per instance.
    const rhi::VertexLayout& Mesh();
    const rhi::VertexLayout& MeshInstanced();

    // A pass meshes are drawn in: its fixed-function state and target formats. The same pair always gives the same id.
    int MeshPass(const rhi::RenderState& state, const rhi::TargetFormats& targets);
    // The pipeline that draws meshes with `program` in that pass, built the first time it is asked for.
    rhi::Pipeline MeshPipeline(rhi::Program program, int pass, bool instanced);

    // Render thread, before the device goes (Mesh::ReleaseDefaultMaterial).
    void Release();
}
