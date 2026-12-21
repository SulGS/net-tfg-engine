#include "DecalPass.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include <algorithm>

namespace
{
    constexpr int kLayers = 4;

    struct DecalConstants {
        glm::mat4 boxToClip, worldToBox, invViewProjection;
        glm::vec4 axisX, axisY, axisZ;       // of the box, in the world; w = its size that way
        glm::vec4 normalToWorld[3];
        glm::vec4 color, emission;           // emission.w = normal strength
        float     roughness, metallic, materialOpacity, angleFade;
        int32_t   hasColorMap, hasNormalMap; float pixelAngle, pad;
        glm::vec4 cameraPos;
    };
    struct NormalConstants { glm::vec4 worldToView[3]; };
    struct NoConstants { glm::vec4 unused{ 0.0f }; };

    // DecalConstants, in both shaders.
    const char* const kHead = R"GLSL(
        #version 450
        layout(set = 2, binding = 0, std140) uniform Pass {
            mat4  uBoxToClip, uWorldToBox, uInvViewProjection;
            vec4  uAxisX, uAxisY, uAxisZ;
            mat3  uNormalToWorld;
            vec4  uColor, uEmission;
            float uRoughness, uMetallic, uMaterialOpacity, uAngleFade;
            int   uHasColorMap, uHasNormalMap;
            float uPixelAngle;
            vec4  uCameraPos;
        };
    )GLSL";

    const char* const kVert = R"GLSL(
        layout(location = 0) in vec3 aPos;
        void main() { gl_Position = uBoxToClip * vec4(aPos, 1.0); }
    )GLSL";

    // Every layer: what the decal says x how much it covers, over what was there x the rest (alpha keeps the rest).
    const char* const kFrag = R"GLSL(
        layout(location = 0) out vec4 FragColor;
        layout(location = 1) out vec4 FragNormal;
        layout(location = 2) out vec4 FragMaterial;
        layout(location = 3) out vec4 FragEmission;
        layout(set = 1, binding = 0) uniform sampler2D uDepthTex;
        layout(set = 1, binding = 1) uniform sampler2D uSurfaceNormalTex;   // GBuffer, view space
        layout(set = 1, binding = 2) uniform sampler2D uColorMap;
        layout(set = 1, binding = 3) uniform sampler2D uNormalMap;

        // The level of detail by distance. Screen derivatives would break at every edge the box falls over.
        float Lod(ivec2 size, float pixelWorld)
        {
            vec2 texels = vec2(size) / vec2(uAxisX.w, uAxisY.w) * pixelWorld;
            return log2(max(max(texels.x, texels.y), 1.0));
        }

        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            float d  = texelFetch(uDepthTex, px, 0).r;
            if (d >= 1.0) discard;
            vec4 world = uInvViewProjection * vec4((vec2(px) + 0.5) / vec2(textureSize(uDepthTex, 0)) * 2.0 - 1.0, d, 1.0);
            world /= world.w;
            vec3 local = (uWorldToBox * world).xyz;
            if (any(greaterThan(abs(local), vec3(0.5)))) discard;

            vec3  N = normalize(uNormalToWorld * texelFetch(uSurfaceNormalTex, px, 0).xyz);
            float opacity = uColor.a * smoothstep(uAngleFade, uAngleFade + 0.2, dot(N, uAxisZ.xyz));
            vec2  uv = local.xy + 0.5;
            float pixelWorld = length(world.xyz - uCameraPos.xyz) * uPixelAngle;

            vec3 color = uColor.rgb;
            if (uHasColorMap != 0)
            {
                vec4 c = textureLod(uColorMap, uv, Lod(textureSize(uColorMap, 0), pixelWorld));
                color   *= pow(max(c.rgb, vec3(0.0)), vec3(2.2));   // the image is sRGB, the texture isn't marked so
                opacity *= c.a;
            }
            else opacity *= 1.0 - smoothstep(0.5, 1.0, length(local.xy) * 2.0);   // a soft round stain
            if (opacity <= 0.002) discard;

            FragColor    = vec4(color * opacity, opacity);
            FragEmission = vec4(sqrt(clamp(uEmission.rgb * color / 64.0, 0.0, 1.0)) * opacity, opacity);
            float m = opacity * uMaterialOpacity;
            FragMaterial = vec4(uRoughness * m, uMetallic * m, 0.0, m);
            FragNormal   = vec4(0.0);
            if (uHasNormalMap != 0)
            {
                vec3 n = textureLod(uNormalMap, uv, Lod(textureSize(uNormalMap, 0), pixelWorld)).rgb * 2.0 - 1.0;
                n.xy *= uEmission.w;
                vec3 T = normalize(uAxisX.xyz - N * dot(uAxisX.xyz, N));
                vec3 B = cross(N, T) * sign(dot(cross(uAxisX.xyz, uAxisY.xyz), uAxisZ.xyz));
                FragNormal = vec4((normalize(mat3(T, B, N) * n) * 0.5 + 0.5) * opacity, opacity);
            }
        }
    )GLSL";

    const char* const kNormalFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragNormalRoughness;
        layout(set = 1, binding = 0) uniform sampler2DArray uDecalTex;
        layout(set = 1, binding = 1) uniform sampler2D uNormalTex;
        layout(set = 2, binding = 0, std140) uniform Pass { mat3 uWorldToView; };
        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            vec4 n = texelFetch(uDecalTex, ivec3(px, 1), 0), m = texelFetch(uDecalTex, ivec3(px, 2), 0);
            if (n.a * m.a >= 1.0) discard;
            vec4 s = texelFetch(uNormalTex, px, 0);
            vec3 decalN = uWorldToView * (n.rgb * 2.0 - (1.0 - n.a));
            FragNormalRoughness = vec4(normalize(s.xyz * n.a + decalN), clamp(s.w * m.a + m.r, 0.045, 1.0));
        }
    )GLSL";
    const char* const kMaterialFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragMaterial;
        layout(set = 1, binding = 0) uniform sampler2DArray uDecalTex;
        layout(set = 1, binding = 1) uniform sampler2D uMaterialTex;
        void main()
        {
            ivec2 px = ivec2(gl_FragCoord.xy);
            vec4 m = texelFetch(uDecalTex, ivec3(px, 2), 0);
            if (m.a >= 1.0) discard;
            vec4 s = texelFetch(uMaterialTex, px, 0);
            FragMaterial = vec4(s.r * m.a + m.g, s.gba);
        }
    )GLSL";
    const char* const kAlbedoFrag = R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragAlbedo;
        layout(set = 1, binding = 0) uniform sampler2DArray uDecalTex;
        void main()
        {
            vec4 c = texelFetch(uDecalTex, ivec3(ivec2(gl_FragCoord.xy), 0), 0);
            if (c.a >= 1.0) discard;
            FragAlbedo = c;
        }
    )GLSL";
}

const char* const DecalPass::IncludeSource = R"GLSL(
#ifndef ENGINE_DECALS_GLSL
#define ENGINE_DECALS_GLSL
#include "engine/frame.glsl"
// ---- Decals over this pixel (engine/decals.glsl, see Passes/DecalPass.hpp). Opaque surfaces only: the buffer is about them ----
// Layers: colour, normal, roughness + metalness, emission; a = share of the surface that is left.
layout(set = 0, binding = 15) uniform sampler2DArray uDecalTex;

// Mixes them into the surface. N in the world; `emission` is light to add.
void ApplyDecals(inout vec3 albedo, inout vec3 N, inout float roughness, inout float metallic, inout vec3 emission)
{
    if (uFrameNoise.z < 0.5) return;
    ivec2 px = ivec2(gl_FragCoord.xy);
    vec4 c = texelFetch(uDecalTex, ivec3(px, 0), 0);
    vec4 m = texelFetch(uDecalTex, ivec3(px, 2), 0);
    if (c.a * m.a >= 1.0) return;
    vec4 n = texelFetch(uDecalTex, ivec3(px, 1), 0);
    vec4 e = texelFetch(uDecalTex, ivec3(px, 3), 0);
    albedo    = albedo * c.a + c.rgb;
    N         = normalize(N * n.a + n.rgb * 2.0 - (1.0 - n.a));
    roughness = roughness * m.a + m.r;
    metallic  = metallic * m.a + m.g;
    emission += e.rgb * e.rgb * 64.0;
}
#endif
)GLSL";

void DecalPass::Init()
{
    rhi::GraphicsPipelineDesc d;
    d.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, std::string(kHead) + kVert },
        { rhi::ShaderStage::Fragment, std::string(kHead) + kFrag } }, {}, "decal");
    if (!d.program) return;
    d.ownsProgram = true;
    d.vertices = { { { 0, 0, rhi::VertexFormat::Float3, 0 } }, { { 0, 3 * sizeof(float), false } } };
    // The far side of the box, whatever is in front: works with the camera inside it, and the shader finds the surface.
    d.state.cull = rhi::CullMode::Front;
    d.state.depthClamp = true;
    d.state.blend = true;
    d.state.srcRGB = rhi::BlendFactor::One;
    d.state.dstRGB = rhi::BlendFactor::OneMinusSrcAlpha;
    d.state.srcAlpha = rhi::BlendFactor::Zero;
    d.state.dstAlpha = rhi::BlendFactor::OneMinusSrcAlpha;
    d.targets.colorCount = kLayers;
    for (int i = 0; i < kLayers; ++i) d.targets.color[i] = rhi::Format::RGBA8;
    d.debugName = "decal";
    m_decalPipe = rhi::D().CreateGraphicsPipeline(d);

    m_normalPipe = PassUtils::BuildFullscreen("decalNormal", kNormalFrag, rhi::Format::RGBA16F);
    m_materialPipe = PassUtils::BuildFullscreen("decalMaterial", kMaterialFrag, rhi::Format::RGBA8);
    rhi::RenderState over;
    over.blend = true;
    over.srcRGB = rhi::BlendFactor::One;
    over.dstRGB = rhi::BlendFactor::SrcAlpha;
    over.srcAlpha = rhi::BlendFactor::Zero;
    over.dstAlpha = rhi::BlendFactor::One;
    m_albedoPipe = PassUtils::BuildFullscreen("decalAlbedo", kAlbedoFrag, rhi::Format::RGBA8, over);

    // A unit cube, faces counter-clockwise from outside.
    static const int kFaces[6][4] = { { 0, 4, 6, 2 }, { 1, 3, 7, 5 }, { 0, 1, 5, 4 }, { 2, 6, 7, 3 }, { 0, 2, 3, 1 }, { 4, 5, 7, 6 } };
    std::vector<glm::vec3> v;
    for (const auto& f : kFaces)
        for (int i : { 0, 1, 2, 0, 2, 3 })
            v.push_back(glm::vec3(f[i] & 1 ? 0.5f : -0.5f, f[i] & 2 ? 0.5f : -0.5f, f[i] & 4 ? 0.5f : -0.5f));
    m_cube = rhi::D().CreateBuffer(v.size() * sizeof(glm::vec3), rhi::BufferVertex, rhi::BufferMemory::Static, v.data(), "DecalBox");
}

void DecalPass::ReleaseTargets()
{
    m_active = false;
    for (rhi::Texture* t : { &m_buffer, &m_normalCopy, &m_materialCopy }) rhi::Release(*t);
}

void DecalPass::Release()
{
    ReleaseTargets();
    for (rhi::Pipeline* p : { &m_decalPipe, &m_normalPipe, &m_materialPipe, &m_albedoPipe }) rhi::Release(*p);
    rhi::Release(m_cube);
    for (const auto& [name, tex] : m_maps)
        if (tex) AssetManager::instance().unloadAsset<TextureID>(name);
    m_maps.clear();
    m_draws.clear();
}

void DecalPass::SortDraws()
{
    std::stable_sort(m_draws.begin(), m_draws.end(), [](const Draw& a, const Draw& b) { return a.decal.order < b.decal.order; });
}

rhi::Texture DecalPass::Map(const std::string& asset)
{
    if (asset.empty()) return {};
    auto it = m_maps.find(asset);
    if (it != m_maps.end()) return it->second;
    rhi::Texture tex;
    if (auto handle = AssetManager::instance().loadAsset<TextureID>(asset)) tex = handle->value;
    else Debug::Error("DecalPass") << "Decal image '" << asset << "' not found; is it listed in the scene's .ntfg?\n";
    return m_maps[asset] = tex;
}

void DecalPass::Execute(const FrameContext& ctx, rhi::Texture normalRoughness, rhi::Texture material, rhi::Texture albedo)
{
    m_active = false;
    if (!m_decalPipe || !m_normalPipe || !m_materialPipe || !m_albedoPipe || !m_cube || m_draws.empty()) return;
    using E = rhi::BindEntry;
    rhi::Device& d = rhi::D();

    rhi::TextureDesc t;
    t.type = rhi::TextureType::Tex2DArray;
    t.format = rhi::Format::RGBA8;
    t.width = ctx.size.x;
    t.height = ctx.size.y;
    t.depth = kLayers;
    t.sampler = rhi::SamplerDesc::NearestClamp();
    t.debugName = "Decals";
    PassUtils::EnsureTexture(m_buffer, t);
    for (const Draw& draw : m_draws) { Map(draw.decal.colorMap); Map(draw.decal.normalMap); }   // loads between passes

    rhi::RenderPassDesc pass;
    pass.name = "Decals";
    for (int i = 0; i < kLayers; ++i) {
        rhi::ColorTarget c;
        c.texture = m_buffer;
        c.layer = i;
        c.load = rhi::LoadOp::Clear;
        c.clear = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        pass.colors.push_back(c);
    }
    pass.reads = { ctx.depth, normalRoughness };
    d.BeginRenderPass(pass);
    d.SetPipeline(m_decalPipe);
    d.SetVertexBuffer(0, m_cube);
    const glm::mat4 viewProjection = ctx.projection * ctx.view;
    DecalConstants c{};
    c.invViewProjection = glm::inverse(viewProjection);
    const glm::mat3 normalToWorld = glm::transpose(glm::mat3(ctx.view));
    for (int i = 0; i < 3; ++i) c.normalToWorld[i] = glm::vec4(normalToWorld[i], 0.0f);
    c.pixelAngle = 2.0f / (ctx.projection[1][1] * static_cast<float>(ctx.size.y));
    c.cameraPos = glm::vec4(ctx.cameraPos, 1.0f);
    for (const Draw& draw : m_draws) {
        auto axis = [&](int i) {
            const float length = glm::length(glm::vec3(draw.box[i]));
            return glm::vec4(glm::vec3(draw.box[i]) / length, length);
        };
        c.boxToClip = viewProjection * draw.box;
        c.worldToBox = glm::inverse(draw.box);
        c.axisX = axis(0);
        c.axisY = axis(1);
        c.axisZ = axis(2);
        c.color = draw.decal.color;
        c.emission = glm::vec4(draw.decal.emissive, draw.decal.normalStrength);
        c.roughness = draw.decal.roughness;
        c.metallic = draw.decal.metallic;
        c.materialOpacity = draw.decal.materialOpacity;
        c.angleFade = draw.decal.angleFade;
        const rhi::Texture color = Map(draw.decal.colorMap), normal = Map(draw.decal.normalMap);
        c.hasColorMap = color ? 1 : 0;
        c.hasNormalMap = normal ? 1 : 0;
        d.SetResources(rhi::kSetResources, { E::Tex(0, ctx.depth), E::Tex(1, normalRoughness), E::Tex(2, color), E::Tex(3, normal) });
        d.SetConstants(rhi::ConstantSlot::Draw, c);
        d.Draw(0, 36);
    }
    d.EndRenderPass();
    m_active = true;

    // The same surface for the effects that look at the GBuffer.
    PassUtils::EnsureTarget(m_normalCopy, rhi::Format::RGBA16F, ctx.size.x, ctx.size.y, rhi::Filter::Nearest, "Decal normal copy");
    PassUtils::EnsureTarget(m_materialCopy, rhi::Format::RGBA8, ctx.size.x, ctx.size.y, rhi::Filter::Nearest, "Decal material copy");
    d.CopyTexture(normalRoughness, 0, 0, 0, 0, m_normalCopy, 0, 0, 0, 0, ctx.size.x, ctx.size.y);
    d.CopyTexture(material, 0, 0, 0, 0, m_materialCopy, 0, 0, 0, 0, ctx.size.x, ctx.size.y);
    NormalConstants n{};
    for (int i = 0; i < 3; ++i) n.worldToView[i] = glm::vec4(glm::vec3(ctx.view[i]), 0.0f);
    PassUtils::Fullscreen(ctx.quad, "Decal normal", normalRoughness, m_normalPipe,
        { E::Tex(0, m_buffer), E::Tex(1, m_normalCopy) }, n, rhi::LoadOp::Load);
    PassUtils::Fullscreen(ctx.quad, "Decal material", material, m_materialPipe,
        { E::Tex(0, m_buffer), E::Tex(1, m_materialCopy) }, NoConstants{}, rhi::LoadOp::Load);
    PassUtils::Fullscreen(ctx.quad, "Decal albedo", albedo, m_albedoPipe, { E::Tex(0, m_buffer) }, NoConstants{}, rhi::LoadOp::Load);
}
