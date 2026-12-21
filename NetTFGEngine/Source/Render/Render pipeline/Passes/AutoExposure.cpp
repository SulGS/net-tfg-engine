#include "AutoExposure.hpp"
#include <algorithm>

namespace
{
    struct Constants {
        glm::ivec2 size; int32_t reset; float deltaTime;
        float minEV, maxEV, speedBrighten, speedDarken;
    };

    const char* const kCommon = R"GLSL(
        #version 450
        layout(set = 2, binding = 0, std140) uniform Pass {
            ivec2 uSize;
            int   uReset;       // no exposure yet (or another shot): jump to the target
            float uDeltaTime;
            float uMinEV, uMaxEV, uSpeedBrighten, uSpeedDarken;
        };
        // 256 bins over log2 luminance -10..+14; bin 0 is black and doesn't count.
        const float kLogMin = -10.0, kLogRange = 24.0;
        layout(set = 1, binding = 1, std430) buffer Histogram { uint bins[256]; };
    )GLSL";

    const char* const kHistogram = R"GLSL(
        layout(local_size_x = 16, local_size_y = 16) in;
        layout(set = 1, binding = 0) uniform sampler2D uColorTex;

        void main()
        {
            ivec2 px = ivec2(gl_GlobalInvocationID.xy) * 2;   // a quarter of the pixels is plenty
            if (px.x >= uSize.x || px.y >= uSize.y) return;
            float lum = dot(texelFetch(uColorTex, px, 0).rgb, vec3(0.2126, 0.7152, 0.0722));
            uint bin = 0u;
            if (lum > 0.0009765625)   // false for NaN too
                bin = uint(clamp((log2(lum) - kLogMin) / kLogRange, 0.0, 1.0) * 254.0 + 1.0);
            atomicAdd(bins[bin], 1u);
        }
    )GLSL";

    const char* const kAdapt = R"GLSL(
        layout(local_size_x = 1) in;
        layout(set = 1, binding = 2, r32f) uniform image2D uExposure;

        void main()
        {
            float total = 0.0;
            for (int i = 1; i < 256; ++i) total += float(bins[i]);

            // Average of the middle: without the darkest 40% and the brightest 5%, a small lamp or a big shadow doesn't
            // drive the whole picture.
            float lo = total * 0.40, hi = total * 0.95;
            float seen = 0.0, sum = 0.0, weight = 0.0;
            for (int i = 1; i < 256; ++i) {
                float n = float(bins[i]);
                float w = max(0.0, min(seen + n, hi) - max(seen, lo));
                sum += w * (kLogMin + (float(i) - 0.5) / 254.0 * kLogRange);
                weight += w;
                seen += n;
            }
            for (int i = 0; i < 256; ++i) bins[i] = 0u;   // ready for the next frame

            float old    = imageLoad(uExposure, ivec2(0)).r;
            float oldEV  = old > 0.0 ? log2(old) : 0.0;
            float target = weight > 0.0 ? clamp(log2(0.18) - sum / weight, uMinEV, uMaxEV) : clamp(0.0, uMinEV, uMaxEV);
            float speed  = target > oldEV ? uSpeedBrighten : uSpeedDarken;
            float ev     = uReset != 0 ? target : mix(target, oldEV, exp(-uDeltaTime * speed));
            imageStore(uExposure, ivec2(0), vec4(exp2(ev), 0.0, 0.0, 0.0));
        }
    )GLSL";
}

void AutoExposure::Init()
{
    m_histogramPipe = PassUtils::BuildCompute("exposureHistogram", std::string(kCommon) + kHistogram);
    m_adaptPipe = PassUtils::BuildCompute("exposureAdapt", std::string(kCommon) + kAdapt);
}

void AutoExposure::ReleaseTargets()
{
    rhi::Release(m_histogram);
    rhi::Release(m_exposure);
    m_started = false;
}

void AutoExposure::Release()
{
    ReleaseTargets();
    rhi::Release(m_histogramPipe);
    rhi::Release(m_adaptPipe);
}

rhi::Texture AutoExposure::Execute(const FrameContext& ctx, const Settings& s)
{
    if (!m_histogramPipe || !m_adaptPipe) return {};
    rhi::Device& d = rhi::D();
    if (!m_histogram) {
        const std::vector<uint32_t> zero(256, 0u);
        m_histogram = d.CreateBuffer(256 * sizeof(uint32_t), rhi::BufferStorage, rhi::BufferMemory::Static, zero.data(), "ExposureHistogram");
        rhi::TextureDesc t;
        t.format = rhi::Format::R32F;
        t.storage = true;
        t.sampler = rhi::SamplerDesc::NearestClamp();
        t.debugName = "Exposure";
        m_exposure = d.CreateTexture(t);
        m_started = false;
    }

    Constants c{};
    c.size = PassUtils::SizeOf(ctx.color);
    c.reset = (m_started && ctx.historyValid) ? 0 : 1;
    c.deltaTime = ctx.deltaTime;
    c.minEV = std::min(s.minEV, s.maxEV);
    c.maxEV = std::max(s.minEV, s.maxEV);
    c.speedBrighten = s.speedBrighten;
    c.speedDarken = s.speedDarken;

    using E = rhi::BindEntry;
    rhi::ComputePassDesc histogram;
    histogram.name = "ExposureHistogram";
    histogram.reads = { ctx.color };
    histogram.bufferWrites = { m_histogram };
    d.BeginComputePass(histogram);
    d.SetPipeline(m_histogramPipe);
    d.SetResources(rhi::kSetResources, { E::Tex(0, ctx.color), E::Ssbo(1, m_histogram) });
    d.SetConstants(rhi::ConstantSlot::Draw, c);
    d.Dispatch((c.size.x + 31) / 32, (c.size.y + 31) / 32, 1);
    d.EndComputePass();

    rhi::ComputePassDesc adapt;
    adapt.name = "ExposureAdapt";
    adapt.writes = { m_exposure };
    adapt.bufferWrites = { m_histogram };
    d.BeginComputePass(adapt);
    d.SetPipeline(m_adaptPipe);
    d.SetResources(rhi::kSetResources, { E::Ssbo(1, m_histogram), E::Image(2, m_exposure) });
    d.SetConstants(rhi::ConstantSlot::Draw, c);
    d.Dispatch(1, 1, 1);
    d.EndComputePass();
    m_started = true;
    return m_exposure;
}
