#include "RenderSystem.hpp"
#include "OpenGL/ProgramBinaryCache.hpp"
#include <cmath>

// Dedicated video memory of the GPU running this GL context, in bytes; 0 if unknown. Defined at the end of the file
// (it pulls in windows.h/DXGI, whose macros must not reach the code above).
static long long VideoMemoryBytes();

// Shadow maps are the only allocations whose size the presets push into the gigabytes (Ultra: 16 point lights x 6 faces
// x 2048^2 x 4 B = 1.5 GB, plus 4096^2 cascades), and a scene switch briefly holds two worlds' worth. On a 2 GB GPU
// that can't fit, and the Radeon 520's driver handed out unbacked memory (garbage on screen) and then crashed instead
// of reporting GL_OUT_OF_MEMORY. Their resolution (then the shadow light count) is lowered to fit a share of the VRAM.
static long long ShadowBudgetBytes(int share)
{
    const long long vram = VideoMemoryBytes();
    return vram > 0 ? vram / share : 256LL << 20;
}

// Shader compilation helpers (static). CompileStage only records the stage: LinkProgram, which always consumes the
// stages built for its call, first looks the whole program up in the binary cache (ProgramBinaryCache.hpp) and compiles
// only on a miss. The returned "shader" is a token for that.
namespace {
struct PendingStage { GLenum type; std::string source; };
std::vector<PendingStage>& PendingStages()
{
    static std::vector<PendingStage> stages;   // render thread only
    return stages;
}
constexpr GLuint kStageToken = 0x80000000u;

GLuint CompileStageNow(GLenum type, const std::string& src)
{
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    return s;
}

void LogStageErrors(GLuint shader)
{
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        Debug::Error("RenderSystem::Shader") << log << "\n";
    }
}
}

GLuint RenderSystem::CompileStage(GLenum type, const char* src)
{
    auto& pending = PendingStages();
    pending.push_back({ type, src ? std::string(src) : std::string() });
    return kStageToken | static_cast<GLuint>(pending.size() - 1);
}

namespace {
struct UniformLocKey {
    GLuint program;
    const char* name;
    bool operator==(const UniformLocKey& o) const { return program == o.program && name == o.name; }
};
struct UniformLocKeyHash {
    size_t operator()(const UniformLocKey& k) const {
        return std::hash<const void*>()(k.name) ^ (static_cast<size_t>(k.program) * 0x9E3779B97F4A7C15ull);
    }
};
std::unordered_map<UniformLocKey, GLint, UniformLocKeyHash>& UniformLocCache()
{
    static std::unordered_map<UniformLocKey, GLint, UniformLocKeyHash> cache;   // render thread only
    return cache;
}
}

GLint RenderSystem::CachedUniformLocation(GLuint program, const char* name)
{
    auto& cache = UniformLocCache();
    const UniformLocKey key{ program, name };
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const GLint loc = glGetUniformLocation(program, name);
    cache.emplace(key, loc);
    return loc;
}

GLuint RenderSystem::LinkProgram(std::initializer_list<GLuint> stages)
{
    UniformLocCache().clear();   // the new program may get the id of a deleted one

    // The stages recorded for this call (CompileStage tokens), then the pending list is emptied for the next one.
    std::vector<PendingStage> mine;
    {
        auto& pending = PendingStages();
        for (GLuint t : stages)
            if ((t & kStageToken) && (t & ~kStageToken) < pending.size())
                mine.push_back(std::move(pending[t & ~kStageToken]));
        pending.clear();
    }
    std::vector<ProgramBinaryCache::Stage> keyStages;
    for (const PendingStage& st : mine) keyStages.push_back({ st.type, &st.source });
    const uint64_t cacheKey = ProgramBinaryCache::Key(keyStages);
    if (GLuint cached = ProgramBinaryCache::TryLoad(cacheKey))
        return cached;
    ProgramBinaryCache::EnableParallelCompile();

    // All stages queued before anything is queried: with parallel shader compile the driver works on them at once.
    std::vector<GLuint> shaders;
    for (const PendingStage& st : mine) shaders.push_back(CompileStageNow(st.type, st.source));

    GLuint prog = glCreateProgram();
    for (GLuint s : shaders) glAttachShader(prog, s);
    ProgramBinaryCache::MarkRetrievable(prog);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        for (GLuint s : shaders) LogStageErrors(s);
        char log[4096];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        Debug::Error("RenderSystem::Program") << log << "\n";
    }
    for (GLuint s : shaders) { glDetachShader(prog, s); glDeleteShader(s); }
    if (ok) ProgramBinaryCache::Store(prog, cacheKey);
    return prog;
}

void RenderSystem::InitLightSSBO()
{
    glGenBuffers(1, &m_lightSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_lightSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
        sizeof(GPUPointLight) * MAX_LIGHTS, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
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

    // At least one light's worth even with 0 shadow lights (Very Low): a 0-layer cube array and a 0-byte SSBO are legal
    // but the kind of edge case old drivers mishandle, and both stay bound every frame. 1 x 6 x 128^2 is ~400 KB.
    const int shadowSlots = std::max(1, MAX_SHADOW_LIGHTS);

    glGenTextures(1, &m_shadowCubeArray);
    glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, m_shadowCubeArray);
    glTexImage3D(GL_TEXTURE_CUBE_MAP_ARRAY, 0, GL_DEPTH_COMPONENT32F,
        m_shadowRes, m_shadowRes, shadowSlots * 6,
        0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);

    // The texture itself stays non-comparing (the PCSS blocker search reads raw depth); PCF taps go through this
    // sampler instead, so each one is a bilinear 2x2 comparison rather than a hard 0/1 step.
    glGenSamplers(1, &m_shadowCmpSampler);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glSamplerParameteri(m_shadowCmpSampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

    glGenFramebuffers(1, &m_shadowFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_shadowFBO);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadowCubeArray, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    glGenBuffers(1, &m_shadowDataSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_shadowDataSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
        sizeof(GPUShadowData) * shadowSlots, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// Single GPUDirLight struct uploaded each frame, bound to uniform buffer binding 2.
void RenderSystem::InitDirLightUBO()
{
    glGenBuffers(1, &m_dirLightUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, m_dirLightUBO);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(GPUDirLight), nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, m_dirLightUBO);

    // Per-frame lighting uniforms (FrameUniforms.hpp), filled by UploadFrameUniforms.
    glGenBuffers(1, &m_frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, m_frameUBO);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(FrameUniforms::Block), nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, FrameUniforms::kBinding, m_frameUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
}

// DEPTH32F 2-D array, one layer per cascade, + FBO (DirShadowPass attaches one layer at a time).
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

    glGenTextures(1, &m_dirShadowTex);
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_dirShadowTex);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT32F,
        res, res, cascades, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    // Outside the map counts as lit: border depth 1.0 is never in front of a receiver.
    const float borderColor[] = { 1.0f, 1.0f, 1.0f, 1.0f };
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    glTexParameterfv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BORDER_COLOR, borderColor);

    // PCF taps: bilinear 2x2 comparison per tap.
    glGenSamplers(1, &m_dirShadowCmpSampler);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    glSamplerParameterfv(m_dirShadowCmpSampler, GL_TEXTURE_BORDER_COLOR, borderColor);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glSamplerParameteri(m_dirShadowCmpSampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

    glGenFramebuffers(1, &m_dirShadowFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_dirShadowFBO);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_dirShadowTex, 0, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "Dir shadow FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
}

void RenderSystem::InitGBufferFBO()
{
    // 20 bytes/pixel: only the normal and the velocity need half-float precision; metalness, the env flag and albedo
    // fit in 8 bits.
    auto makeAttachment = [&](GLuint& tex, GLenum internalFormat, GLenum type) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat,
            m_screenW, m_screenH, 0, GL_RGBA, type, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        };

    makeAttachment(m_gbufferNormalTex, GL_RGBA16F, GL_FLOAT);
    makeAttachment(m_gbufferMaterialTex, GL_RGBA8, GL_UNSIGNED_BYTE);
    makeAttachment(m_gbufferAlbedoTex, GL_RGBA8, GL_UNSIGNED_BYTE);
    makeAttachment(m_gbufferVelocityTex, GL_RG16F, GL_FLOAT);

    glGenTextures(1, &m_gbufferDepthTex);
    glBindTexture(GL_TEXTURE_2D, m_gbufferDepthTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F,
        m_screenW, m_screenH, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &m_gbufferFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_gbufferFBO);

    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_TEXTURE_2D, m_gbufferNormalTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1,
        GL_TEXTURE_2D, m_gbufferMaterialTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2,
        GL_TEXTURE_2D, m_gbufferAlbedoTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3,
        GL_TEXTURE_2D, m_gbufferVelocityTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
        GL_TEXTURE_2D, m_gbufferDepthTex, 0);

    const GLenum drawBufs[4] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3
    };
    glDrawBuffers(4, drawBufs);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "GBuffer FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void RenderSystem::InitMSAAFBO()
{
    if (m_msaaSamples <= 1)
        return;

    glGenTextures(1, &m_msaaColorTex);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, m_msaaColorTex);
    glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, m_msaaSamples,
        GL_RGBA16F, m_screenW, m_screenH, GL_TRUE);

    glGenTextures(1, &m_msaaDepthTex);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, m_msaaDepthTex);
    glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, m_msaaSamples,
        GL_DEPTH_COMPONENT32F, m_screenW, m_screenH, GL_TRUE);

    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);

    glGenFramebuffers(1, &m_msaaFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_msaaFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_TEXTURE_2D_MULTISAMPLE, m_msaaColorTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
        GL_TEXTURE_2D_MULTISAMPLE, m_msaaDepthTex, 0);

    GLenum drawBufs[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(1, drawBufs);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "MSAA FBO incomplete (samples="
        << m_msaaSamples << ")\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void RenderSystem::InitHDRFBO()
{
    glGenTextures(1, &m_hdrColorTex);
    glBindTexture(GL_TEXTURE_2D, m_hdrColorTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F,
        m_screenW, m_screenH, 0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenTextures(1, &m_hdrDepthTex);
    glBindTexture(GL_TEXTURE_2D, m_hdrDepthTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F,
        m_screenW, m_screenH, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &m_hdrFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_hdrFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_TEXTURE_2D, m_hdrColorTex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
        GL_TEXTURE_2D, m_hdrDepthTex, 0);

    GLenum drawBufs[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(1, drawBufs);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "HDR FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void RenderSystem::InitScreenQuad()
{
    static const float kVerts[] = {
        -1.0f, -1.0f,  0.0f, 0.0f,
         3.0f, -1.0f,  2.0f, 0.0f,
        -1.0f,  3.0f,  0.0f, 2.0f,
    };

    glGenVertexArrays(1, &m_quadVAO);
    glGenBuffers(1, &m_quadVBO);

    glBindVertexArray(m_quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_quadVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kVerts), kVerts, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void RenderSystem::InitBloom()
{
    auto makeTex = [&](GLuint& tex, GLuint& fbo, int w, int h) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            Debug::Error("RenderSystem") << "Bloom FBO incomplete\n";
        };

    int bW = std::max(1, m_screenW / 2);
    int bH = std::max(1, m_screenH / 2);
    makeTex(m_bloomThreshTex, m_bloomThreshFBO, m_screenW, m_screenH);
    makeTex(m_bloomPingTex, m_bloomPingFBO, bW, bH);
    makeTex(m_bloomPongTex, m_bloomPongFBO, bW, bH);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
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

    auto makeTarget = [&](GLuint& tex, GLuint& fbo, int w, int h, GLenum internalFormat, GLenum format, GLenum type,
                          GLenum filter, const char* name) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, w, h, 0, format, type, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            Debug::Error("RenderSystem") << name << " FBO incomplete\n";
        };

    makeTarget(m_linearDepthTex, m_linearDepthFBO, m_ssaoW, m_ssaoH, GL_R32F, GL_RED, GL_FLOAT, GL_NEAREST, "Linear depth");
    if (m_ssrScale != m_ssaoScale)
        makeTarget(m_ssrLinearDepthTex, m_ssrLinearDepthFBO, m_ssrW, m_ssrH, GL_R32F, GL_RED, GL_FLOAT, GL_NEAREST, "SSR linear depth");
    makeTarget(m_ssaoTex, m_ssaoFBO, m_ssaoW, m_ssaoH, GL_R8, GL_RED, GL_UNSIGNED_BYTE, GL_NEAREST, "SSAO");
    // Bilinear: the shading pass upscales it with texture().
    makeTarget(m_ssaoBlurTex, m_ssaoBlurFBO, m_ssaoW, m_ssaoH, GL_R8, GL_RED, GL_UNSIGNED_BYTE, GL_LINEAR, "SSAO blur");
    makeTarget(m_ssrTraceTex, m_ssrTraceFBO, m_ssrW, m_ssrH, GL_RGBA16F, GL_RGBA, GL_FLOAT, GL_NEAREST, "SSR trace");

    // Motion blur. The tile size is also the max blur radius, so it follows the resolution (~same look at 1080p/4K).
    m_mbTile = std::clamp(m_screenH / 64, 8, 40);
    m_mbTilesW = std::max(1, (m_screenW + m_mbTile - 1) / m_mbTile);
    m_mbTilesH = std::max(1, (m_screenH + m_mbTile - 1) / m_mbTile);
    auto makeSized = [&](GLuint& tex, GLuint& fbo, int w, int h, GLenum internalFormat, GLenum format,
                         GLenum filter, const char* name) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, w, h, 0, format, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            Debug::Error("RenderSystem") << name << " FBO incomplete\n";
        };
    makeSized(m_mbVelocityTex, m_mbVelocityFBO, m_screenW, m_screenH, GL_RG16F, GL_RG, GL_NEAREST, "Motion blur velocity");
    makeSized(m_mbTileMaxTex, m_mbTileMaxFBO, m_mbTilesW, m_mbTilesH, GL_RG16F, GL_RG, GL_NEAREST, "Motion blur tile max");
    makeSized(m_mbNeighborMaxTex, m_mbNeighborMaxFBO, m_mbTilesW, m_mbTilesH, GL_RG16F, GL_RG, GL_NEAREST, "Motion blur neighbour max");
    // Bilinear: the gather samples it at fractional positions along the blur.
    makeSized(m_mbSourceTex, m_mbSourceFBO, m_screenW, m_screenH, GL_RGBA16F, GL_RGBA, GL_LINEAR, "Motion blur source");

    // Start fully unoccluded so nothing reads garbage before the first SSAOPass.
    glBindFramebuffer(GL_FRAMEBUFFER, m_ssaoBlurFBO);
    glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

    // SSR scene copy: immutable storage, only the mips the SSR shader reads (lod <= 5 at full res, 4 at half, 3 at
    // quarter: the blurriest mip covers the same screen area at any scale); glGenerateMipmap then doesn't waste time on
    // the tiny ones.
    const int fullChain = 1 + (int)std::floor(std::log2((float)std::max(m_ssrW, m_ssrH)));
    const int scaleLevels = (m_ssrScale >= 4) ? 2 : (m_ssrScale >= 2 ? 1 : 0);
    m_ssrSceneMips = std::max(1, std::min(fullChain, 6 - scaleLevels));

    glGenTextures(1, &m_ssrSceneTex);
    glBindTexture(GL_TEXTURE_2D, m_ssrSceneTex);
    glTexStorage2D(GL_TEXTURE_2D, m_ssrSceneMips, GL_RGBA16F, m_ssrW, m_ssrH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &m_ssrSceneFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_ssrSceneFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_ssrSceneTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "SSR scene FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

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
    // glDelete* ignores 0 names, so the SSR linear depth (only built when the scales differ) can go in unconditionally.
    GLuint fbos[] = { m_linearDepthFBO, m_ssrLinearDepthFBO, m_ssaoFBO, m_ssaoBlurFBO, m_ssrTraceFBO, m_ssrSceneFBO,
                      m_mbVelocityFBO, m_mbTileMaxFBO, m_mbNeighborMaxFBO, m_mbSourceFBO };
    GLuint texs[] = { m_linearDepthTex, m_ssrLinearDepthTex, m_ssaoTex, m_ssaoBlurTex, m_ssrTraceTex, m_ssrSceneTex,
                      m_mbVelocityTex, m_mbTileMaxTex, m_mbNeighborMaxTex, m_mbSourceTex };
    glDeleteFramebuffers(10, fbos);
    glDeleteTextures(10, texs);
    m_linearDepthFBO = m_ssrLinearDepthFBO = m_ssaoFBO = m_ssaoBlurFBO = m_ssrTraceFBO = m_ssrSceneFBO = 0;
    m_linearDepthTex = m_ssrLinearDepthTex = m_ssaoTex = m_ssaoBlurTex = m_ssrTraceTex = m_ssrSceneTex = 0;
    m_mbVelocityFBO = m_mbTileMaxFBO = m_mbNeighborMaxFBO = m_mbSourceFBO = 0;
    m_mbVelocityTex = m_mbTileMaxTex = m_mbNeighborMaxTex = m_mbSourceTex = 0;
}

void RenderSystem::InitLDRFBO()
{
    glGenTextures(1, &m_ldrTex);
    glBindTexture(GL_TEXTURE_2D, m_ldrTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
        m_screenW, m_screenH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &m_ldrFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_ldrFBO);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_ldrTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << "LDR FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

// RGBA8 like the LDR target: scaling works on the tonemapped, gamma-encoded image. The nearest blit sets its own
// filter, EASU gathers and RCAS fetches texels directly, NIS samples through its own sampler object, so the filter mode
// doesn't matter; linear/clamp just matches the other screen targets. RGBA8 is also the format NIS's image store uses.
static void CreateScaleTarget(GLuint& fbo, GLuint& tex, int w, int h, const char* name)
{
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        Debug::Error("RenderSystem") << name << " FBO incomplete\n";

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void RenderSystem::EnsureScaleTargets(bool withOutput)
{
    if (m_preScaleTex == 0 || m_preScaleW != m_screenW || m_preScaleH != m_screenH) {
        glDeleteFramebuffers(1, &m_preScaleFBO);
        glDeleteTextures(1, &m_preScaleTex);
        CreateScaleTarget(m_preScaleFBO, m_preScaleTex, m_screenW, m_screenH, "Pre-scale");
        m_preScaleW = m_screenW;
        m_preScaleH = m_screenH;
    }

    if (!withOutput) {
        // Switched away from FSR/NIS: their output-size target isn't needed any more.
        glDeleteFramebuffers(1, &m_upscaleOutFBO); m_upscaleOutFBO = 0;
        glDeleteTextures(1, &m_upscaleOutTex);     m_upscaleOutTex = 0;
        m_upscaleOutW = m_upscaleOutH = 0;
        return;
    }
    if (m_upscaleOutTex == 0 || m_upscaleOutW != m_outputW || m_upscaleOutH != m_outputH) {
        glDeleteFramebuffers(1, &m_upscaleOutFBO);
        glDeleteTextures(1, &m_upscaleOutTex);
        CreateScaleTarget(m_upscaleOutFBO, m_upscaleOutTex, m_outputW, m_outputH, "Upscale output");
        m_upscaleOutW = m_outputW;
        m_upscaleOutH = m_outputH;
    }
}

void RenderSystem::DeleteScaleTargets()
{
    glDeleteFramebuffers(1, &m_preScaleFBO); m_preScaleFBO = 0;
    glDeleteTextures(1, &m_preScaleTex);     m_preScaleTex = 0;
    glDeleteFramebuffers(1, &m_upscaleOutFBO);  m_upscaleOutFBO = 0;
    glDeleteTextures(1, &m_upscaleOutTex);      m_upscaleOutTex = 0;
    m_preScaleW = m_preScaleH = m_upscaleOutW = m_upscaleOutH = 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// GPUInfo (see GPUInfo.hpp). GL has no portable memory query and the Radeon 520's driver exposes neither GL_ATI_meminfo
// nor GL_NVX_gpu_memory_info, so on Windows ask DXGI for the adapter of the GL context's vendor. Integrated GPUs report
// a small dedicated carve-out and use system memory: half of their shared memory counts too. Elsewhere: NVX (NVIDIA),
// GLX_MESA_query_renderer (Mesa), ATI_meminfo's free memory at startup (AMD proprietary), in that order. Before, Linux
// had no query at all and always assumed 256 MB (alpha test 2026-11-11: 16 shadow lights at 512 on a 6 GB NVIDIA).
// ---------------------------------------------------------------------------------------------------------------------
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#include <string>
#pragma comment(lib, "dxgi.lib")
#endif

#include "OpenGL/GPUInfo.hpp"
#include "OpenGL/GPUMemoryLog.hpp"

namespace
{
    std::string GLString(GLenum name)
    {
        const GLubyte* v = glGetString(name);
        return v ? reinterpret_cast<const char*>(v) : "";
    }

    bool Contains(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

    // -1 = the name doesn't say, 0 = dedicated, 1 = integrated.
    int IntegratedFromName(const std::string& renderer)
    {
        if (Contains(renderer, "NVIDIA") || Contains(renderer, "GeForce") || Contains(renderer, "Quadro") || Contains(renderer, "RTX"))
            return 0;
        if (Contains(renderer, "Intel"))
            return Contains(renderer, "Arc") ? 0 : 1;
        if (Contains(renderer, "Radeon") || Contains(renderer, "AMD")) {
            // Discrete Radeons carry a series in the name (RX 5500M, Pro W6600, R9 ...); APUs are "Radeon(TM) Graphics",
            // "Radeon Graphics (radeonsi, renoir...)", "Radeon Vega 8", "Radeon 610M/780M".
            if (Contains(renderer, " RX ") || Contains(renderer, "RX ") || Contains(renderer, " Pro ") || Contains(renderer, " R9 ")
                || Contains(renderer, " R7 ") || Contains(renderer, "FirePro"))
                return 0;
            return 1;
        }
        return -1;
    }

#ifdef _WIN32
    struct DxgiInfo { long long bytes = 0; long long dedicated = 0; };

    DxgiInfo QueryDxgi()
    {
        DxgiInfo out;
        const std::string vendor = GLString(GL_VENDOR);
        UINT wantId = 0;
        if (Contains(vendor, "ATI") || Contains(vendor, "AMD")) wantId = 0x1002;
        else if (Contains(vendor, "NVIDIA"))                    wantId = 0x10DE;
        else if (Contains(vendor, "Intel"))                     wantId = 0x8086;

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
            return out;

        DxgiInfo best, bestAny;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                DxgiInfo info;
                info.dedicated = static_cast<long long>(desc.DedicatedVideoMemory);
                info.bytes = info.dedicated;
                if (info.dedicated < (512LL << 20))
                    info.bytes += static_cast<long long>(desc.SharedSystemMemory) / 2;
                if (desc.VendorId == wantId && info.bytes > best.bytes) best = info;
                if (info.bytes > bestAny.bytes) bestAny = info;
            }
            adapter->Release();
        }
        factory->Release();
        return best.bytes > 0 ? best : bestAny;
    }

    const DxgiInfo& Dxgi()
    {
        static const DxgiInfo info = QueryDxgi();
        return info;
    }
#endif
}

namespace GPUInfo
{
    std::string RendererName()
    {
        static const std::string name = GLString(GL_RENDERER);
        return name;
    }

    long long VideoMemoryBytes()
    {
        static long long cached = -1;
        if (cached >= 0) return cached;
        cached = 0;
        const char* source = "unknown";

#ifdef _WIN32
        cached = Dxgi().bytes;
        source = "DXGI";
#else
        if (HasGLExtension("GL_NVX_gpu_memory_info")) {
            GLint kb = 0;
            glGetIntegerv(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &kb);
            cached = static_cast<long long>(kb) * 1024;
            source = "NVX";
        }
        if (cached <= 0) {
            // GLX_MESA_query_renderer: Mesa's video memory in MB (an integrated GPU reports what it may take from RAM).
            using QueryFn = int (*)(int attribute, unsigned int* value);
            constexpr int GLX_RENDERER_VIDEO_MEMORY_MESA = 0x8187;
            if (auto query = reinterpret_cast<QueryFn>(glfwGetProcAddress("glXQueryCurrentRendererIntegerMESA"))) {
                unsigned int mb = 0;
                if (query(GLX_RENDERER_VIDEO_MEMORY_MESA, &mb) && mb > 0) {
                    cached = static_cast<long long>(mb) << 20;
                    source = "GLX_MESA_query_renderer";
                }
            }
        }
        if (cached <= 0 && HasGLExtension("GL_ATI_meminfo")) {
            GLint tex[4] = {};
            glGetIntegerv(GL_TEXTURE_FREE_MEMORY_ATI, tex);
            if (tex[0] > 0) {
                cached = static_cast<long long>(tex[0]) * 1024;   // free at startup: close to the total
                source = "ATI_meminfo (free)";
            }
        }
#endif
        if (cached < 0) cached = 0;
        Debug::Info("RenderSystem") << "Video memory (" << source << "): " << (cached >> 20) << " MB\n";
        return cached;
    }

    bool IsIntegrated()
    {
        static int cached = -1;
        if (cached >= 0) return cached == 1;

        // The name first: a hybrid laptop has two AMD adapters, and DXGI can't tell which one runs this context.
        int integrated = IntegratedFromName(RendererName());
#ifdef _WIN32
        if (integrated < 0)
            integrated = (Dxgi().dedicated > 0 && Dxgi().dedicated < (512LL << 20)) ? 1 : 0;
#endif
        cached = integrated == 1 ? 1 : 0;
        return cached == 1;
    }
}

static long long VideoMemoryBytes() { return GPUInfo::VideoMemoryBytes(); }
