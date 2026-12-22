#pragma once
// SPRITES (SpriteComponent): gathered, culled and sorted (sorting layer, order in layer, then back to front), drawn over
// the finished opaque scene. Unlit runs of the same image go in one draw; lit sprites are drawn one by one with the
// default PBR material in its alpha-blended form, so the lights, shadows and fog reach them like any surface.
// Images are uploaded the first time a sprite shows them and freed once no sprite has shown them for a while.

#include "PassUtils.hpp"
#include "ecs/ecs.hpp"
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class SpriteComponent;
namespace Anim { class SpriteSheetData; }

class SpriteRenderer
{
public:
    void Init();
    void Release();

    // The sprites in view, sorted. False when there are none. Loads images (between passes).
    bool Gather(EntityManager& em, const FrameContext& ctx);
    // Inside a pass on the HDR scene and its depth, with the lighting group bound (lit sprites).
    void Draw(const FrameContext& ctx, int litPass);
    int  DrawnCount() const { return static_cast<int>(m_items.size()); }

private:
    struct Image { rhi::Texture texture; glm::ivec2 size{ 0 }; uint64_t lastUsed = 0; bool failed = false; };
    struct Surface { rhi::BindGroup group; rhi::Buffer factors; uint64_t lastUsed = 0; };
    struct Item {
        glm::vec3 corners[4];     // world, counter-clockwise from bottom-left
        glm::vec2 uv[4];
        glm::vec4 color;
        glm::mat4 model;          // lit: the quad is drawn in this space
        glm::vec3 local[4];       // lit: corners in model space
        glm::vec3 tangent;        // lit: model-space +u direction
        float     handedness = 1.0f;
        const Image* image = nullptr;
        const Image* normal = nullptr;
        bool      nearest = false;
        bool      lit = false;
        glm::vec3 emissive{ 0.0f };
        float     roughness = 1.0f, metallic = 0.0f;
        int       layer = 0, order = 0;
        float     depth = 0.0f;   // distance along the view direction
    };

    const Image* LoadImage(const std::string& name, bool srgb);
    rhi::BindGroup SurfaceFor(const Item& item);

    rhi::Pipeline m_unlitPipe;
    rhi::Program  m_unlitProgram;
    rhi::Sampler  m_nearest, m_linear;
    rhi::Texture  m_white, m_black, m_flatNormal;
    rhi::Buffer   m_unlitFactors;
    std::unordered_map<std::string, Image>   m_images;
    std::unordered_map<std::string, Surface> m_surfaces;
    std::vector<Item> m_items;
    uint64_t m_frame = 0;
};
