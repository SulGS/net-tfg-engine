#include "MeshSurfaces.hpp"
#include "RenderLayouts.hpp"

namespace
{
    // Shared by every mesh: they used to be 4 textures per Mesh, ~1.600 identical objects with the arena loaded.
    struct Fallbacks { rhi::Texture white, black, normal, mr; };
    Fallbacks g_fallbacks;

    rhi::Texture Create1x1(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        const uint8_t px[4] = { r, g, b, a };
        return rhi::CreateTexture2D(rhi::Format::RGBA8, 1, 1, 1, rhi::SamplerDesc::NearestClamp(), rhi::PixelFormat::RGBA8, px,
            "MeshFallback");
    }
}

namespace MeshSurfaces
{
void Init()
{
    Fallbacks& f = g_fallbacks;
    if (f.white) return;
    f.white = Create1x1(255, 255, 255, 255);   // albedo, occlusion
    f.black = Create1x1(0, 0, 0, 255);         // emissive
    f.normal = Create1x1(128, 128, 255, 255);  // flat normal
    // White like any missing glTF map: metallic and roughness are then the material's factors alone (a primitive with
    // no material gets metallic 0 there, see MeshBufferLoader).
    f.mr = Create1x1(0, 255, 255, 255);
}

void Release()
{
    rhi::Release(g_fallbacks.white);
    rhi::Release(g_fallbacks.black);
    rhi::Release(g_fallbacks.normal);
    rhi::Release(g_fallbacks.mr);
}

void Build(SubMeshRange& sm)
{
    Init();
    const Fallbacks& f = g_fallbacks;
    using E = rhi::BindEntry;
    using namespace RenderLayouts;
    const std::vector<E> entries = {
        E::Tex(kTexAlbedo, sm.diffuseTex ? sm.diffuseTex : f.white),
        E::Tex(kTexNormal, sm.normalTex ? sm.normalTex : f.normal),
        E::Tex(kTexMetalRough, sm.mrTex ? sm.mrTex : f.mr),
        E::Tex(kTexOcclusion, sm.occlusionTex ? sm.occlusionTex : f.white),
        E::Tex(kTexEmissive, sm.emissiveTex ? sm.emissiveTex : f.black),
        E::Ubo(kUboFactors, sm.factorsUBO),
    };
    if (sm.surface) rhi::D().UpdateBindGroup(sm.surface, entries);
    else            sm.surface = rhi::D().CreateBindGroup(Surface(), entries);
}
}
