#pragma once
// DECALS: images projected onto whatever surface is inside a box (DecalComponent): burns, marks, signs, puddles. They are
// laid in a buffer of their own (colour, normal, roughness and metalness, emission of every pixel, and how much of the
// surface's each replaces) between the GBuffer and the lighting. Lit materials then mix it into their surface with
// engine/decals.glsl before they shade, so a decal takes lights, shadows and reflections like the surface itself, and
// costs its own pixels and nothing per mesh. The GBuffer is updated too, for the screen-space effects.

#include "PassUtils.hpp"
#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include <string>
#include <unordered_map>
#include <vector>

class DecalPass
{
public:
    void Init();
    void Release();
    void ReleaseTargets();

    // The decals that can be seen (visible(centre, radius)), in drawing order. False: none, and nothing else to do this
    // frame.
    template <typename Visible>
    bool Gather(EntityManager& em, Visible&& visible)
    {
        m_draws.clear();
        auto query = em.CreateQuery<DecalComponent, Transform>();
        for (auto [entity, decal, transform] : query) {
            if (!decal->enabled || decal->color.a <= 0.0f) continue;
            const glm::mat4 box = transform->getModelMatrix();
            const glm::vec3 size(glm::length(glm::vec3(box[0])), glm::length(glm::vec3(box[1])), glm::length(glm::vec3(box[2])));
            if (std::min(size.x, std::min(size.y, size.z)) < 1e-5f) continue;
            if (visible(glm::vec3(box[3]), 0.5f * glm::length(size))) m_draws.push_back({ *decal, box });
        }
        SortDraws();
        return !m_draws.empty();
    }
    // After the GBuffer, whose textures it corrects.
    void Execute(const FrameContext& ctx, rhi::Texture normalRoughness, rhi::Texture material, rhi::Texture albedo);

    // sampler2DArray with the layers of engine/decals.glsl. Null: no decals in this frame.
    rhi::Texture Result() const { return m_active ? m_buffer : rhi::Texture{}; }

    static constexpr const char* IncludeKey = "engine/decals.glsl";
    static const char* const IncludeSource;

private:
    struct Draw { DecalComponent decal; glm::mat4 box; };
    void SortDraws();
    rhi::Texture Map(const std::string& asset);

    rhi::Pipeline m_decalPipe, m_normalPipe, m_materialPipe, m_albedoPipe;
    rhi::Buffer   m_cube;
    rhi::Texture  m_buffer;                    // RGBA8 x 4 layers
    rhi::Texture  m_normalCopy, m_materialCopy;
    std::unordered_map<std::string, rhi::Texture> m_maps;   // by asset; the failed ones too, as null
    std::vector<Draw> m_draws;
    bool m_active = false;
};
