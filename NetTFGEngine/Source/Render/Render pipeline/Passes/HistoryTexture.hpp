#pragma once
// Two textures of which one is this frame's and the other last frame's: the base of every temporal effect. Write
// Current(), read Previous() if CanReuse(), then call Advance() once the frame's result is in Current().

#include "PassUtils.hpp"

class HistoryTexture
{
public:
    // Both at that size; recreating them forgets the history.
    void Ensure(rhi::Format format, int w, int h, rhi::Filter filter, const char* name)
    {
        const bool a = PassUtils::EnsureTarget(m_tex[0], format, w, h, filter, name);
        const bool b = PassUtils::EnsureTarget(m_tex[1], format, w, h, filter, name);
        if (a || b) m_written = false;
    }
    void Ensure(const rhi::TextureDesc& desc)
    {
        const bool a = PassUtils::EnsureTexture(m_tex[0], desc);
        const bool b = PassUtils::EnsureTexture(m_tex[1], desc);
        if (a || b) m_written = false;
    }
    void Release()
    {
        rhi::Release(m_tex[0]);
        rhi::Release(m_tex[1]);
        m_written = false;
    }

    rhi::Texture Current() const  { return m_tex[m_index]; }
    rhi::Texture Previous() const { return m_tex[1 - m_index]; }

    // Previous() holds the frame right before this one and that one still applies.
    bool CanReuse(const FrameContext& ctx) const { return ctx.historyValid && m_written && m_lastFrame + 1 == ctx.frame; }

    // Current() is done: it becomes Previous(). Returns it, the frame's result.
    rhi::Texture Advance(const FrameContext& ctx)
    {
        const rhi::Texture done = Current();
        m_index = 1 - m_index;
        m_written = true;
        m_lastFrame = ctx.frame;
        return done;
    }

private:
    rhi::Texture m_tex[2];
    int          m_index = 0;
    bool         m_written = false;
    uint64_t     m_lastFrame = 0;
};
