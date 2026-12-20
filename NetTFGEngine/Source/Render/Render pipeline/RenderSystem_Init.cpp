#include "RenderSystem.hpp"
#include "Render/GPUInfo.hpp"
#include <cmath>

// Dedicated video memory of the GPU running the RHI device, in bytes; 0 if unknown (GPUInfo).
static long long VideoMemoryBytes() { return GPUInfo::VideoMemoryBytes(); }

// Shadow maps are the only allocations whose size the presets push into the gigabytes (Ultra: 16 point lights x 6 faces
// x 2048^2 x 4 B = 1.5 GB, plus 4096^2 cascades), and a scene switch briefly holds two worlds' worth. On a 2 GB GPU
// that can't fit, and the Radeon 520's driver handed out unbacked memory (garbage on screen) and then crashed instead
// of reporting GL_OUT_OF_MEMORY. Their resolution (then the shadow light count) is lowered to fit a share of the VRAM.
static long long ShadowBudgetBytes(int share)
{
    const long long vram = VideoMemoryBytes();
    return vram > 0 ? vram / share : 256LL << 20;
}

namespace {
const char* const kFullscreenVert = R"GLSL(
    #version 450
    layout(location = 0) in vec2 aPos;
    layout(location = 1) in vec2 aUV;
    layout(location = 0) out vec2 vUV;
    void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }
)GLSL";
}

// Programs: built through the RHI (the OpenGL backend looks them up in its binary cache first; Vulkan compiles them to
// SPIR-V once and caches that). A failed build is logged with the stages' errors and leaves the pipeline null.
rhi::Pipeline RenderSystem::BuildFullscreen(const char* name, const std::string& frag, rhi::Format target,
    const rhi::RenderState& state, rhi::Format depth)
{
    rhi::GraphicsPipelineDesc d;
    d.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, kFullscreenVert }, { rhi::ShaderStage::Fragment, frag } }, {}, name);
    if (!d.program) return {};
    d.ownsProgram = true;
    d.vertices = { { { 0, 0, rhi::VertexFormat::Float2, 0 }, { 1, 0, rhi::VertexFormat::Float2, 2 * sizeof(float) } },
                   { { 0, 4 * sizeof(float), false } } };
    d.state = state;
    d.targets = rhi::TargetFormats::Color(target, depth);
    d.debugName = name;
    return rhi::D().CreateGraphicsPipeline(d);
}

rhi::Pipeline RenderSystem::BuildMesh(const char* name, const std::string& vert, const std::string& frag,
    const rhi::RenderState& state, const rhi::TargetFormats& targets, bool instanced)
{
    rhi::GraphicsPipelineDesc d;
    d.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, vert }, { rhi::ShaderStage::Fragment, frag } },
        RenderLayouts::MeshProgram(), name);
    if (!d.program) return {};
    d.ownsProgram = true;
    d.vertices = instanced ? RenderLayouts::MeshInstanced() : RenderLayouts::Mesh();
    d.state = state;
    d.targets = targets;
    d.debugName = name;
    return rhi::D().CreateGraphicsPipeline(d);
}

rhi::Pipeline RenderSystem::BuildCompute(const char* name, const std::string& source)
{
    const rhi::Program p = rhi::D().CreateProgram({ { rhi::ShaderStage::Compute, source } }, {}, name);
    return p ? rhi::D().CreateComputePipeline(p, true, name) : rhi::Pipeline{};
}

rhi::TargetFormats RenderSystem::GBufferFormats()
{
    rhi::TargetFormats t;
    t.color[0] = rhi::Format::RGBA16F;
    t.color[1] = rhi::Format::RGBA8;
    t.color[2] = rhi::Format::RGBA8;
    t.color[3] = rhi::Format::RG16F;
    t.colorCount = 4;
    t.depth = rhi::Format::D32F;
    return t;
}

// How a Material's meshes are drawn in each pass.
void RenderSystem::InitMeshPasses()
{
    using rhi::RenderState;
    using rhi::BlendFactor;
    const rhi::TargetFormats hdr = rhi::TargetFormats::Color(rhi::Format::RGBA16F, rhi::Format::D32F);
    const rhi::TargetFormats scene = rhi::TargetFormats::Color(rhi::Format::RGBA16F, rhi::Format::D32F, std::max(1, m_msaaSamples));

    m_passGBuffer = RenderLayouts::MeshPass(RenderState::Opaque(), GBufferFormats());
    m_passShading = RenderLayouts::MeshPass(RenderState::Opaque(), scene);
    m_passCapture = RenderLayouts::MeshPass(RenderState::Opaque(), hdr);

    // Over the GBuffer's depth. The material vertex shaders compute proj * view * world on the GPU while the GBuffer gets
    // a CPU-built MVP, so the same surface can land a few ULPs further here: LEQUAL plus a small bias toward the camera
    // keeps it passing (a surface really behind is far more than that away). Depth writes stay on, so a mesh the GBuffer
    // missed still occludes correctly for the passes after this one.
    RenderState reuse = RenderState::Opaque();
    reuse.depthFunc = rhi::CompareOp::LessEqual;
    reuse.depthBiasSlope = -1.0f;
    reuse.depthBiasConstant = -4.0f;
    m_passShadingReuse = RenderLayouts::MeshPass(reuse, scene);

    // Summed on the scene, so order doesn't matter.
    m_passAdditive = RenderLayouts::MeshPass(RenderState::Blended(BlendFactor::SrcAlpha, BlendFactor::One), hdr);

    // Colour: over. Alpha: the target's kept as it is.
    RenderState over = RenderState::Blended(BlendFactor::SrcAlpha, BlendFactor::OneMinusSrcAlpha);
    over.srcAlpha = BlendFactor::Zero;
    over.dstAlpha = BlendFactor::One;
    m_passTransparent = RenderLayouts::MeshPass(over, hdr);
}

void RenderSystem::InitShadowCubeArray()
{
    m_shadowRes = RenderSettings::instance().getShadowResolution();

    // VRAM cap (see ShadowBudgetBytes): a sixth of the GPU's memory for the point-light cube array. A sixth, not an
    // eighth: Ultra's 16 lights at 2048 need 1.5 GB, which an eighth only allowed from ~13 GB of VRAM up (a 12 GB RTX
    // 3060 always fell back to 1024); with a sixth it fits from ~9.2 GB.
    {
        const long long budget = ShadowBudgetBytes(6);
        auto bytes = [](int res, int lights) { return 6LL * res * res * 4 * std::max(1, lights); };
        const int wantRes = m_shadowRes, wantLights = MAX_SHADOW_LIGHTS;
        while (m_shadowRes > 256 && bytes(m_shadowRes, MAX_SHADOW_LIGHTS) > budget) m_shadowRes /= 2;
        while (MAX_SHADOW_LIGHTS > 1 && bytes(m_shadowRes, MAX_SHADOW_LIGHTS) > budget) --MAX_SHADOW_LIGHTS;
        if (m_shadowRes != wantRes || MAX_SHADOW_LIGHTS != wantLights)
            Debug::Warning("RenderSystem") << "Point shadows lowered to " << MAX_SHADOW_LIGHTS << " lights at "
                << m_shadowRes << " (asked " << wantLights << " at " << wantRes << ") to fit "
                << (budget >> 20) << " MB of VRAM\n";
    }

    // At least one light's worth even with 0 shadow lights (Very Low): a 0-layer cube array is legal but the kind of edge
    // case old drivers mishandle, and it stays bound every frame. 1 x 6 x 128^2 is ~400 KB.
    const int shadowSlots = std::max(1, MAX_SHADOW_LIGHTS);

    rhi::TextureDesc desc;
    desc.type = rhi::TextureType::CubeArray;
    desc.format = rhi::Format::D32F;
    desc.width = desc.height = m_shadowRes;
    desc.depth = shadowSlots * 6;
    desc.sampler = rhi::SamplerDesc::LinearClamp();
    desc.debugName = "PointShadowCubeArray";
    m_shadowCubeArray = rhi::D().CreateTexture(desc);

    // The texture itself stays non-comparing (the PCSS blocker search reads raw depth); PCF taps go through this
    // sampler instead, so each one is a bilinear 2x2 comparison rather than a hard 0/1 step.
    rhi::SamplerDesc cmp = rhi::SamplerDesc::LinearClamp();
    cmp.compare = true;
    cmp.compareOp = rhi::CompareOp::LessEqual;
    m_shadowCmpSampler = rhi::D().CreateSampler(cmp);

}

// DEPTH32F 2-D array, one layer per cascade (DirShadowPass renders one at a time).
void RenderSystem::InitDirShadowMap()
{
    const auto& rs = RenderSettings::instance();
    int res = rs.getDirShadowResolution();
    const int cascades = rs.getDirShadowCascades();

    // Memory cap: at most 4 x 4096^2 DEPTH32F = 256 MB (what a single 8192^2 map used before cascades), and at most a
    // sixteenth of the GPU's memory (see ShadowBudgetBytes).
    const long long budget = std::min(256LL << 20, ShadowBudgetBytes(16));
    while (res > 512 && 4LL * res * res * cascades > budget)
        res /= 2;
    if (res != rs.getDirShadowResolution())
        Debug::Warning("RenderSystem") << "Dir shadow resolution lowered to " << res << " for " << cascades
                                       << " cascades (" << (budget >> 20) << " MB VRAM cap)\n";
    m_dirShadowRes = res;
    m_dirCascadeCount = cascades;

    // Outside the map counts as lit: border depth 1.0 is never in front of a receiver.
    rhi::TextureDesc desc;
    desc.type = rhi::TextureType::Tex2DArray;
    desc.format = rhi::Format::D32F;
    desc.width = desc.height = res;
    desc.depth = cascades;
    desc.sampler.minFilter = desc.sampler.magFilter = rhi::Filter::Nearest;
    desc.sampler.wrapS = desc.sampler.wrapT = desc.sampler.wrapR = rhi::Wrap::ClampToBorder;
    desc.sampler.borderColor = glm::vec4(1.0f);
    desc.debugName = "DirShadowCascades";
    m_dirShadowTex = rhi::D().CreateTexture(desc);

    // PCF taps: bilinear 2x2 comparison per tap.
    rhi::SamplerDesc cmp;
    cmp.wrapS = cmp.wrapT = cmp.wrapR = rhi::Wrap::ClampToBorder;
    cmp.borderColor = glm::vec4(1.0f);
    cmp.compare = true;
    cmp.compareOp = rhi::CompareOp::LessEqual;
    m_dirShadowCmpSampler = rhi::D().CreateSampler(cmp);
}

// A screen-sized 2D render target.
static rhi::Texture MakeTarget(rhi::Format format, int w, int h, rhi::Filter filter, const char* name, int mips = 1)
{
    rhi::SamplerDesc s = rhi::SamplerDesc::LinearClamp();
    s.minFilter = s.magFilter = filter;
    if (mips > 1) s.mipFilter = rhi::MipFilter::Linear;
    rhi::TextureDesc d;
    d.format = format;
    d.width = w;
    d.height = h;
    d.mips = mips;
    d.sampler = s;
    d.debugName = name;
    return rhi::D().CreateTexture(d);
}

void RenderSystem::InitGBufferTargets()
{
    // 20 bytes/pixel: only the normal and the velocity need half-float precision; metalness, the env flag and albedo
    // fit in 8 bits.
    m_gbufferNormalTex   = MakeTarget(rhi::Format::RGBA16F, m_screenW, m_screenH, rhi::Filter::Nearest, "GBufferNormal");
    m_gbufferMaterialTex = MakeTarget(rhi::Format::RGBA8, m_screenW, m_screenH, rhi::Filter::Nearest, "GBufferMaterial");
    m_gbufferAlbedoTex   = MakeTarget(rhi::Format::RGBA8, m_screenW, m_screenH, rhi::Filter::Nearest, "GBufferAlbedo");
    m_gbufferVelocityTex = MakeTarget(rhi::Format::RG16F, m_screenW, m_screenH, rhi::Filter::Nearest, "GBufferVelocity");
    m_gbufferDepthTex    = MakeTarget(rhi::Format::D32F, m_screenW, m_screenH, rhi::Filter::Nearest, "GBufferDepth");
}

void RenderSystem::InitMSAATargets()
{
    if (m_msaaSamples <= 1)
        return;

    rhi::TextureDesc d;
    d.type = rhi::TextureType::Tex2DMS;
    d.width = m_screenW;
    d.height = m_screenH;
    d.samples = m_msaaSamples;
    d.format = rhi::Format::RGBA16F;
    d.debugName = "MSAAColor";
    m_msaaColorTex = rhi::D().CreateTexture(d);
    d.format = rhi::Format::D32F;
    d.debugName = "MSAADepth";
    m_msaaDepthTex = rhi::D().CreateTexture(d);
}

void RenderSystem::InitHDRTargets()
{
    m_hdrColorTex = MakeTarget(rhi::Format::RGBA16F, m_screenW, m_screenH, rhi::Filter::Linear, "HDRColor");
    m_hdrDepthTex = MakeTarget(rhi::Format::D32F, m_screenW, m_screenH, rhi::Filter::Nearest, "HDRDepth");
}

void RenderSystem::InitScreenQuad()
{
    static const float kVerts[] = {
        -1.0f, -1.0f,  0.0f, 0.0f,
         3.0f, -1.0f,  2.0f, 0.0f,
        -1.0f,  3.0f,  0.0f, 2.0f,
    };

    m_quadVBO = rhi::D().CreateBuffer(sizeof(kVerts), rhi::BufferVertex, rhi::BufferMemory::Static, kVerts, "ScreenQuad");
}

void RenderSystem::InitBloom()
{
    const int bW = std::max(1, m_screenW / 2);
    const int bH = std::max(1, m_screenH / 2);
    m_bloomThreshTex = MakeTarget(rhi::Format::RGBA16F, m_screenW, m_screenH, rhi::Filter::Linear, "BloomThreshold");
    m_bloomPingTex   = MakeTarget(rhi::Format::RGBA16F, bW, bH, rhi::Filter::Linear, "BloomPing");
    m_bloomPongTex   = MakeTarget(rhi::Format::RGBA16F, bW, bH, rhi::Filter::Linear, "BloomPong");
}

// Screen-space effect targets. SSAO and SSR at the render resolution divided by their scale setting (sizes rounded up:
// reduced pixel p covers full pixels s*p .. s*p+s-1).
// The SSAO kernel is built once: hemisphere directions (z up in tangent space) with a random length; the SSAO shader
// scales them so samples cluster near the pixel whatever sample count is in use.
void RenderSystem::InitScreenSpace()
{
    const auto& rs = RenderSettings::instance();
    m_ssaoScale = rs.getSSAOResolutionScale();
    m_ssrScale  = rs.getSSRResolutionScale();
    m_ssaoW = std::max(1, (m_screenW + m_ssaoScale - 1) / m_ssaoScale);
    m_ssaoH = std::max(1, (m_screenH + m_ssaoScale - 1) / m_ssaoScale);
    m_ssrW  = std::max(1, (m_screenW + m_ssrScale - 1) / m_ssrScale);
    m_ssrH  = std::max(1, (m_screenH + m_ssrScale - 1) / m_ssrScale);

    auto makeTarget = [&](rhi::Texture& tex, int w, int h, rhi::Format format, rhi::Filter filter, const char* name) {
        tex = MakeTarget(format, w, h, filter, name);
    };

    makeTarget(m_linearDepthTex, m_ssaoW, m_ssaoH, rhi::Format::R32F, rhi::Filter::Nearest, "Linear depth");
    if (m_ssrScale != m_ssaoScale)
        makeTarget(m_ssrLinearDepthTex, m_ssrW, m_ssrH, rhi::Format::R32F, rhi::Filter::Nearest, "SSR linear depth");
    makeTarget(m_ssaoTex, m_ssaoW, m_ssaoH, rhi::Format::R8, rhi::Filter::Nearest, "SSAO");
    // Bilinear: the shading pass upscales it with texture().
    makeTarget(m_ssaoBlurTex, m_ssaoW, m_ssaoH, rhi::Format::R8, rhi::Filter::Linear, "SSAO blur");
    makeTarget(m_ssrTraceTex, m_ssrW, m_ssrH, rhi::Format::RGBA16F, rhi::Filter::Nearest, "SSR trace");

    // Motion blur. The tile size is also the max blur radius, so it follows the resolution (~same look at 1080p/4K).
    m_mbTile = std::clamp(m_screenH / 64, 8, 40);
    m_mbTilesW = std::max(1, (m_screenW + m_mbTile - 1) / m_mbTile);
    m_mbTilesH = std::max(1, (m_screenH + m_mbTile - 1) / m_mbTile);
    makeTarget(m_mbVelocityTex, m_screenW, m_screenH, rhi::Format::RG16F, rhi::Filter::Nearest, "Motion blur velocity");
    makeTarget(m_mbTileMaxTex, m_mbTilesW, m_mbTilesH, rhi::Format::RG16F, rhi::Filter::Nearest, "Motion blur tile max");
    makeTarget(m_mbNeighborMaxTex, m_mbTilesW, m_mbTilesH, rhi::Format::RG16F, rhi::Filter::Nearest, "Motion blur neighbour max");
    // Bilinear: the gather samples it at fractional positions along the blur.
    makeTarget(m_mbSourceTex, m_screenW, m_screenH, rhi::Format::RGBA16F, rhi::Filter::Linear, "Motion blur source");

    ClearSSAO();   // fully unoccluded, so nothing reads garbage before the first SSAOPass

    // SSR scene copy: only the mips the SSR shader reads (lod <= 5 at full res, 4 at half, 3 at quarter: the blurriest
    // mip covers the same screen area at any scale); GenerateMips then doesn't waste time on the tiny ones.
    const int fullChain = 1 + (int)std::floor(std::log2((float)std::max(m_ssrW, m_ssrH)));
    const int scaleLevels = (m_ssrScale >= 4) ? 2 : (m_ssrScale >= 2 ? 1 : 0);
    m_ssrSceneMips = std::max(1, std::min(fullChain, 6 - scaleLevels));

    m_ssrSceneTex = MakeTarget(rhi::Format::RGBA16F, m_ssrW, m_ssrH, rhi::Filter::Linear, "SSR scene", m_ssrSceneMips);

    if (m_ssaoKernel.empty()) {
        // Fixed seed: the pattern is part of the look, it shouldn't change between runs.
        uint32_t state = 0x9E3779B9u;
        auto rnd = [&state]() {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            return float(state & 0xFFFFFFu) / float(0x1000000);
            };

        m_ssaoKernel.reserve(64);
        while (m_ssaoKernel.size() < 64) {
            glm::vec3 d(rnd() * 2.0f - 1.0f, rnd() * 2.0f - 1.0f, rnd());
            const float len = glm::length(d);
            if (len < 0.1f || len > 1.0f) continue; // rejection sampling keeps the hemisphere uniform
            m_ssaoKernel.push_back(d / len * rnd());
        }
    }
}

void RenderSystem::DeleteScreenSpace()
{
    for (rhi::Texture* t : { &m_linearDepthTex, &m_ssrLinearDepthTex, &m_ssaoTex, &m_ssaoBlurTex, &m_ssrTraceTex,
                             &m_ssrSceneTex, &m_mbVelocityTex, &m_mbTileMaxTex, &m_mbNeighborMaxTex, &m_mbSourceTex })
        rhi::Release(*t);
}

void RenderSystem::InitLDRTarget()
{
    m_ldrTex = MakeTarget(rhi::Format::RGBA8, m_screenW, m_screenH, rhi::Filter::Linear, "LDR");
}

// RGBA8 like the LDR target: scaling works on the tonemapped, gamma-encoded image. The nearest copy sets its own
// filter, EASU gathers and RCAS fetches texels directly, NIS samples through its own sampler object, so the filter mode
// doesn't matter; linear/clamp just matches the other screen targets. RGBA8 is also the format NIS's image store uses.
static void CreateScaleTarget(rhi::Texture& tex, int w, int h, const char* name, bool storage)
{
    rhi::TextureDesc d;
    d.format = rhi::Format::RGBA8;
    d.width = w;
    d.height = h;
    d.storage = storage;
    d.sampler = rhi::SamplerDesc::LinearClamp();
    d.debugName = name;
    tex = rhi::D().CreateTexture(d);
}

void RenderSystem::EnsureScaleTargets(bool withOutput)
{
    if (!m_preScaleTex || m_preScaleW != m_screenW || m_preScaleH != m_screenH) {
        rhi::Release(m_preScaleTex);
        CreateScaleTarget(m_preScaleTex, m_screenW, m_screenH, "Pre-scale", false);
        m_preScaleW = m_screenW;
        m_preScaleH = m_screenH;
    }

    if (!withOutput) {
        // Switched away from FSR/NIS: their output-size target isn't needed any more.
        rhi::Release(m_upscaleOutTex);
        m_upscaleOutW = m_upscaleOutH = 0;
        return;
    }
    if (!m_upscaleOutTex || m_upscaleOutW != m_outputW || m_upscaleOutH != m_outputH) {
        rhi::Release(m_upscaleOutTex);
        // Storage: NIS writes it with image stores.
        CreateScaleTarget(m_upscaleOutTex, m_outputW, m_outputH, "Upscale output", true);
        m_upscaleOutW = m_outputW;
        m_upscaleOutH = m_outputH;
    }
}

void RenderSystem::DeleteScaleTargets()
{
    rhi::Release(m_preScaleTex);
    rhi::Release(m_upscaleOutTex);
    m_preScaleW = m_preScaleH = m_upscaleOutW = m_upscaleOutH = 0;
}
