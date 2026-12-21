#include "OcclusionCuller.hpp"
#include <algorithm>
#include <cstring>

void OcclusionCuller::Release()
{
    for (Pending& p : m_pending)
        if (p.read) { rhi::D().CancelReadback(p.read); p.read = {}; }
    m_valid = false;
}

void OcclusionCuller::BeginFrame(const FrameContext& ctx)
{
    if (!ctx.historyValid) { Release(); return; }   // a cut: what is on its way is of another place

    std::sort(m_pending.begin(), m_pending.end(), [](const Pending& a, const Pending& b) { return a.view.frame < b.view.frame; });
    static std::vector<uint8_t> data;   // render thread only; capacity reused
    for (Pending& p : m_pending) {
        if (!p.read) continue;
        if (!rhi::D().FinishReadback(p.read, data, false)) break;   // the ones after it neither
        p.read = {};
        const size_t count = static_cast<size_t>(p.view.cells.x) * p.view.cells.y;
        if (data.size() < count * sizeof(glm::vec2)) continue;
        m_cells.resize(count);
        std::memcpy(m_cells.data(), data.data(), count * sizeof(glm::vec2));
        m_view = p.view;
        m_valid = true;
    }
    // Too old, or of another size: better none.
    if (m_valid && (m_view.frame + 6 < ctx.frame || m_view.size != ctx.size)) m_valid = false;
    m_margin = glm::length(ctx.cameraPos - m_view.cameraPos) * 1.5f + 0.1f;
}

void OcclusionCuller::Submit(const FrameContext& ctx, rhi::Texture pyramid)
{
    const rhi::TextureDesc* d = pyramid ? rhi::D().GetTextureDesc(pyramid) : nullptr;
    if (!d) return;
    for (Pending& p : m_pending) {
        if (p.read) continue;
        p.view.view = ctx.view;
        p.view.projection = ctx.projection;
        p.view.cameraPos = ctx.cameraPos;
        p.view.size = ctx.size;
        p.view.cells = glm::ivec2(d->width >> kLevel, d->height >> kLevel);
        p.view.nearPlane = ctx.nearPlane;
        p.view.frame = ctx.frame;
        p.read = rhi::D().RequestReadTexture(pyramid, kLevel, 0, 1, rhi::PixelFormat::RG32F);
        return;
    }
    // All of them still on their way: this frame's isn't needed.
}

bool OcclusionCuller::Hidden(const glm::vec3& centre, float radius) const
{
    if (!m_valid) return false;
    const glm::vec3 c = glm::vec3(m_view.view * glm::vec4(centre, 1.0f));
    const float r = radius + m_margin;
    const float nearest = -c.z - r;
    if (nearest <= m_view.nearPlane) return false;

    // Screen rectangle of the cube around the sphere, which holds the sphere's.
    glm::vec2 lo(1e9f), hi(-1e9f);
    for (int i = 0; i < 8; ++i) {
        const glm::vec3 corner = c + r * glm::vec3(i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f, i & 4 ? 1.0f : -1.0f);
        const glm::vec4 p = m_view.projection * glm::vec4(corner, 1.0f);
        if (p.w <= 1e-4f) return false;
        const glm::vec2 s = (glm::vec2(p) / p.w * 0.5f + 0.5f) * glm::vec2(m_view.size);
        lo = glm::min(lo, s);
        hi = glm::max(hi, s);
    }
    if (lo.x < 0.0f || lo.y < 0.0f || hi.x >= float(m_view.size.x) || hi.y >= float(m_view.size.y)) return false;   // partly off that image

    const glm::ivec2 a = glm::ivec2(lo) / kCell, b = glm::min(glm::ivec2(hi) / kCell, m_view.cells - 1);
    for (int y = a.y; y <= b.y; ++y)
        for (int x = a.x; x <= b.x; ++x)
            if (m_cells[static_cast<size_t>(y) * m_view.cells.x + x].y >= nearest) return false;
    return true;
}
