#include "HiZPyramid.hpp"

namespace
{
    struct Constants { glm::vec4 zRow; glm::ivec2 size; glm::ivec2 pad; };

    // Several levels per dispatch: each group works out its 8x8 cells of the first one and reduces them in shared memory.
    const char* const kReduce = R"GLSL(
        layout(local_size_x = 8, local_size_y = 8) in;
        layout(set = 1, binding = 1, rg32f) writeonly uniform image2D uOut0;
        layout(set = 1, binding = 2, rg32f) writeonly uniform image2D uOut1;
        layout(set = 1, binding = 3, rg32f) writeonly uniform image2D uOut2;
    #ifdef FIRST
        layout(set = 1, binding = 4, rg32f) writeonly uniform image2D uOut3;
        layout(set = 1, binding = 0) uniform sampler2D uDepthTex;
    #else
        layout(set = 1, binding = 0, rg32f) readonly uniform image2D uPrevious;
    #endif
        layout(set = 2, binding = 0, std140) uniform Pass {
            vec4  uZRow;    // of the inverse projection: view z = (x * depth + y) / (z * depth + w)
            ivec2 uSize;    // of the depth
        };
        shared vec2 gCells[8][8];

        vec2 Source(ivec2 p)
        {
        #ifdef FIRST
            if (any(greaterThanEqual(p, uSize))) return vec2(1e6, 0.0);
            float d = texelFetch(uDepthTex, p, 0).r;
            if (d >= 1.0) return vec2(1e6);
            return vec2(-(uZRow.x * d + uZRow.y) / (uZRow.z * d + uZRow.w));
        #else
            return any(greaterThanEqual(p, imageSize(uPrevious))) ? vec2(1e6, 0.0) : imageLoad(uPrevious, p).rg;
        #endif
        }
        vec2 Join(vec2 a, vec2 b, vec2 c, vec2 d)
        {
            return vec2(min(min(a.x, b.x), min(c.x, d.x)), max(max(a.y, b.y), max(c.y, d.y)));
        }
        vec2 Reduce(ivec2 l, int gap)
        {
            return Join(gCells[l.y][l.x], gCells[l.y][l.x + gap], gCells[l.y + gap][l.x], gCells[l.y + gap][l.x + gap]);
        }

        void main()
        {
            ivec2 g = ivec2(gl_GlobalInvocationID.xy), l = ivec2(gl_LocalInvocationID.xy);
            bool  second = all(equal(l & 1, ivec2(0))), third = all(equal(l & 3, ivec2(0)));
            vec2  v = Join(Source(g * 2), Source(g * 2 + ivec2(1, 0)), Source(g * 2 + ivec2(0, 1)), Source(g * 2 + ivec2(1, 1)));
            imageStore(uOut0, g, vec4(v, 0.0, 0.0));
            gCells[l.y][l.x] = v;
            barrier();
            if (second) { v = Reduce(l, 1); imageStore(uOut1, g / 2, vec4(v, 0.0, 0.0)); }
            barrier();
            if (second) gCells[l.y][l.x] = v;
            barrier();
            if (third) { v = Reduce(l, 2); imageStore(uOut2, g / 4, vec4(v, 0.0, 0.0)); }
        #ifdef FIRST
            barrier();
            if (third) gCells[l.y][l.x] = v;
            barrier();
            if (all(equal(l, ivec2(0)))) imageStore(uOut3, g / 8, vec4(Reduce(l, 4), 0.0, 0.0));
        #endif
        }
    )GLSL";
}

const char* const HiZPyramid::TraceSource = R"GLSL(
        layout(set = 1, binding = HIZ_BINDING) uniform sampler2D uHiZTex;   // nearest, farthest distance of each cell

        // The ray goes from cell to cell. In one where it can't touch anything (it passes in front of the nearest thing, or
        // behind the farthest) it jumps to the far side and tries a cell twice as big; otherwise it looks into smaller ones,
        // down to HIZ_CELL pixels, where it hits if it goes behind the surface by less than `thickness`.
        bool HiZTrace(vec3 origin, vec3 dir, float maxDistance, float thickness, int maxIterations, vec2 size, out float tHit)
        {
            // Points of the ray project linearly in t before the divide: h(t) = O + D t, xy in pixels, z = w.
            vec4 cO = uProjection * vec4(origin, 1.0), cR = uProjection * vec4(dir, 0.0);
            vec3 O = vec3((cO.xy + cO.w) * 0.5 * size, cO.w), D = vec3((cR.xy + cR.w) * 0.5 * size, cR.w);
            float dO = -origin.z, dD = -dir.z;   // distance along the view axis

            // Until it goes behind the camera or off an edge of the screen.
            float tEnd = maxDistance;
            if (dD < 0.0) tEnd = min(tEnd, (0.01 - dO) / dD);
            vec2 eO = O.z * size - O.xy, eD = D.z * size - D.xy;
            if (D.x < 0.0) tEnd = min(tEnd, -O.x / D.x);
            if (D.y < 0.0) tEnd = min(tEnd, -O.y / D.y);
            if (eD.x < 0.0) tEnd = min(tEnd, -eO.x / eD.x);
            if (eD.y < 0.0) tEnd = min(tEnd, -eO.y / eD.y);

            vec2  way   = D.xy * O.z - O.xy * D.z;   // which way it crosses the screen: the same all along
            vec2  ahead = vec2(greaterThan(way, vec2(0.0)));
            vec2  nudge = (ahead * 2.0 - 1.0) * 0.01;
            bvec2 moves = greaterThan(abs(way), vec2(1e-6) * O.z * O.z);

            const int kFinest = (HIZ_CELL >> 1) - 1;   // the HIZ_CELL cells, as the level below the first one used
            int   level = kFinest;
            float t = 0.0;
            bool  own = true;                          // still in the cell it starts from: nothing to hit there
            tHit = 0.0;
            for (int i = 0; i < maxIterations && t < tEnd; ++i)
            {
                float cellSize = level == kFinest ? float(HIZ_CELL) : float(2 << level);
                vec3  h = O + D * t;
                vec2  cell = floor((h.xy / h.z + nudge) / cellSize);
                vec2  border = (cell + ahead) * cellSize;
                vec2  tb = (border * O.z - O.xy) / (D.xy - border * D.z);
                float tOut = min(min(moves.x ? tb.x : tEnd, moves.y ? tb.y : tEnd), tEnd);
                tOut = max(tOut, t + 1e-4);
                if (own) { own = false; t = tOut; continue; }

                float a = dO + dD * t, b = dO + dD * tOut;
                float lo = min(a, b), hi = max(a, b);
                float bias = 0.002 * lo;
                if (level == kFinest)
                {
                    float s = HiZFine(ivec2(cell));
                    if (hi > s + bias && lo < s + thickness)
                    {
                        tHit = lo < s ? clamp((s - dO) / dD, t, tOut) : t;
                        return true;
                    }
                    t = tOut;
                    ++level;
                }
                else
                {
                    vec2 range = texelFetch(uHiZTex, ivec2(cell), level).rg;
                    if (hi <= range.x + bias || lo >= range.y + thickness) { t = tOut; level = min(level + 1, 6); }
                    else --level;
                }
            }
            return false;
        }
)GLSL";

void HiZPyramid::Init()
{
    if (!rhi::D().Info().storageFormats) return;
    m_firstPipe = PassUtils::BuildCompute("hiZ", std::string("#version 450\n#define FIRST 1\n") + kReduce);
    m_secondPipe = PassUtils::BuildCompute("hiZCoarse", std::string("#version 450\n") + kReduce);
}

void HiZPyramid::Release()
{
    ReleaseTargets();
    rhi::Release(m_firstPipe);
    rhi::Release(m_secondPipe);
}

rhi::Texture HiZPyramid::Execute(const FrameContext& ctx)
{
    if (!Available() || !ctx.depth) { ReleaseTargets(); return {}; }

    // Level 0 rounded up to a whole number of the last one's cells, so every level halves the one before exactly.
    const int multiple = 1 << (kLevels - 1);
    const glm::ivec2 cells = ((ctx.size + 1) / 2 + multiple - 1) / multiple * multiple;
    rhi::TextureDesc d;
    d.format = rhi::Format::RG32F;
    d.width = cells.x;
    d.height = cells.y;
    d.mips = kLevels;
    d.storage = true;
    d.sampler = rhi::SamplerDesc::NearestClamp();
    d.sampler.mipFilter = rhi::MipFilter::Nearest;
    d.debugName = "HiZ";
    PassUtils::EnsureTexture(m_tex, d);

    Constants c{};
    const glm::mat4 inv = glm::inverse(ctx.projection);
    c.zRow = glm::vec4(inv[2][2], inv[3][2], inv[2][3], inv[3][3]);
    c.size = ctx.size;

    using E = rhi::BindEntry;
    rhi::Device& dev = rhi::D();
    rhi::ComputePassDesc pass;
    pass.name = "HiZ";
    pass.reads = { ctx.depth };
    pass.writes = { m_tex };
    dev.BeginComputePass(pass);
    dev.SetPipeline(m_firstPipe);
    dev.SetResources(rhi::kSetResources, { E::Tex(0, ctx.depth), E::Image(1, m_tex, 0), E::Image(2, m_tex, 1),
        E::Image(3, m_tex, 2), E::Image(4, m_tex, 3) });
    dev.SetConstants(rhi::ConstantSlot::Draw, c);
    dev.Dispatch(static_cast<uint32_t>(cells.x / 8), static_cast<uint32_t>(cells.y / 8), 1);
    dev.EndComputePass();

    pass.name = "HiZ coarse";
    pass.reads.clear();
    dev.BeginComputePass(pass);
    dev.SetPipeline(m_secondPipe);
    dev.SetResources(rhi::kSetResources, { E::Image(0, m_tex, 3), E::Image(1, m_tex, 4), E::Image(2, m_tex, 5), E::Image(3, m_tex, 6) });
    dev.SetConstants(rhi::ConstantSlot::Draw, c);
    dev.Dispatch(static_cast<uint32_t>((cells.x / 16 + 7) / 8), static_cast<uint32_t>((cells.y / 16 + 7) / 8), 1);
    dev.EndComputePass();
    return m_tex;
}
