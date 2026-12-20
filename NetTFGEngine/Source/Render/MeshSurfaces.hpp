#pragma once
// The SURFACE bind group of a submesh: its glTF textures (1x1 stand-ins where it has no map) and factors. Built when a
// MeshBuffer is loaded and again when its textures are re-uploaded, then bound as one object by every pass that draws
// the submesh. Render thread only.

#include "Utils/AssetManager.hpp"

namespace MeshSurfaces
{
    // The stand-in textures; also created on demand by Build.
    void Init();
    void Release();

    // sm.surface from its textures and factors: created, or updated in place (every Mesh has a copy of its MeshBuffer,
    // so the handle must not change when the textures are re-uploaded).
    void Build(SubMeshRange& sm);
}
