#pragma once
// What the modules in Passes/ (and RenderSystem itself) share to write a pass: building full-screen and compute
// pipelines, screen-sized targets, and a whole pass that is one full-screen triangle.
//
// A MODULE is a class that owns an effect: its pipelines, its textures and how it runs. All of them look alike:
//   Init()                     pipelines (RenderSystem::Init)
//   Release()                  every GPU object, null afterwards (RenderSystem::ReleaseGPUResources)
//   Execute(ctx, ...)          the effect for this frame, allocating its textures the first time and when the size changes
//   ReleaseTargets()           just the textures: called while the effect is off, so a disabled effect costs no memory
// RenderSystem keeps the order of the frame (RenderSystem::Update) and the passes that draw the scene's meshes.

#include "Render/RenderIncludes.hpp"
#include "FrameContext.hpp"
#include <string>
#include <vector>

namespace PassUtils
{
    // Null when it doesn't build (logged). The fragment shader gets vUV; its inputs are set 1, bindings 0.., and its
    // parameters `layout(set = 2, binding = 0, std140) uniform Pass`.
    rhi::Pipeline BuildFullscreen(const char* name, const std::string& frag, rhi::Format target,
        const rhi::RenderState& state = {}, rhi::Format depth = rhi::Format::Undefined);
    rhi::Pipeline BuildCompute(const char* name, const std::string& source);

    // One effect as either kind of shader: `body` has its inputs and `<type> Evaluate(ivec2 px)`, the value of one pixel of
    // the target. The compute one writes set 1, binding 7, an image of `format` (GLSL's name).
    std::string AsFragment(const std::string& body, const char* type);
    std::string AsCompute(const std::string& body, const char* format);

    // A 2D render target, clamped. With mips, trilinear. async: an async compute pass reads it.
    rhi::Texture MakeTarget(rhi::Format format, int w, int h, rhi::Filter filter, const char* name, int mips = 1, bool async = false);
    // Description of one that an async compute pass writes (async), or of a plain one.
    rhi::TextureDesc AsyncTarget(rhi::Format format, const glm::ivec2& size, rhi::Filter filter, bool async, const char* name);
    // `tex` at that size and format: created, or recreated when it isn't. True if it was.
    bool EnsureTarget(rhi::Texture& tex, rhi::Format format, int w, int h, rhi::Filter filter, const char* name, int mips = 1);
    // The same for any kind of texture.
    bool EnsureTexture(rhi::Texture& tex, const rhi::TextureDesc& desc);
    glm::ivec2 SizeOf(rhi::Texture tex);

    // The full-screen triangle, inside a pass.
    void DrawFullscreen(rhi::Buffer quad, rhi::Pipeline pipe, const std::vector<rhi::BindEntry>& inputs,
        const void* constants, size_t size);

    // A whole pass that is one full-screen triangle into one level/layer of `target`. The inputs are its declared reads.
    // load: DontCare when it writes every pixel, Load when it draws over what is there.
    template <typename T>
    void Fullscreen(rhi::Buffer quad, const char* name, rhi::Texture target, rhi::Pipeline pipe,
        const std::vector<rhi::BindEntry>& inputs, const T& constants, rhi::LoadOp load = rhi::LoadOp::DontCare,
        int mip = 0, int layer = 0)
    {
        rhi::RenderPassDesc pass;
        pass.name = name;
        rhi::ColorTarget color;
        color.texture = target;
        color.load = load;
        color.mip = mip;
        color.layer = layer;
        pass.colors = { color };
        for (const rhi::BindEntry& e : inputs) if (e.texture) pass.reads.push_back(e.texture);
        rhi::D().BeginRenderPass(pass);
        DrawFullscreen(quad, pipe, inputs, &constants, sizeof(T));
        rhi::D().EndRenderPass();
    }

    // The same on the compute queue, next to the passes that follow (rhi::ComputePassDesc::async), or as an ordinary pass.
    void ComputeAsync(const char* name, rhi::Texture target, rhi::Pipeline pipe, std::vector<rhi::BindEntry> inputs,
        const void* constants, size_t size);
    template <typename T>
    void FullscreenOrAsync(bool async, rhi::Buffer quad, const char* name, rhi::Texture target, rhi::Pipeline pipe,
        rhi::Pipeline computePipe, const std::vector<rhi::BindEntry>& inputs, const T& constants)
    {
        if (async) ComputeAsync(name, target, computePipe, inputs, &constants, sizeof(T));
        else       Fullscreen(quad, name, target, pipe, inputs, constants);
    }

    // Clears a colour target in a pass of its own.
    void Clear(const char* name, rhi::Texture target, const glm::vec4& color);
}
