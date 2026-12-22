#include "SpriteRenderer.hpp"
#include "Render/Sprites/SpriteComponent.hpp"
#include "Render/Mesh.hpp"
#include "Render/Material.hpp"
#include "Render/RenderLayouts.hpp"
#include "../DrawUniforms.hpp"
#include "../MaterialFactors.hpp"
#include "Animation/AnimationLibrary.hpp"
#include "ecs/ecs_common.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include "stb_image.h"
#include <algorithm>
#include <cstring>

namespace
{
    const char* const kUnlitVert = R"GLSL(
        #version 450
        layout(location = 0) in vec3 aPos;
        layout(location = 1) in vec2 aUV;
        layout(location = 2) in vec4 aColor;
        layout(set = 2, binding = 0, std140) uniform Pass { mat4 uViewProjection; };
        layout(location = 0) out vec2 vUV;
        layout(location = 1) out vec4 vColor;
        void main()
        {
            vUV = aUV;
            vColor = aColor;
            gl_Position = uViewProjection * vec4(aPos, 1.0);
        }
    )GLSL";

    const char* const kUnlitFrag = R"GLSL(
        #version 450
        layout(location = 0) in vec2 vUV;
        layout(location = 1) in vec4 vColor;
        layout(set = 1, binding = 0) uniform sampler2D uAlbedoTex;
        layout(location = 0) out vec4 FragColor;
        void main()
        {
            vec4 c = texture(uAlbedoTex, vUV) * vColor;
            if (c.a <= 0.002) discard;
            FragColor = c;
        }
    )GLSL";

    struct UnlitVertex { glm::vec3 pos; glm::vec2 uv; glm::vec4 color; };
    static_assert(sizeof(UnlitVertex) == 36, "UnlitVertex layout");

    struct UnlitPass { glm::mat4 viewProjection; };

    bool EndsWith(const std::string& s, const char* suffix)
    {
        const size_t n = std::strlen(suffix);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; ++i)
            if (std::tolower(static_cast<unsigned char>(s[s.size() - n + i])) != suffix[i]) return false;
        return true;
    }

    constexpr uint64_t kKeepUnusedFrames = 300;   // an image nobody shows is freed after this many frames
}

void SpriteRenderer::Init()
{
    rhi::Device& d = rhi::D();
    m_unlitProgram = d.CreateProgram({ { rhi::ShaderStage::Vertex, kUnlitVert }, { rhi::ShaderStage::Fragment, kUnlitFrag } },
        RenderLayouts::MeshProgram(), "spriteUnlit");
    if (m_unlitProgram) {
        rhi::GraphicsPipelineDesc p;
        p.program = m_unlitProgram;
        p.vertices = { { { 0, 0, rhi::VertexFormat::Float3, 0 }, { 1, 0, rhi::VertexFormat::Float2, 12 },
                         { 2, 0, rhi::VertexFormat::Float4, 20 } },
                       { { 0, static_cast<uint32_t>(sizeof(UnlitVertex)), false } } };
        p.state = rhi::RenderState::Blended(rhi::BlendFactor::SrcAlpha, rhi::BlendFactor::OneMinusSrcAlpha);
        p.state.srcAlpha = rhi::BlendFactor::Zero;   // the target's alpha stays (as for transparent meshes)
        p.state.dstAlpha = rhi::BlendFactor::One;
        p.state.depthFunc = rhi::CompareOp::LessEqual;
        p.state.cull = rhi::CullMode::None;
        p.targets = rhi::TargetFormats::Color(rhi::Format::RGBA16F, rhi::Format::D32F);
        p.debugName = "spriteUnlit";
        m_unlitPipe = d.CreateGraphicsPipeline(p);
    }

    rhi::SamplerDesc nearest = rhi::SamplerDesc::NearestClamp();
    m_nearest = d.CreateSampler(nearest);
    rhi::SamplerDesc linear = rhi::SamplerDesc::LinearClamp();
    linear.mipFilter = rhi::MipFilter::Linear;
    m_linear = d.CreateSampler(linear);

    auto px = [](uint8_t r, uint8_t g, uint8_t b) {
        const uint8_t v[4] = { r, g, b, 255 };
        return rhi::CreateTexture2D(rhi::Format::RGBA8, 1, 1, 1, rhi::SamplerDesc::NearestClamp(), rhi::PixelFormat::RGBA8, v, "SpriteFallback");
    };
    m_white = px(255, 255, 255);
    m_black = px(0, 0, 0);
    m_flatNormal = px(128, 128, 255);
    const MaterialFactors::Block unlit{};
    m_unlitFactors = d.CreateBuffer(sizeof(unlit), rhi::BufferUniform, rhi::BufferMemory::Static, &unlit, "SpriteFactors");
}

void SpriteRenderer::Release()
{
    for (auto& [k, s] : m_surfaces) { rhi::Release(s.group); rhi::Release(s.factors); }
    m_surfaces.clear();
    for (auto& [k, i] : m_images) rhi::Release(i.texture);
    m_images.clear();
    m_items.clear();
    rhi::Release(m_unlitPipe);
    rhi::Release(m_unlitProgram);
    rhi::Release(m_nearest);
    rhi::Release(m_linear);
    rhi::Release(m_white);
    rhi::Release(m_black);
    rhi::Release(m_flatNormal);
    rhi::Release(m_unlitFactors);
}

const SpriteRenderer::Image* SpriteRenderer::LoadImage(const std::string& name, bool srgb)
{
    const std::string key = name + (srgb ? "|srgb" : "|linear");
    auto it = m_images.find(key);
    if (it != m_images.end()) {
        it->second.lastUsed = m_frame;
        return it->second.failed ? nullptr : &it->second;
    }
    Image img;
    img.lastUsed = m_frame;
    auto blob = AssetManager::instance().loadAsset<BlobData>(name);
    if (!blob || !blob->bytes || blob->bytes->empty()) {
        Debug::Error("Sprites") << "image '" << name << "' not found; is it listed in the scene's .ntfg?\n";
        if (blob) AssetManager::instance().unloadAsset<BlobData>(name);
        img.failed = true;
        m_images.emplace(key, img);
        return nullptr;
    }
    int w = 0, h = 0, comp = 0;
    stbi_uc* data = stbi_load_from_memory(blob->bytes->data(), static_cast<int>(blob->bytes->size()), &w, &h, &comp, 4);
    AssetManager::instance().unloadAsset<BlobData>(name);
    if (!data) {
        Debug::Error("Sprites") << "image '" << name << "' could not be decoded\n";
        img.failed = true;
        m_images.emplace(key, img);
        return nullptr;
    }
    // Every level: pixel art is sampled from level 0 only (nearest, no mip filter); smooth sprites minify with mips.
    int mips = 1;
    for (int s = std::max(w, h); s > 1; s /= 2) ++mips;
    rhi::TextureDesc d;
    d.format = srgb ? rhi::Format::SRGB8_A8 : rhi::Format::RGBA8;
    d.width = w;
    d.height = h;
    d.mips = mips;
    d.sampler = rhi::SamplerDesc::LinearClamp();
    d.debugName = "Sprite";
    img.texture = rhi::D().CreateTexture(d);
    rhi::D().UploadTexture(img.texture, 0, 0, 0, 0, w, h, rhi::PixelFormat::RGBA8, data);
    rhi::D().GenerateMips(img.texture);
    stbi_image_free(data);
    img.size = { w, h };
    return &m_images.emplace(key, img).first->second;
}

rhi::BindGroup SpriteRenderer::SurfaceFor(const Item& item)
{
    // One group per image, sampler and (lit) material values.
    std::string key = std::to_string(item.image->texture.id) + (item.nearest ? "n" : "l");
    MaterialFactors::Block f{};
    if (item.lit) {
        f.baseColor = item.color;
        f.emissive = glm::vec4(item.emissive, 1.0f);
        f.metallic = item.metallic;
        f.roughness = item.roughness;
        f.alphaMode = MaterialFactors::Blend;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "L%u|%g,%g,%g,%g|%g,%g,%g|%g,%g", item.normal ? item.normal->texture.id : 0u,
            f.baseColor.r, f.baseColor.g, f.baseColor.b, f.baseColor.a, f.emissive.r, f.emissive.g, f.emissive.b, f.metallic, f.roughness);
        key += buf;
    }
    auto it = m_surfaces.find(key);
    if (it != m_surfaces.end()) { it->second.lastUsed = m_frame; return it->second.group; }

    Surface s;
    s.lastUsed = m_frame;
    rhi::Device& d = rhi::D();
    if (item.lit) s.factors = d.CreateBuffer(sizeof(f), rhi::BufferUniform, rhi::BufferMemory::Static, &f, "SpriteFactors");
    const rhi::Sampler sampler = item.nearest ? m_nearest : m_linear;
    using E = rhi::BindEntry;
    using namespace RenderLayouts;
    s.group = d.CreateBindGroup(RenderLayouts::Surface(), {
        E::Tex(kTexAlbedo, item.image->texture, sampler),
        E::Tex(kTexNormal, item.normal ? item.normal->texture : m_flatNormal, sampler),
        E::Tex(kTexMetalRough, m_white),
        E::Tex(kTexOcclusion, m_white),
        E::Tex(kTexEmissive, m_white),
        E::Ubo(kUboFactors, item.lit ? s.factors : m_unlitFactors) });
    return m_surfaces.emplace(key, s).first->second.group;
}

bool SpriteRenderer::Gather(EntityManager& em, const FrameContext& ctx)
{
    ++m_frame;
    m_items.clear();

    // Free what nobody has shown for a while (between passes: here).
    for (auto it = m_surfaces.begin(); it != m_surfaces.end();)
        if (m_frame - it->second.lastUsed > kKeepUnusedFrames) { rhi::Release(it->second.group); rhi::Release(it->second.factors); it = m_surfaces.erase(it); }
        else ++it;
    for (auto it = m_images.begin(); it != m_images.end();)
        if (m_frame - it->second.lastUsed > kKeepUnusedFrames) { rhi::Release(it->second.texture); it = m_images.erase(it); }
        else ++it;

    if (!em.IsComponentTypeRegistered<SpriteComponent>()) return false;
    const glm::mat4 viewProjection = ctx.projection * ctx.view;
    const glm::mat3 cameraRotation = glm::transpose(glm::mat3(ctx.view));   // camera axes in the world
    const glm::vec3 viewDir = -cameraRotation[2];

    auto query = em.CreateQuery<SpriteComponent, Transform>();
    for (auto [entity, s, t] : query) {
        if (!s->enabled || s->sheet.empty() || s->color.a <= 0.0f) continue;

        // The sheet (and for a plain image, a one-frame sheet once its size is known).
        const std::string key = s->sheet + "|" + s->image;
        const bool isSheet = EndsWith(s->sheet, ".json");
        if (s->loadedKey != key) {
            s->loadedKey = key;
            s->loadedSheet.reset();
            if (isSheet) {
                if (Anim::AnimationSetPtr set = Anim::Library::Set(s->sheet)) s->loadedSheet = set->sheet;
            }
        }
        if (isSheet && !s->loadedSheet) continue;
        const std::string imageName = !s->image.empty() ? s->image : isSheet ? s->loadedSheet->image : s->sheet;
        const Image* image = LoadImage(imageName, true);
        if (!image) continue;
        if (!s->loadedSheet) s->loadedSheet = Anim::SpriteSheetData::Grid(imageName, image->size, 1, 1, 0.1f);
        const Anim::SpriteSheetData& sheet = *s->loadedSheet;
        if (sheet.frames.empty()) continue;
        const Anim::SpriteFrame& fr = sheet.frames[std::clamp(s->frame, 0, static_cast<int>(sheet.frames.size()) - 1)];

        Item it;
        it.image = image;
        it.lit = s->lit;
        it.normal = s->lit && !s->normalMap.empty() ? LoadImage(s->normalMap, false) : nullptr;
        it.nearest = s->filter == SpriteComponent::Filter::Nearest || (s->filter == SpriteComponent::Filter::Auto && isSheet);
        it.color = s->color;
        it.emissive = s->emissive;
        it.roughness = s->roughness;
        it.metallic = s->metallic;
        it.layer = s->sortingLayer;
        it.order = s->orderInLayer;

        // The quad in the entity's space: the trimmed rectangle where it sits in the whole frame, the pivot at the origin.
        const glm::vec2 src = glm::max(glm::vec2(fr.sourceSize), glm::vec2(1.0f));
        const glm::vec2 pivot = s->pivot.x >= 0.0f ? s->pivot : sheet.hasPivot ? sheet.pivot : glm::vec2(0.5f);
        const glm::vec2 worldSize = s->size.x > 0.0f && s->size.y > 0.0f ? s->size : src / std::max(s->pixelsPerUnit, 1e-6f);
        const glm::vec2 perPixel = worldSize / src;
        float xl = (static_cast<float>(fr.offset.x) - pivot.x * src.x) * perPixel.x;
        float xr = xl + static_cast<float>(fr.rect.z) * perPixel.x;
        const float top = src.y - static_cast<float>(fr.offset.y);
        float yt = (top - pivot.y * src.y) * perPixel.y;
        float yb = yt - static_cast<float>(fr.rect.w) * perPixel.y;
        // Texture: v 0 is the image's first row (its top).
        const glm::vec2 tex = glm::max(glm::vec2(image->size), glm::vec2(1.0f));
        float u0 = fr.rect.x / tex.x, u1 = (fr.rect.x + fr.rect.z) / tex.x;
        float vTop = fr.rect.y / tex.y, vBottom = (fr.rect.y + fr.rect.w) / tex.y;
        // Flips mirror about the pivot; the corners keep their order (winding), the texture turns.
        if (s->flipX) { const float a = -xr, b = -xl; xl = a; xr = b; std::swap(u0, u1); }
        if (s->flipY) { const float a = -yt, b = -yb; yb = a; yt = b; std::swap(vTop, vBottom); }
        it.local[0] = { xl, yb, 0.0f };
        it.local[1] = { xr, yb, 0.0f };
        it.local[2] = { xr, yt, 0.0f };
        it.local[3] = { xl, yt, 0.0f };
        it.uv[0] = { u0, vBottom };
        it.uv[1] = { u1, vBottom };
        it.uv[2] = { u1, vTop };
        it.uv[3] = { u0, vTop };
        it.tangent = { s->flipX ? -1.0f : 1.0f, 0.0f, 0.0f };
        it.handedness = s->flipX != s->flipY ? -1.0f : 1.0f;

        // Its matrix, turned to the camera for billboards.
        glm::mat4 model = t->getModelMatrix();
        if (s->billboard != SpriteComponent::Billboard::None) {
            const glm::vec3 pos(model[3]);
            const glm::vec3 scale(glm::length(glm::vec3(model[0])), glm::length(glm::vec3(model[1])), glm::length(glm::vec3(model[2])));
            glm::mat3 r;
            if (s->billboard == SpriteComponent::Billboard::Full) r = cameraRotation;
            else {
                const glm::vec3 up = glm::normalize(glm::vec3(model[1]));
                glm::vec3 toCamera = ctx.cameraPos - pos;
                toCamera -= up * glm::dot(toCamera, up);
                if (glm::length(toCamera) < 1e-5f) toCamera = -viewDir - up * glm::dot(-viewDir, up);
                const glm::vec3 z = glm::normalize(toCamera);
                r = glm::mat3(glm::normalize(glm::cross(up, z)), up, z);
            }
            model = glm::mat4(1.0f);
            model[0] = glm::vec4(r[0] * scale.x, 0.0f);
            model[1] = glm::vec4(r[1] * scale.y, 0.0f);
            model[2] = glm::vec4(r[2] * scale.z, 0.0f);
            model[3] = glm::vec4(pos, 1.0f);
        }
        it.model = model;
        for (int k = 0; k < 4; ++k) it.corners[k] = glm::vec3(model * glm::vec4(it.local[k], 1.0f));

        // Culled when all four corners are beyond the same side of the view.
        bool outside[5] = { true, true, true, true, true };
        for (int k = 0; k < 4; ++k) {
            const glm::vec4 p = viewProjection * glm::vec4(it.corners[k], 1.0f);
            outside[0] &= p.x < -p.w;
            outside[1] &= p.x > p.w;
            outside[2] &= p.y < -p.w;
            outside[3] &= p.y > p.w;
            outside[4] &= p.w <= 0.0f;
        }
        if (outside[0] || outside[1] || outside[2] || outside[3] || outside[4]) continue;
        const glm::vec3 c = 0.25f * (it.corners[0] + it.corners[1] + it.corners[2] + it.corners[3]);
        it.depth = glm::dot(c - ctx.cameraPos, viewDir);
        m_items.push_back(it);
    }

    std::stable_sort(m_items.begin(), m_items.end(), [](const Item& a, const Item& b) {
        if (a.layer != b.layer) return a.layer < b.layer;
        if (a.order != b.order) return a.order < b.order;
        return a.depth > b.depth;
    });
    // Groups (and their factor buffers) are made here, between passes.
    for (const Item& it : m_items) SurfaceFor(it);
    return !m_items.empty();
}

void SpriteRenderer::Draw(const FrameContext& ctx, int litPass)
{
    rhi::Device& d = rhi::D();
    const glm::mat4 viewProjection = ctx.projection * ctx.view;
    static std::vector<UnlitVertex> vertices;   // render thread only
    for (size_t i = 0; i < m_items.size();) {
        const Item& first = m_items[i];
        if (!first.lit) {
            // A run of unlit sprites with the same image and filter: one draw.
            size_t j = i;
            vertices.clear();
            while (j < m_items.size() && !m_items[j].lit && m_items[j].image == first.image && m_items[j].nearest == first.nearest) {
                const Item& it = m_items[j];
                static const int order[6] = { 0, 1, 2, 0, 2, 3 };
                for (int k : order) vertices.push_back({ it.corners[k], it.uv[k], it.color });
                ++j;
            }
            if (m_unlitPipe) {
                d.SetPipeline(m_unlitPipe);
                d.SetBindGroup(rhi::kSetResources, SurfaceFor(first));
                d.SetConstants(rhi::ConstantSlot::Draw, UnlitPass{ viewProjection });
                d.SetVertexBuffer(0, d.AllocTransient(vertices.data(), vertices.size() * sizeof(UnlitVertex)));
                d.Draw(0, static_cast<int>(vertices.size()));
            }
            i = j;
            continue;
        }

        // Lit: the default material, alpha-blended, on a four-vertex mesh of its own.
        Material* mat = Mesh::DefaultMaterial().get();
        DrawUniforms::Block block;
        block.model = first.model;
        block.prevModel = first.model;
        block.view = ctx.view;
        block.projection = ctx.projection;
        if (mat && mat->bind(litPass, block)) {
            Vertex quad[4];
            for (int k = 0; k < 4; ++k) {
                quad[k].position = first.local[k];
                quad[k].normal = glm::vec3(0.0f, 0.0f, 1.0f);
                quad[k].uv = first.uv[k];
                quad[k].tangent = glm::vec4(first.tangent, first.handedness);
            }
            static const uint32_t indices[6] = { 0, 1, 2, 0, 2, 3 };
            const rhi::BufferSlice vb = d.AllocTransient(quad, sizeof(quad));
            d.SetBindGroup(rhi::kSetResources, SurfaceFor(first));
            d.SetVertexBuffer(0, vb);
            d.SetVertexBuffer(1, vb);
            d.SetIndexBuffer(d.AllocTransient(indices, sizeof(indices)), rhi::IndexType::UInt32);
            d.DrawIndexed(6, 0);
        }
        ++i;
    }
}
