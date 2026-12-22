#include "RenderSystem.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stb_image.h>

// Environment lighting (image-based lighting). What every lit material samples through EnvLighting.hpp:
//
//   1. BRDF LUT (once, Init): the GGX specular BRDF integrated over the hemisphere for each (NdotV, roughness), as a
//      scale and bias applied to F0 - the second factor of Karis' split sum.
//   2. Sky (layer 0): EnvironmentSkyComponent's cube map (six image assets, or one equirectangular panorama converted
//      on the GPU, chosen by the game), loaded into a float cube map once, resampled into the capture cube (oriented
//      and scaled as the component says), then prefiltered.
//   3. Probes (layers 1..N): the static scene rendered from each ReflectionProbeComponent into the capture cube (with
//      the sky behind it and lit by the sky's environment), then prefiltered. A few per frame until all are done.
//
// "Prefiltered" = the first factor of the split sum: for each mip m of the array, the capture convolved with the GGX
// lobe of perceptual roughness m / (mips - 1) (importance sampled, reading the capture's own mips by the sample's
// solid angle so a few hundred samples don't sparkle on small bright spots: filtered importance sampling, Krivanek &
// Colbert 2008). The diffuse part is 9 spherical harmonics coefficients per layer, projected on the CPU from a 32x32
// mip of the capture.
//
// Nothing here runs per frame once the maps are built: EnvironmentPass only compares hashes and uploads the probe
// data (a few KB).

namespace {

    constexpr int kBrdfLutSize = 256;
    constexpr int kBrdfLutSamples = 1024;
    constexpr int kPrefilterSamples = 256;   // enough with filtered importance sampling (no sparkles)
    constexpr int kMinEnvMipSize = 8;      // last prefiltered mip: 8x8 faces is already a fully rough blur
    constexpr int kSHSampleSize = 32;      // capture mip read back for the SH projection
    // Captures per frame while some are pending: each is 6 scene renders (+ their shadow cascades), a prefilter and
    // a small readback. Two keeps a mid-match recapture (a tile dropping out) to a few short frames, not one long one.
    constexpr int kProbesPerFrame = 2;          // while filling probes never captured (the load / match start)
    constexpr int kRecaptureFacesPerFrame = 2;  // a recapture (tile dropped) spread over frames: 3 frames per probe
    constexpr int kCaptureLights = 48;          // nearest lights a capture is shaded with
    constexpr int kMaxPendingSH = 8;

    // GL cube face order (+X, -X, +Y, -Y, +Z, -Z): view direction and up vector of each face's capture camera. The
    // same convention as ShadowPass, and the one FaceDir() (shaders and CPU) inverts.
    const glm::vec3 kFaceDir[6] = {
        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 },
    };
    const glm::vec3 kFaceUp[6] = {
        { 0, -1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, -1, 0 }, { 0, -1, 0 },
    };

    // Direction through texel (u, v) in [-1, 1] of a cube face, v growing with the texel row (= gl_FragCoord.y when
    // rendering into the face, = row order of glGetTexImage).
    glm::vec3 FaceDir(int face, float u, float v)
    {
        switch (face) {
        case 0:  return {  1.0f,   -v,   -u };
        case 1:  return { -1.0f,   -v,    u };
        case 2:  return {     u, 1.0f,    v };
        case 3:  return {     u, -1.0f,  -v };
        case 4:  return {     u,   -v, 1.0f };
        default: return {    -u,   -v, -1.0f };
        }
    }

    // FNV-1a over the values a capture depends on: a changed hash = re-render.
    struct Hasher {
        uint64_t h = 1469598103934665603ull;
        void bytes(const void* p, size_t n)
        {
            const auto* b = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
        }
        void f(float v) { bytes(&v, sizeof v); }
        void i(int64_t v) { bytes(&v, sizeof v); }
        void v3(const glm::vec3& v) { f(v.x); f(v.y); f(v.z); }
        void v4(const glm::vec4& v) { f(v.x); f(v.y); f(v.z); f(v.w); }
    };

    // Shared by the sky and prefilter shaders: the GLSL twin of FaceDir() above.
    const char* kFaceDirGLSL = R"GLSL(
        vec3 FaceDir(int face, vec2 uv)
        {
            if (face == 0) return vec3( 1.0, -uv.y, -uv.x);
            if (face == 1) return vec3(-1.0, -uv.y,  uv.x);
            if (face == 2) return vec3( uv.x,  1.0,  uv.y);
            if (face == 3) return vec3( uv.x, -1.0, -uv.y);
            if (face == 4) return vec3( uv.x, -uv.y,  1.0);
            return vec3(-uv.x, -uv.y, -1.0);
        }
    )GLSL";

    // GGX importance sampling (Hammersley points), shared by the prefilter and the LUT.
    const char* kGGXSamplingGLSL = R"GLSL(
        const float PI = 3.14159265358979;

        vec2 Hammersley(uint i, uint n)
        {
            uint b = i;
            b = (b << 16u) | (b >> 16u);
            b = ((b & 0x55555555u) << 1u) | ((b & 0xAAAAAAAAu) >> 1u);
            b = ((b & 0x33333333u) << 2u) | ((b & 0xCCCCCCCCu) >> 2u);
            b = ((b & 0x0F0F0F0Fu) << 4u) | ((b & 0xF0F0F0F0u) >> 4u);
            b = ((b & 0x00FF00FFu) << 8u) | ((b & 0xFF00FF00u) >> 8u);
            return vec2(float(i) / float(n), float(b) * 2.3283064365386963e-10);
        }

        // Half vector around N distributed as D_GGX(alpha) * NdotH.
        vec3 ImportanceSampleGGX(vec2 xi, vec3 N, float alpha)
        {
            float a2       = alpha * alpha;
            float phi      = 2.0 * PI * xi.x;
            float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a2 - 1.0) * xi.y));
            float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
            vec3  H        = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);

            vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
            vec3 T  = normalize(cross(up, N));
            vec3 B  = cross(N, T);
            return normalize(T * H.x + B * H.y + N * H.z);
        }

        float D_GGX(float NdotH, float alpha)
        {
            float a2 = alpha * alpha;
            float d  = NdotH * NdotH * (a2 - 1.0) + 1.0;
            return a2 / (PI * d * d);
        }
    )GLSL";

    // Sky cube map orientation: its +Y turned onto upAxis by the shortest rotation, then spun around upAxis. Returns
    // world -> cube map (the inverse of that rotation), what the sky shader needs to look a world direction up.
    glm::mat3 WorldToSkyRotation(const EnvironmentSkyComponent& sky)
    {
        const glm::vec3 y(0.0f, 1.0f, 0.0f);
        const glm::vec3 up = glm::length(sky.upAxis) > 1e-6f ? glm::normalize(sky.upAxis) : y;

        glm::mat4 skyToWorld(1.0f);
        const glm::vec3 axis = glm::cross(y, up);
        const float d = glm::clamp(glm::dot(y, up), -1.0f, 1.0f);
        if (glm::length(axis) > 1e-6f)
            skyToWorld = glm::rotate(glm::mat4(1.0f), std::acos(d), glm::normalize(axis));
        else if (d < 0.0f)   // upside down: any half turn about a horizontal axis
            skyToWorld = glm::rotate(glm::mat4(1.0f), glm::pi<float>(), glm::vec3(1.0f, 0.0f, 0.0f));
        skyToWorld = glm::rotate(glm::mat4(1.0f), glm::radians(sky.rotationDegrees), up) * skyToWorld;

        return glm::transpose(glm::mat3(skyToWorld));   // rotation: inverse = transpose
    }

    void HashSkyFaces(Hasher& h, const EnvironmentSkyComponent& sky)
    {
        for (const std::string& f : sky.faces) { h.bytes(f.data(), f.size()); h.i((int64_t)f.size()); }
        h.bytes(sky.equirect.data(), sky.equirect.size());
        h.i((int64_t)sky.equirect.size());
    }

    void HashSky(Hasher& h, const EnvironmentSkyComponent& sky)
    {
        HashSkyFaces(h, sky);
        h.f(sky.intensity); h.v3(sky.upAxis); h.f(sky.rotationDegrees);
    }

    float SrgbToLinear(uint8_t v)
    {
        const float c = v / 255.0f;
        return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }

} // namespace

void RenderSystem::CompileEnvironmentShaders()
{
    // Sky cube map resampled into face uFace of the bound cube target: each texel looks its world direction up in the
    // game's cube map (rotated by uWorldToSky), scaled by the component's intensity. uLod picks the source mip whose
    // texels match the target's, so a big source shrinks without aliasing (stars don't flicker in and out).
    const std::string skyFrag = std::string(R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;

        layout(set = 1, binding = 0) uniform samplerCube uSky;
        layout(set = 2, binding = 0, std140) uniform Pass {   // PassUniforms::EnvSky
            mat3  uWorldToSky;
            int   uHasSky;        // 0: no sky cube map (none set, or it failed to load): black
            int   uFace;
            int   uSize;
            float uIntensity;
            float uLod;
        };
    )GLSL") + kFaceDirGLSL + R"GLSL(
        void main()
        {
            if (uHasSky == 0) { FragColor = vec4(0.0, 0.0, 0.0, 1.0); return; }
            vec2 uv = gl_FragCoord.xy / float(uSize) * 2.0 - 1.0;
            vec3 d  = normalize(FaceDir(uFace, uv));
            vec3 c  = textureLod(uSky, uWorldToSky * d, uLod).rgb * uIntensity;
            FragColor = vec4((any(isnan(c)) || any(isinf(c))) ? vec3(0.0) : max(c, vec3(0.0)), 1.0);
        }
    )GLSL";

    // One face of one mip of the prefiltered array: the capture cube convolved with the GGX lobe of uRoughness around
    // the texel's direction (N = V = R, the split-sum assumption). Mip 0 (roughness 0) is a plain copy.
    const std::string prefilterFrag = std::string(R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;

        layout(set = 1, binding = 0) uniform samplerCube uSource;      // capture cube, full mip chain
        layout(set = 2, binding = 0, std140) uniform Pass {   // PassUniforms::EnvPrefilter
            int   uFace;
            int   uTargetSize;        // face size of the mip being written
            float uSourceSize;        // face size of the capture's mip 0
            float uRoughness;         // perceptual
            int   uSampleCount;
        };
    )GLSL") + kFaceDirGLSL + kGGXSamplingGLSL + R"GLSL(
        vec3 Fetch(vec3 dir, float lod)
        {
            vec3 c = textureLod(uSource, dir, lod).rgb;
            return (any(isnan(c)) || any(isinf(c))) ? vec3(0.0) : max(c, vec3(0.0));
        }

        void main()
        {
            vec2 uv = gl_FragCoord.xy / float(uTargetSize) * 2.0 - 1.0;
            vec3 N  = normalize(FaceDir(uFace, uv));

            if (uRoughness <= 0.0) { FragColor = vec4(Fetch(N, 0.0), 1.0); return; }

            float alpha   = uRoughness * uRoughness;
            float saTexel = 4.0 * PI / (6.0 * uSourceSize * uSourceSize);
            vec3  sum     = vec3(0.0);
            float wsum    = 0.0;
            uint  n       = uint(uSampleCount);
            for (uint i = 0u; i < n; ++i)
            {
                vec3  H     = ImportanceSampleGGX(Hammersley(i, n), N, alpha);
                float NdotH = clamp(dot(N, H), 0.0, 1.0);
                vec3  L     = normalize(2.0 * NdotH * H - N);
                float NdotL = dot(N, L);
                if (NdotL <= 0.0) continue;

                // pdf of L = D * NdotH / (4 * VdotH), and V = N here. The sample stands for a solid angle of
                // 1 / (n * pdf); reading the source mip whose texels cover that much keeps the estimate smooth.
                float pdf      = D_GGX(NdotH, alpha) * 0.25;
                float saSample = 1.0 / (float(n) * pdf + 1e-6);
                float lod      = max(0.5 * log2(saSample / saTexel) + 1.0, 0.0);

                sum  += Fetch(L, lod) * NdotL;
                wsum += NdotL;
            }
            FragColor = vec4(sum / max(wsum, 1e-6), 1.0);
        }
    )GLSL";

    // Split-sum BRDF LUT: x = NdotV, y = perceptual roughness (texel centres), RG = scale and bias of F0. Same height-
    // correlated Smith visibility as the direct lighting (DefaultShader.hpp), so both terms agree.
    // B = the Burley diffuse integrated over the hemisphere (Frostbite, Lagarde & de Rousiers 2014, "DFG" LUT): the
    // factor that turns the Lambert irradiance (SH) into Burley's. 1 would be plain Lambert. Same Fd_Burley as the
    // direct lighting; with cosine-weighted samples (pdf = NdotL / pi) the estimator f * NdotL / pdf is just the
    // product of the two Schlick terms.
    const std::string brdfFrag = std::string(R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;

        layout(set = 2, binding = 0, std140) uniform Pass {   // PassUniforms::EnvBrdf
            int uSize;
            int uSampleCount;
        };
    )GLSL") + kGGXSamplingGLSL + R"GLSL(
        float V_SmithGGXCorrelated(float NdotV, float NdotL, float alpha)
        {
            float a2   = alpha * alpha;
            float GGXV = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
            float GGXL = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
            return 0.5 / max(GGXV + GGXL, 1e-5);
        }

        float F_Schlick90(float u, float f90)
        {
            float m  = clamp(1.0 - u, 0.0, 1.0);
            float m2 = m * m;
            return 1.0 + (f90 - 1.0) * (m2 * m2 * m);
        }

        void main()
        {
            float NdotV = gl_FragCoord.x / float(uSize);
            float rough = gl_FragCoord.y / float(uSize);
            float alpha = rough * rough;

            vec3 N = vec3(0.0, 0.0, 1.0);
            vec3 V = vec3(sqrt(1.0 - NdotV * NdotV), 0.0, NdotV);

            float A = 0.0, B = 0.0;
            uint  n = uint(uSampleCount);
            for (uint i = 0u; i < n; ++i)
            {
                vec3  H     = ImportanceSampleGGX(Hammersley(i, n), N, alpha);
                float VdotH = clamp(dot(V, H), 0.0, 1.0);
                vec3  L     = 2.0 * VdotH * H - V;
                float NdotL = clamp(L.z, 0.0, 1.0);
                float NdotH = clamp(H.z, 0.0, 1.0);
                if (NdotL <= 0.0) continue;

                // f * NdotL / pdf with pdf = D * NdotH / (4 * VdotH): D cancels, leaving the visibility term.
                float Gv = V_SmithGGXCorrelated(NdotV, NdotL, alpha) * NdotL * 4.0 * VdotH / max(NdotH, 1e-5);
                float Fc = pow(1.0 - VdotH, 5.0);
                A += (1.0 - Fc) * Gv;
                B += Fc * Gv;
            }

            // Burley diffuse, cosine-weighted hemisphere samples around N = +Z.
            float Dd = 0.0;
            for (uint i = 0u; i < n; ++i)
            {
                vec2  xi    = Hammersley(i, n);
                float phi   = 2.0 * PI * xi.x;
                float cosT  = sqrt(1.0 - xi.y);
                float sinT  = sqrt(xi.y);
                vec3  L     = vec3(cos(phi) * sinT, sin(phi) * sinT, cosT);
                float NdotL = L.z;
                if (NdotL <= 0.0) continue;
                float LdotH = clamp(dot(L, normalize(V + L)), 0.0, 1.0);
                float f90   = 0.5 + 2.0 * rough * LdotH * LdotH;
                Dd += F_Schlick90(NdotL, f90) * F_Schlick90(NdotV, f90);
            }
            FragColor = vec4(A / float(n), B / float(n), Dd / float(n), 1.0);
        }
    )GLSL";

    // The sky is drawn alone into the capture cube, and behind the scene of a probe capture (that pass has a depth target).
    m_envSkyPipe = BuildFullscreen("envSky", skyFrag, rhi::Format::RGBA16F);
    m_envSkyBackPipe = BuildFullscreen("envSkyBackground", skyFrag, rhi::Format::RGBA16F, {}, rhi::Format::D32F);

    // Skybox behind the frame: at the far plane with LEQUAL, so only the samples no geometry wrote are shaded.
    {
        const char* backVert = R"GLSL(
            #version 450
            layout(location = 0) in vec2 aPos;
            layout(location = 0) out vec2 vNdc;
            void main() { vNdc = aPos; gl_Position = vec4(aPos, 1.0, 1.0); }
        )GLSL";
        const char* backFrag = R"GLSL(
            #version 450
            layout(location = 0) in vec2 vNdc;
            layout(location = 0) out vec4 FragColor;
            layout(set = 1, binding = 0) uniform samplerCube uSky;
            layout(set = 2, binding = 0, std140) uniform Pass {   // PassUniforms::SkyBackground
                mat4  uClipToSky;     // clip space -> direction in the sky cube map (no translation)
                float uIntensity;
            };
            void main()
            {
                vec4 p = uClipToSky * vec4(vNdc, 1.0, 1.0);
                vec3 c = texture(uSky, p.xyz / p.w).rgb * uIntensity;
                FragColor = vec4((any(isnan(c)) || any(isinf(c))) ? vec3(0.0) : max(c, vec3(0.0)), 1.0);
            }
        )GLSL";
        rhi::GraphicsPipelineDesc d;
        d.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, backVert }, { rhi::ShaderStage::Fragment, backFrag } }, {}, "skybox");
        if (d.program) {
            d.ownsProgram = true;
            d.vertices = { { { 0, 0, rhi::VertexFormat::Float2, 0 } }, { { 0, 4 * sizeof(float), false } } };
            d.state.depthTest = true;
            d.state.depthFunc = rhi::CompareOp::LessEqual;
            d.state.cull = rhi::CullMode::None;
            d.targets = rhi::TargetFormats::Color(rhi::Format::RGBA16F, rhi::Format::D32F, std::max(1, m_msaaSamples));
            d.debugName = "skybox";
            m_skyBackgroundPipe = rhi::D().CreateGraphicsPipeline(d);
        }
    }
    m_envPrefilterPipe = BuildFullscreen("envPrefilter", prefilterFrag, rhi::Format::RGBA16F);
    m_envBrdfPipe = BuildFullscreen("envBrdf", brdfFrag, rhi::Format::RGBA16F);

    // Equirectangular panorama -> one cube face (LoadSkyEquirect). Longitude 0 (u = 0.5, the image centre) looks
    // toward -Z with +X to its right, latitude from +Y (top row, t = 0: the image is uploaded unflipped) to -Y.
    // Explicit lod: implicit derivatives would jump across the u = 0/1 seam and read a 1-texel mip there (a line).
    const std::string equirectFrag = std::string(R"GLSL(
        #version 450
        layout(location = 0) out vec4 FragColor;

        layout(set = 1, binding = 0) uniform sampler2D uPanorama;
        layout(set = 2, binding = 0, std140) uniform Pass {   // PassUniforms::EnvEquirect
            int   uFace;
            int   uSize;
            float uLod;
        };
    )GLSL") + kFaceDirGLSL + R"GLSL(
        const float PI = 3.14159265358979;

        void main()
        {
            vec2 uv = gl_FragCoord.xy / float(uSize) * 2.0 - 1.0;
            vec3 d  = normalize(FaceDir(uFace, uv));
            vec2 st = vec2(0.5 + atan(d.x, -d.z) / (2.0 * PI),
                           acos(clamp(d.y, -1.0, 1.0)) / PI);
            vec3 c  = textureLod(uPanorama, st, uLod).rgb;
            FragColor = vec4((any(isnan(c)) || any(isinf(c))) ? vec3(0.0) : max(c, vec3(0.0)), 1.0);
        }
    )GLSL";

    m_envEquirectPipe = BuildFullscreen("envEquirect", equirectFrag, rhi::Format::RGBA16F);

    // A failed build is null (and its errors logged): EnvironmentPass then sees it missing and says which (alpha test
    // 2026-11-11: the RX 9060 XT ran without environment lighting and the log never said why).
    auto keepIfLinked = [](rhi::Pipeline pipeline, const char* what) {
        if (!pipeline)
            Debug::Error("RenderSystem") << "Environment lighting: the " << what << " shader failed to compile or link\n";
    };
    keepIfLinked(m_envSkyPipe, "sky");
    keepIfLinked(m_envPrefilterPipe, "prefilter");
    keepIfLinked(m_envBrdfPipe, "BRDF LUT");
    keepIfLinked(m_envEquirectPipe, "panorama");
}

void RenderSystem::InitEnvironment()
{
    m_envProbeData.clear();
    m_envProbeReady.clear();
    m_envProbeDirty.clear();
    m_envProbeHasSH.clear();
    m_envCapLayer = -1;
    m_envProbeCount = 0;
    m_envSkyReady = false;
    m_envSkyHash = 0;
    m_envProbeSetHash = 0;

    // BRDF LUT: depends on nothing but the BRDF, rendered once.
    // RGBA, not RGB: RGB16F isn't a required color-renderable format in GL 4.3. A spare channel.
    m_envBrdfLUT = rhi::CreateTexture2D(rhi::Format::RGBA16F, kBrdfLutSize, kBrdfLutSize, 1, rhi::SamplerDesc::LinearClamp(),
        rhi::PixelFormat::RGBA16F, nullptr, "EnvBrdfLUT");

    if (!m_envBrdfPipe)
        Debug::Error("RenderSystem") << "BRDF LUT not rendered: no BRDF shader\n";
    PassUniforms::EnvBrdf c{};
    c.size = kBrdfLutSize;
    c.sampleCount = kBrdfLutSamples;
    FullscreenPass("EnvBrdfLUT", m_envBrdfLUT, m_envBrdfPipe, {}, c, rhi::LoadOp::Clear);
}

void RenderSystem::AllocateEnvironmentMaps(int res, int layers)
{
    DeleteEnvironmentMaps();

    m_envRes = res;
    m_envLayers = layers;
    m_envMips = 1;
    while ((res >> m_envMips) >= kMinEnvMipSize) ++m_envMips;

    rhi::SamplerDesc trilinear = rhi::SamplerDesc::LinearClamp();
    trilinear.mipFilter = rhi::MipFilter::Linear;

    rhi::TextureDesc pre;
    pre.type = rhi::TextureType::CubeArray;
    pre.format = rhi::Format::RGBA16F;
    pre.width = pre.height = res;
    pre.depth = layers * 6;
    pre.mips = m_envMips;
    pre.sampler = trilinear;
    pre.debugName = "EnvPrefiltered";
    m_envPrefiltered = rhi::D().CreateTexture(pre);

    // Full chain on the capture: the prefilter reads coarser mips for wide samples, the SH projection a 32x32 one.
    rhi::TextureDesc cap;
    cap.type = rhi::TextureType::Cube;
    cap.format = rhi::Format::RGBA16F;
    cap.width = cap.height = res;
    cap.depth = 6;
    cap.mips = 1 + (int)std::floor(std::log2((float)res));
    cap.sampler = trilinear;
    cap.debugName = "EnvCaptureCube";
    m_envCaptureCube = rhi::D().CreateTexture(cap);

    // Depth for the scene captures (never sampled).
    rhi::TextureDesc depth;
    depth.format = rhi::Format::D32F;
    depth.width = depth.height = res;
    depth.sampler = rhi::SamplerDesc::NearestClamp();
    depth.debugName = "EnvCaptureDepth";
    m_envCaptureDepth = rhi::D().CreateTexture(depth);

    ReleasePendingSH();
    m_envProbeData.assign(layers, GPUEnvProbe{});
    m_envProbeReady.assign(layers, false);
    m_envProbeDirty.assign(layers, true);
    m_envProbeHasSH.assign(layers, false);
    m_envCapLayer = -1;
    m_envSkyReady = false;

    Debug::Info("RenderSystem") << "Environment maps: " << res << "x" << res << ", " << m_envMips << " mips, "
        << layers << " layer(s) (sky + " << (layers - 1) << " probe(s))\n";
}

bool RenderSystem::UpdateSkySource(const EnvironmentSkyComponent& sky, int maxFace)
{
    Hasher h;
    HashSkyFaces(h, sky);
    h.i(maxFace);
    if (h.h == m_envSkyFacesHash) return false;
    LoadSkyCubemap(sky, maxFace);
    m_envSkyFacesHash = h.h;   // also when it failed: not retried (and logged) every frame
    return true;
}

void RenderSystem::DrawSkyBackground(const glm::mat4& view, const glm::mat4& projection)
{
    if (!m_skyBackgroundOn) return;
    PassUniforms::SkyBackground c{};
    c.clipToSky = glm::mat4(m_skyBackgroundRotation) * glm::mat4(glm::transpose(glm::mat3(view))) * glm::inverse(projection);
    c.intensity = m_skyBackgroundIntensity;
    DrawFullscreen(m_skyBackgroundPipe, { rhi::BindEntry::Tex(0, m_envSkySource) }, &c, sizeof(c));
}

void RenderSystem::DeleteSkyCubemap()
{
    rhi::Release(m_envSkySource);
    m_envSkySourceSize = 0;
    m_envSkyFacesHash = 0;   // re-loaded from the assets next time
}

void RenderSystem::DeleteEnvironmentMaps()
{
    rhi::Release(m_envPrefiltered);
    rhi::Release(m_envCaptureCube);
    rhi::Release(m_envCaptureDepth);
    m_envRes = m_envMips = m_envLayers = 0;
    m_envSkyReady = false;
    m_envProbeCount = 0;
    m_envProbeData.clear();
    m_envProbeReady.clear();
    m_envProbeDirty.clear();
    m_envProbeHasSH.clear();
    m_envCapLayer = -1;
    ReleasePendingSH();
}

bool RenderSystem::EnvironmentActive() const
{
    return RenderSettings::instance().getEnvLightingEnabled() && m_envSkyReady && m_envPrefiltered && m_envBrdfLUT;
}

void RenderSystem::EnvironmentPass(EntityManager& em, EntityManager::Query<MeshComponent, Transform>& meshQuery)
{
    const auto& rs = RenderSettings::instance();

    EnvironmentSkyComponent sky{};
    bool hasSky = false;
    {
        auto skyQuery = em.CreateQuery<EnvironmentSkyComponent>();
        for (auto [entity, s] : skyQuery) { sky = *s; hasSky = true; break; }
    }
    auto setBackground = [&]() {
        m_skyBackgroundOn = hasSky && sky.drawBackground && m_envSkySource && m_skyBackgroundPipe;
        m_skyBackgroundRotation = WorldToSkyRotation(sky);
        m_skyBackgroundIntensity = std::max(sky.intensity, 0.0f);
    };
    m_skyBackgroundOn = false;

    // Off: free the maps (~110 MB at 256 with the arena's 25 probes), rebuilt from scratch when switched back on. The sky
    // cube map stays only as the skybox, at a size for low-end GPUs (17 MB instead of 67 for a 4k panorama).
    if (!rs.getEnvLightingEnabled()) {
        if (m_envPrefiltered) DeleteEnvironmentMaps();
        if (hasSky && sky.drawBackground) UpdateSkySource(sky, 512);
        else DeleteSkyCubemap();
        setBackground();
        return;
    }
    if (!m_envSkyPipe || !m_envSkyBackPipe || !m_envPrefilterPipe || !m_envBrdfLUT) {
        // Once per RenderSystem: why environment lighting is off although the settings want it.
        if (!m_envMissingWarned) {
            Debug::Error("RenderSystem") << "Environment lighting enabled but unavailable, missing:"
                << ((m_envSkyPipe && m_envSkyBackPipe) ? "" : " sky shader") << (m_envPrefilterPipe ? "" : " prefilter shader")
                << (m_envBrdfLUT ? "" : " BRDF LUT") << "\n";
            m_envMissingWarned = true;
        }
        return;
    }

    struct ProbeRef { Entity entity; ReflectionProbeComponent* probe; glm::vec3 pos; };
    std::vector<ProbeRef> probes;
    // Sky-only quality: the probes' boxes without captures, as stand-ins (see EnvLighting.hpp).
    std::vector<ReflectionProbeComponent*> standIns;
    if (!rs.getEnvProbesEnabled()) {
        auto probeQuery = em.CreateQuery<ReflectionProbeComponent, Transform>();
        for (auto [entity, probe, xf] : probeQuery) {
            if ((int)standIns.size() >= EnvLighting::kMaxProbes) break;
            standIns.push_back(probe);
        }
    }
    if (rs.getEnvProbesEnabled()) {
        auto probeQuery = em.CreateQuery<ReflectionProbeComponent, Transform>();
        for (auto [entity, probe, xf] : probeQuery) {
            if ((int)probes.size() >= EnvLighting::kMaxProbes) {
                if (!m_envProbeLimitWarned)
                    Debug::Warning("RenderSystem") << "More than " << EnvLighting::kMaxProbes
                        << " reflection probes; the rest are ignored\n";
                m_envProbeLimitWarned = true;
                break;
            }
            probes.push_back({ entity, probe, xf->getWorldPosition() });
        }
    }

    // The images, only when the face list changed (decoding six HDR faces isn't free).
    if (UpdateSkySource(sky, 2048)) m_envSkyReady = false;
    setBackground();

    const int res = rs.getEnvMapResolution();
    const int layers = 1 + (int)probes.size();
    if (!m_envPrefiltered || res != m_envRes || layers != m_envLayers)
        AllocateEnvironmentMaps(res, layers);

    Hasher skyHash;
    HashSky(skyHash, sky);
    // Not in the sky itself, but in everything the probes captured under it: a changed sun re-captures them too.
    skyHash.v4(m_cpuDirLight.directionIntensity);
    skyHash.v4(m_cpuDirLight.colorEnabled);

    Hasher setHash;
    setHash.i((int64_t)probes.size());
    for (const ProbeRef& p : probes) {
        setHash.i(p.entity);
        setHash.v3(p.pos);
        setHash.v3(p.probe->boxMin);
        setHash.v3(p.probe->boxMax);
        setHash.f(p.probe->captureNear);
        setHash.f(p.probe->captureFar);
    }

    bool skyRendered = false;
    if (!m_envSkyReady || skyHash.h != m_envSkyHash) {
        RenderSkyToCapture(sky);
        PrefilterCaptureInto(0);
        ProjectCaptureSH(m_envProbeData[0]);
        m_envProbeData[0].boxMin = glm::vec4(0.0f);
        m_envProbeData[0].boxMax = glm::vec4(0.0f);
        m_envProbeData[0].center = glm::vec4(0.0f);   // w = layer 0
        m_envSkyHash = skyHash.h;
        m_envSkyReady = true;
        skyRendered = true;
    }

    // The sky is in every probe's background and lights its contents: a new sky invalidates them all, as does any
    // change in where the probes are.
    if (skyRendered || setHash.h != m_envProbeSetHash) {
        std::fill(m_envProbeDirty.begin(), m_envProbeDirty.end(), true);
        m_envCapLayer = -1;
        if (setHash.h != m_envProbeSetHash) {
            // Other probes in these layers: their old captures and SH mean nothing now.
            std::fill(m_envProbeReady.begin(), m_envProbeReady.end(), false);
            std::fill(m_envProbeHasSH.begin(), m_envProbeHasSH.end(), false);
        }
        m_envProbeSetHash = setHash.h;
    }

    // The captures below are lit by the sky's environment (the probes' own entries come at the end).
    m_envProbeSlice = rhi::D().AllocTransient(m_envProbeData.data(), sizeof(GPUEnvProbe));

    // SH readbacks queued in earlier frames whose GPU work is done.
    PollCaptureSH(false);

    for (size_t i = 0; i < probes.size(); ++i) {
        ReflectionProbeComponent& probe = *probes[i].probe;
        if (probe.recapture) {
            // Recapture (a tile dropped nearby): the current capture stays in use until the new one is complete, so
            // the cell never flashes to the sky's reflections.
            m_envProbeDirty[i + 1] = true;
            probe.recapture = false;
        }
    }

    // Probes never captured (the match start) are filled fast, whole probes per frame; recaptures go a few faces per
    // frame, so a dropped tile doesn't cost a string of 20-60 ms frames on integrated GPUs.
    bool filling = false;
    for (size_t i = 0; i < probes.size(); ++i)
        if (!m_envProbeReady[i + 1]) { filling = true; break; }
    int faceBudget = filling ? 6 * kProbesPerFrame : kRecaptureFacesPerFrame;

    int captured = 0;
    if (m_envCapLayer > (int)probes.size()) m_envCapLayer = -1;   // its probe is gone
    while (faceBudget > 0) {
        if (m_envCapLayer < 0) {
            // Next probe to capture: never captured ones first.
            int pick = -1;
            for (size_t i = 0; i < probes.size() && pick < 0; ++i)
                if (m_envProbeDirty[i + 1] && !m_envProbeReady[i + 1]) pick = (int)i + 1;
            for (size_t i = 0; i < probes.size() && pick < 0; ++i)
                if (m_envProbeDirty[i + 1]) pick = (int)i + 1;
            if (pick < 0) break;
            m_envCapLayer = pick;
            m_envCapFace = 0;
            m_envProbeDirty[pick] = false;   // a recapture asked meanwhile sets it again
        }

        const int layer = m_envCapLayer;
        const ReflectionProbeComponent& probe = *probes[layer - 1].probe;
        const int faces = std::min(faceBudget, 6 - m_envCapFace);
        CaptureProbeScene(meshQuery, sky, probes[layer - 1].pos,
            std::max(probe.captureNear, 0.01f), std::max(probe.captureFar, probe.captureNear + 1.0f),
            m_envCapFace, faces);
        m_envCapFace += faces;
        faceBudget -= faces;

        if (m_envCapFace >= 6) {
            PrefilterCaptureInto(layer);
            QueueCaptureSH(layer);
            m_envProbeReady[layer] = true;
            m_envCapLayer = -1;
            ++captured;
        }
    }

    for (size_t i = 0; i < probes.size(); ++i) {
        const int layer = (int)i + 1;
        ReflectionProbeComponent& probe = *probes[i].probe;
        GPUEnvProbe& g = m_envProbeData[layer];
        // Used once both halves are there: the prefiltered capture and its SH (until then the sky stands in).
        if (m_envProbeReady[layer] && m_envProbeHasSH[layer]) {
            g.boxMin = glm::vec4(glm::min(probe.boxMin, probe.boxMax), std::max(probe.blendDistance, 1e-3f));
            g.boxMax = glm::vec4(glm::max(probe.boxMin, probe.boxMax), probe.parallaxCorrection ? 1.0f : 0.0f);
            const bool ownParallax = glm::all(glm::lessThan(probe.parallaxBoxMin, probe.parallaxBoxMax));
            g.parallaxMin = ownParallax ? glm::vec4(probe.parallaxBoxMin, 0.0f) : glm::vec4(glm::vec3(g.boxMin), 0.0f);
            g.parallaxMax = ownParallax ? glm::vec4(probe.parallaxBoxMax, 0.0f) : glm::vec4(glm::vec3(g.boxMax), 0.0f);
        } else {
            // Not captured yet: an inside-out box, weight 0 everywhere, so the sky stands in until it is.
            g.boxMin = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
            g.boxMax = glm::vec4(-1.0f, -1.0f, -1.0f, 0.0f);
            g.parallaxMin = g.parallaxMax = glm::vec4(0.0f);
        }
        g.center = glm::vec4(probes[i].pos, (float)layer);
    }
    m_envProbeCount = (int)probes.size();

    // Stand-ins after the sky (no layers of their own: the maps only have the sky's). Inside-out boxes for nothing
    // else, so EnvProbeWeight still works; center.w = -1 marks them.
    if (!standIns.empty()) {
        m_envProbeData.resize(1 + standIns.size());
        for (size_t i = 0; i < standIns.size(); ++i) {
            const ReflectionProbeComponent& probe = *standIns[i];
            GPUEnvProbe& g = m_envProbeData[i + 1];
            g = GPUEnvProbe{};
            g.boxMin = glm::vec4(glm::min(probe.boxMin, probe.boxMax), std::max(probe.blendDistance, 1e-3f));
            g.boxMax = glm::vec4(glm::max(probe.boxMin, probe.boxMax), 0.0f);
            g.center = glm::vec4(0.0f, 0.0f, 0.0f, -1.0f);
        }
        m_envProbeCount = (int)standIns.size();
    }

    if (captured > 0)
        Debug::Info("RenderSystem") << "Captured " << captured << " reflection probe(s)\n";

    m_envProbeSlice = rhi::D().AllocTransient(m_envProbeData.data(), (1 + m_envProbeCount) * sizeof(GPUEnvProbe));
}

void RenderSystem::DrawSkyFace(rhi::Pipeline pipe, const EnvironmentSkyComponent& sky, int face)
{
    PassUniforms::EnvSky c{};
    const glm::mat3 worldToSky = WorldToSkyRotation(sky);
    for (int i = 0; i < 3; ++i) c.worldToSky[i] = glm::vec4(worldToSky[i], 0.0f);
    c.hasSky = m_envSkySource ? 1 : 0;
    c.face = face;
    c.size = m_envRes;
    c.intensity = std::max(sky.intensity, 0.0f);
    c.lod = (m_envSkySourceSize > m_envRes && m_envRes > 0) ? std::log2(float(m_envSkySourceSize) / float(m_envRes)) : 0.0f;
    DrawFullscreen(pipe, { rhi::BindEntry::Tex(0, m_envSkySource) }, &c, sizeof(c));
}

void RenderSystem::RenderSkyToCapture(const EnvironmentSkyComponent& sky)
{
    for (int f = 0; f < 6; ++f) {
        rhi::RenderPassDesc pass;
        pass.name = "Sky";
        rhi::ColorTarget face;
        face.texture = m_envCaptureCube;
        face.load = rhi::LoadOp::DontCare;
        face.layer = f;
        pass.colors = { face };
        pass.reads = { m_envSkySource };
        rhi::D().BeginRenderPass(pass);
        DrawSkyFace(m_envSkyPipe, sky, f);
        rhi::D().EndRenderPass();
    }
}

// An image asset decoded to linear float RGB (.hdr as is, anything else as sRGB). False (and logged) if the asset is
// missing or can't be decoded; `what` names it in the message.
static bool DecodeImageAsset(const std::string& name, const std::string& what, int& w, int& h, std::vector<float>& out)
{
    out.clear();
    w = h = 0;
    auto blob = name.empty() ? std::nullopt : AssetManager::instance().loadAsset<BlobData>(name);
    if (!blob || !blob->bytes || blob->bytes->empty()) {
        Debug::Error("RenderSystem") << "Sky: " << what << " ('" << name
            << "') not found; is it listed in the scene's .ntfg?\n";
        if (blob) AssetManager::instance().unloadAsset<BlobData>(name);
        return false;
    }

    const stbi_uc* data = blob->bytes->data();
    const int len = (int)blob->bytes->size();
    int comp = 0;
    if (stbi_is_hdr_from_memory(data, len)) {
        float* px = stbi_loadf_from_memory(data, len, &w, &h, &comp, 3);
        if (px) { out.assign(px, px + (size_t)w * h * 3); stbi_image_free(px); }
    } else {
        stbi_uc* px = stbi_load_from_memory(data, len, &w, &h, &comp, 3);
        if (px) {
            out.resize((size_t)w * h * 3);
            for (size_t k = 0; k < out.size(); ++k) out[k] = SrgbToLinear(px[k]);
            stbi_image_free(px);
        }
    }
    AssetManager::instance().unloadAsset<BlobData>(name);

    if (out.empty()) {
        Debug::Error("RenderSystem") << "Sky: can't decode " << what << " ('" << name << "'): "
            << stbi_failure_reason() << "\n";
        return false;
    }
    return true;
}

// Empty RGBA16F cube map with a full mip chain, linear filtering: what both sky paths fill.
static rhi::Texture CreateSkyCube(int size)
{
    rhi::TextureDesc d;
    d.type = rhi::TextureType::Cube;
    d.format = rhi::Format::RGBA16F;
    d.width = d.height = size;
    d.depth = 6;
    d.mips = 1 + (int)std::floor(std::log2((float)size));
    d.sampler = rhi::SamplerDesc::LinearClamp();
    d.sampler.mipFilter = rhi::MipFilter::Linear;
    d.debugName = "SkySource";
    return rhi::D().CreateTexture(d);
}

// The sky's images -> m_envSkySource (RGBA16F cube map with mips): the six faces uploaded as they are, or the
// panorama converted on the GPU. Any failure (missing asset, undecodable, wrong sizes) leaves no source: the sky
// renders black and the error says which image.
bool RenderSystem::LoadSkyCubemap(const EnvironmentSkyComponent& sky, int maxFace)
{
    rhi::Release(m_envSkySource);
    m_envSkySourceSize = 0;

    if (!sky.equirect.empty())
        return LoadSkyEquirect(sky.equirect, maxFace);

    bool anyFace = false;
    for (const std::string& f : sky.faces) anyFace = anyFace || !f.empty();
    if (!anyFace) return false;   // no sky set: black, on purpose

    std::vector<float> faces[6];
    int size = 0;
    for (int i = 0; i < 6; ++i) {
        int w = 0, h = 0;
        if (!DecodeImageAsset(sky.faces[i], "cube map face " + std::to_string(i), w, h, faces[i]))
            return false;
        if (w != h || (i > 0 && w != size)) {
            Debug::Error("RenderSystem") << "Sky: cube map face " << i << " ('" << sky.faces[i] << "') is " << w << "x"
                << h << "; every face must be square and the same size\n";
            return false;
        }
        size = w;
    }

    // First image row = top of the face = the first row (t = 0) of a cube map face: uploaded as is, no flip.
    m_envSkySource = CreateSkyCube(size);
    for (int i = 0; i < 6; ++i)
        rhi::D().UploadTexture(m_envSkySource, 0, i, 0, 0, size, size, rhi::PixelFormat::RGB32F, faces[i].data());
    rhi::D().GenerateMips(m_envSkySource);
    m_envSkySourceSize = size;

    Debug::Info("RenderSystem") << "Sky cube map loaded: " << size << "x" << size << " ('" << sky.faces[0] << "'...)\n";
    return true;
}

// Equirectangular panorama -> cube map: uploaded as a 2D texture (first row = top = t 0, no flip), then every texel of
// every face looks its direction up in it (m_envEquirectPipe). Faces are width / 4 wide, which keeps about one
// panorama texel per cube texel at the horizon, capped at maxFace.
bool RenderSystem::LoadSkyEquirect(const std::string& name, int maxFace)
{
    int w = 0, h = 0;
    std::vector<float> pixels;
    if (!DecodeImageAsset(name, "panorama", w, h, pixels))
        return false;
    if (w < 8 || h < 4)
        return false;
    if (std::abs(w - 2 * h) > 2)
        Debug::Warning("RenderSystem") << "Sky: panorama '" << name << "' is " << w << "x" << h
            << ", not 2:1; it will look stretched\n";
    if (!m_envEquirectPipe || !m_quadVBO) return false;

    constexpr int maxTex = 8192;   // the minimum every backend's GPUs give (GL 4.3 guarantees 16384)
    if (w > maxTex || h > maxTex) {
        Debug::Error("RenderSystem") << "Sky: panorama '" << name << "' (" << w << "x" << h
            << ") exceeds this GPU's max texture size " << maxTex << "\n";
        return false;
    }

    // Mips for the bottom/top rows, which squeeze a whole row into a few cube texels near the poles.
    rhi::SamplerDesc panoSampler;
    panoSampler.mipFilter = rhi::MipFilter::Linear;
    panoSampler.wrapS = rhi::Wrap::Repeat;          // longitude wraps around
    panoSampler.wrapT = rhi::Wrap::ClampToEdge;
    const int panoLevels = 1 + (int)std::floor(std::log2((float)std::max(w, h)));
    rhi::Texture pano = rhi::CreateTexture2D(rhi::Format::RGBA16F, w, h, panoLevels, panoSampler,
        rhi::PixelFormat::RGB32F, pixels.data(), "SkyPanorama");
    rhi::D().GenerateMips(pano);
    std::vector<float>().swap(pixels);

    const int size = std::clamp(w / 4, 8, maxFace);
    m_envSkySource = CreateSkyCube(size);

    PassUniforms::EnvEquirect c{};
    c.size = size;
    // Panorama texels per cube texel along a row is ~w / (4 * size): read the mip that matches (0 unless capped).
    c.lod = std::max(0.0f, std::log2(float(w) / float(4 * size)));
    for (int f = 0; f < 6; ++f) {
        c.face = f;
        FullscreenPass("SkyPanorama", m_envSkySource, m_envEquirectPipe, { rhi::BindEntry::Tex(0, pano) }, c,
            rhi::LoadOp::DontCare, 0, f);
    }
    rhi::Release(pano);

    rhi::D().GenerateMips(m_envSkySource);
    m_envSkySourceSize = size;

    Debug::Info("RenderSystem") << "Sky panorama loaded: '" << name << "' " << w << "x" << h << " -> cube map "
        << size << "x" << size << "\n";
    return true;
}

void RenderSystem::UploadCaptureLights(const glm::vec3& pos)
{
    // Nearest to the probe by distance to the light's sphere (a light already reaching it is 0 away).
    static std::vector<std::pair<float, int>> order;   // render thread only
    order.clear();
    for (int i = 0; i < (int)m_cpuLights.size(); ++i) {
        const glm::vec4& pr = m_cpuLights[i].posRadius;
        order.emplace_back(std::max(0.0f, glm::length(glm::vec3(pr) - pos) - pr.w), i);
    }
    const size_t n = std::min(order.size(), (size_t)kCaptureLights);
    std::partial_sort(order.begin(), order.begin() + n, order.end());

    static std::vector<GPUPointLight> subset;
    subset.clear();
    for (size_t k = 0; k < n; ++k) subset.push_back(m_cpuLights[order[k].second]);
    m_captureLightCount = (int)n;

    m_captureLightSlice = rhi::D().AllocTransient(subset.data(), sizeof(GPUPointLight) * subset.size());
}

void RenderSystem::CaptureProbeScene(EntityManager::Query<MeshComponent, Transform>& meshQuery,
    const EnvironmentSkyComponent& sky, const glm::vec3& pos, float nearPlane, float farPlane,
    int firstFace, int faceCount)
{
    const auto& rs = RenderSettings::instance();
    const glm::mat4 projection = glm::perspectiveRH_ZO(glm::radians(90.0f), 1.0f, nearPlane, farPlane);
    UploadCaptureLights(pos);

    for (int f = firstFace; f < std::min(6, firstFace + faceCount); ++f) {
        const glm::mat4 view = glm::lookAt(pos, pos + kFaceDir[f], kFaceUp[f]);

        // Directional shadows fitted to this face's frustum (the frame's cascades follow the camera, they'd cover
        // little of what the probe sees). Passes of their own, before the capture's.
        if (rs.getDirShadowsEnabled())
            DirShadowPass(meshQuery, view, projection, nearPlane, farPlane, true);

        rhi::RenderPassDesc pass;
        pass.name = "ProbeCapture";
        rhi::ColorTarget face;
        face.texture = m_envCaptureCube;
        face.load = rhi::LoadOp::DontCare;   // the sky covers it
        face.layer = f;
        pass.colors = { face };
        pass.depth.texture = m_envCaptureDepth;
        pass.depth.load = rhi::LoadOp::Clear;
        pass.depth.store = rhi::StoreOp::DontCare;
        pass.reads = LightingReads(true);
        pass.reads.push_back(m_envSkySource);
        rhi::D().BeginRenderPass(pass);

        // Background: the sky wherever no geometry lands.
        DrawSkyFace(m_envSkyBackPipe, sky, f);

        // The static scene, lit like the frame (minus SSAO and point light shadows, plus the sky's environment).
        BindLightingInputs(true, pos);
        const ViewFrustum faceFrustum(projection * view);
        static std::vector<DrawItem> items;   // render thread only; capacity reused
        items.clear();
        for (auto [entity, meshC, transform] : meshQuery) {
            if (!meshC->enabled || !meshC->mesh || meshC->additive || !meshC->reflectionProbeVisible) continue;
            const glm::mat4 model = transform->getModelMatrix();
            if (!faceFrustum.MeshVisible(*meshC->mesh, model)) continue;
            items.push_back({ meshC, model });
        }
        DrawItemsBatched(items, view, projection, pos, m_passCapture, false);
        rhi::D().EndRenderPass();
    }
}

void RenderSystem::PrefilterCaptureInto(int layer)
{
    rhi::D().GenerateMips(m_envCaptureCube);

    PassUniforms::EnvPrefilter c{};
    c.sourceSize = (float)m_envRes;
    c.sampleCount = kPrefilterSamples;
    for (int mip = 0; mip < m_envMips; ++mip) {
        c.targetSize = std::max(1, m_envRes >> mip);
        c.roughness = m_envMips > 1 ? float(mip) / float(m_envMips - 1) : 0.0f;
        for (int f = 0; f < 6; ++f) {
            c.face = f;
            FullscreenPass("EnvPrefilter", m_envPrefiltered, m_envPrefilterPipe, { rhi::BindEntry::Tex(0, m_envCaptureCube) }, c,
                rhi::LoadOp::DontCare, mip, layer * 6 + f);
        }
    }
}

// Order-2 SH of the capture's radiance (read back from its 32x32 mip), convolved with the clamped cosine and divided by
// pi so the shader's sum is directly the outgoing radiance of a white Lambert surface: sh_k = A_l / pi * K_k * L_k,
// with L_k = sum(radiance * K_k * poly_k * solid angle) and the shader evaluating sum(sh_k * poly_k(N)).
namespace {
// SH of the n x n RGBA32F texels of the 6 faces (face after face) into out.sh.
void ComputeCaptureSH(const float* faces, int n, GPUEnvProbe& out)
{
    // Basis constants K_k and cosine-lobe factors A_l / pi, in the shader's coefficient order:
    // 1, y, z, x, xy, yz, 3z^2 - 1, xz, x^2 - y^2.
    static const double K[9] = { 0.282095, 0.488603, 0.488603, 0.488603, 1.092548, 1.092548, 0.315392, 1.092548, 0.546274 };
    static const double A[9] = { 1.0, 2.0 / 3.0, 2.0 / 3.0, 2.0 / 3.0, 0.25, 0.25, 0.25, 0.25, 0.25 };

    double acc[9][3] = {};
    double weightSum = 0.0;
    for (int f = 0; f < 6; ++f) {
        const float* pixels = faces + (size_t)f * n * n * 4;
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                const float u = (x + 0.5f) / n * 2.0f - 1.0f;
                const float v = (y + 0.5f) / n * 2.0f - 1.0f;
                const glm::vec3 d = glm::normalize(FaceDir(f, u, v));
                // Solid angle of the texel, up to a constant factor (normalised below).
                const double w = 1.0 / std::pow(1.0 + u * u + v * v, 1.5);

                const float* p = &pixels[((size_t)y * n + x) * 4];
                double rgb[3];
                for (int c = 0; c < 3; ++c)
                    rgb[c] = std::isfinite(p[c]) ? std::max(0.0, (double)p[c]) : 0.0;

                const double poly[9] = {
                    1.0, d.y, d.z, d.x, d.x * d.y, d.y * d.z, 3.0 * d.z * d.z - 1.0, d.x * d.z, d.x * d.x - d.y * d.y,
                };
                for (int k = 0; k < 9; ++k)
                    for (int c = 0; c < 3; ++c)
                        acc[k][c] += rgb[c] * poly[k] * w;
                weightSum += w;
            }
        }
    }

    const double norm = 4.0 * 3.14159265358979 / std::max(weightSum, 1e-9);
    for (int k = 0; k < 9; ++k) {
        const double sc = A[k] * K[k] * K[k] * norm;
        out.sh[k] = glm::vec4((float)(acc[k][0] * sc), (float)(acc[k][1] * sc), (float)(acc[k][2] * sc), 0.0f);
    }
}
}

void RenderSystem::ProjectCaptureSH(GPUEnvProbe& out)
{
    int level = 0, n = m_envRes;
    while (n > kSHSampleSize) { n >>= 1; ++level; }

    std::vector<float> pixels((size_t)6 * n * n * 4);
    for (int f = 0; f < 6; ++f)
        rhi::D().ReadTexture(m_envCaptureCube, level, f, 0, 0, n, n, rhi::PixelFormat::RGBA32F, pixels.data() + (size_t)f * n * n * 4);
    ComputeCaptureSH(pixels.data(), n, out);
}

void RenderSystem::QueueCaptureSH(int layer)
{
    int level = 0, n = m_envRes;
    while (n > kSHSampleSize) { n >>= 1; ++level; }

    if (m_envPendingSH.size() < (size_t)kMaxPendingSH) m_envPendingSH.resize(kMaxPendingSH);
    PendingSH* slot = nullptr;
    for (PendingSH& p : m_envPendingSH)
        if (!p.read) { slot = &p; break; }
    if (!slot) {
        // All in flight (only if many captures finish within a frame or two): finish the oldest now.
        slot = &m_envPendingSH[0];
        for (PendingSH& p : m_envPendingSH)
            if (p.seq < slot->seq) slot = &p;
        FinishCaptureSH(*slot, true);
    }

    // Only queues a GPU copy; FinishCaptureSH collects it once the GPU got there.
    slot->read = rhi::D().RequestReadTexture(m_envCaptureCube, level, 0, 6, rhi::PixelFormat::RGBA32F);
    slot->layer = layer;
    slot->n = n;
    slot->setHash = m_envProbeSetHash;
    slot->seq = ++m_envPendingSeq;
}

void RenderSystem::FinishCaptureSH(PendingSH& p, bool wait)
{
    if (!p.read) return;
    static std::vector<uint8_t> data;   // render thread only; capacity reused
    if (!rhi::D().FinishReadback(p.read, data, wait)) {
        if (!wait) return;   // not done yet: next frame
        rhi::D().CancelReadback(p.read);
        p.read = {};
        return;
    }
    p.read = {};

    // Only if the layer still holds the probe it was captured for.
    if (p.setHash != m_envProbeSetHash || p.layer <= 0 || p.layer >= (int)m_envProbeData.size()) return;
    const size_t bytes = (size_t)6 * p.n * p.n * 4 * sizeof(float);
    if (data.size() >= bytes) {
        ComputeCaptureSH(reinterpret_cast<const float*>(data.data()), p.n, m_envProbeData[p.layer]);
        m_envProbeHasSH[p.layer] = true;
    }
}

void RenderSystem::PollCaptureSH(bool waitAll)
{
    // Oldest first, so a layer captured twice ends with its newest SH.
    std::vector<PendingSH*> order;
    for (PendingSH& p : m_envPendingSH) if (p.read) order.push_back(&p);
    std::sort(order.begin(), order.end(), [](const PendingSH* a, const PendingSH* b) { return a->seq < b->seq; });
    for (PendingSH* p : order) {
        FinishCaptureSH(*p, waitAll);
        if (p->read) break;   // later ones can't be done before this one
    }
}

void RenderSystem::ReleasePendingSH()
{
    for (PendingSH& p : m_envPendingSH)
        if (p.read) rhi::D().CancelReadback(p.read);
    m_envPendingSH.clear();
}

bool RenderSystem::IsEnvironmentSettled() const
{
    if (needsReinit) return false;
    if (m_envCapLayer >= 0) return false;
    for (const PendingSH& p : m_envPendingSH)   // a pool of slots: what counts is whether any is in flight
        if (p.read) return false;
    const size_t probes = std::min(static_cast<size_t>(m_envProbeCount) + 1, m_envProbeDirty.size());
    for (size_t i = 1; i < probes; ++i)
        if (m_envProbeDirty[i] || !m_envProbeReady[i]) return false;
    return true;
}
