// OpenGL 4.3 backend of the RHI. The explicit model maps onto GL by dropping most of what it says: a pass is a cached
// framebuffer plus clears, a pipeline is a program, a vertex array and the glEnable-style state (only the differences
// are sent), groups are texture units and indexed buffer bindings, and declared reads need nothing (the driver tracks them), except after image stores and SSBO writes.
//
// Programs come from the engine's Vulkan shaders: SPIR-V turned into GLSL 4.30 by SPIRV-Cross, which also takes the clip
// depth from [0, w] to OpenGL's [-w, w]. Sets become units and binding points by shaders::GLNumber.
//
// AllocTransient / SetConstants: a chain of buffers orphaned at the start of every frame and appended to with
// glBufferSubData, never rewriting a range a draw of the frame may read.

#include "GLDevice.hpp"
#include "GLProgramBinaryCache.hpp"
#include "RHI/Shaders/ShaderCompiler.hpp"
#include "Utils/Debug/Debug.hpp"

#include <GL/glew.h>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace rhi
{
namespace
{
    // ---- Debug output (driver-reported errors into the log) -------------------------------------------------------
    // Synchronous, so it fires inside the offending call on the render thread. Each message id is logged a few times
    // only: a per-frame error would otherwise flood the log.
    void APIENTRY GLDebugCallback(GLenum source, GLenum type, GLuint id, GLenum severity,
        GLsizei /*length*/, const GLchar* message, const void* /*user*/)
    {
        if (severity == GL_DEBUG_SEVERITY_NOTIFICATION) return;
        if (type != GL_DEBUG_TYPE_ERROR && type != GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR && severity == GL_DEBUG_SEVERITY_LOW) return;

        static std::mutex m;
        static std::unordered_map<GLuint, int> seen;
        {
            std::lock_guard<std::mutex> lock(m);
            int& n = seen[id];
            if (++n > 5) return;
        }

        const char* t = type == GL_DEBUG_TYPE_ERROR ? "ERROR"
            : type == GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR ? "UNDEFINED"
            : type == GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR ? "DEPRECATED"
            : type == GL_DEBUG_TYPE_PORTABILITY ? "PORTABILITY"
            : type == GL_DEBUG_TYPE_PERFORMANCE ? "PERFORMANCE" : "OTHER";
        const char* sev = severity == GL_DEBUG_SEVERITY_HIGH ? "high" : severity == GL_DEBUG_SEVERITY_MEDIUM ? "medium" : "low";
        // Errors carry the stack (synchronous output: the offending call is on it), so a report like Intel's "no VAO
        // bound" in the alpha test says which draw it was; the offsets resolve against the build's .pdb.
        const std::string stack = (type == GL_DEBUG_TYPE_ERROR || type == GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR)
            ? Debug::CallerStack(1, 10) : std::string();
        Debug::Warning("GL") << t << " (" << sev << ", id " << id << ", source 0x" << std::hex << source << std::dec
            << "): " << (message ? message : "") << (stack.empty() ? "" : " | stack: " + stack) << "\n";
    }

    // GLEW's GLEW_xxx flags come from glGetString(GL_EXTENSIONS), which a core profile doesn't answer: ask glGetStringi.
    bool HasGLExtension(const char* name)
    {
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i) {
            const char* ext = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
            if (ext && std::strcmp(ext, name) == 0) return true;
        }
        return false;
    }

    // ---- Format tables -----------------------------------------------------------------------------------------------
    struct GLFormat { GLenum internal; GLenum format; GLenum type; };

    GLFormat ToGL(Format f)
    {
        switch (f) {
        case Format::R8:       return { GL_R8, GL_RED, GL_UNSIGNED_BYTE };
        case Format::RG8:      return { GL_RG8, GL_RG, GL_UNSIGNED_BYTE };
        case Format::RGB8:     return { GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE };
        case Format::RGBA8:    return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
        case Format::SRGB8:    return { GL_SRGB8, GL_RGB, GL_UNSIGNED_BYTE };
        case Format::SRGB8_A8: return { GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE };
        case Format::R16F:     return { GL_R16F, GL_RED, GL_FLOAT };
        case Format::RG16F:    return { GL_RG16F, GL_RG, GL_FLOAT };
        case Format::RGBA16F:  return { GL_RGBA16F, GL_RGBA, GL_FLOAT };
        case Format::R32F:     return { GL_R32F, GL_RED, GL_FLOAT };
        case Format::RG32F:    return { GL_RG32F, GL_RG, GL_FLOAT };
        case Format::RGBA32F:  return { GL_RGBA32F, GL_RGBA, GL_FLOAT };
        case Format::R32UI:    return { GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT };
        case Format::D32F:     return { GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT };
        case Format::D24S8:    return { GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8 };
        case Format::D32FS8:   return { GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV };
        case Format::BC1:      return { GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_RGB, GL_UNSIGNED_BYTE };
        case Format::BC1_SRGB: return { GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, GL_RGB, GL_UNSIGNED_BYTE };
        case Format::BC3:      return { GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GL_RGBA, GL_UNSIGNED_BYTE };
        case Format::BC3_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, GL_RGBA, GL_UNSIGNED_BYTE };
        case Format::BC7:      return { GL_COMPRESSED_RGBA_BPTC_UNORM, GL_RGBA, GL_UNSIGNED_BYTE };
        case Format::BC7_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, GL_RGBA, GL_UNSIGNED_BYTE };
        default:               return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
        }
    }

    struct GLPixel { GLenum format; GLenum type; };
    GLPixel ToGL(PixelFormat p)
    {
        switch (p) {
        case PixelFormat::R8:       return { GL_RED, GL_UNSIGNED_BYTE };
        case PixelFormat::RG8:      return { GL_RG, GL_UNSIGNED_BYTE };
        case PixelFormat::RGB8:     return { GL_RGB, GL_UNSIGNED_BYTE };
        case PixelFormat::RGBA8:    return { GL_RGBA, GL_UNSIGNED_BYTE };
        case PixelFormat::R16F:     return { GL_RED, GL_HALF_FLOAT };
        case PixelFormat::RG16F:    return { GL_RG, GL_HALF_FLOAT };
        case PixelFormat::RGBA16F:  return { GL_RGBA, GL_HALF_FLOAT };
        case PixelFormat::R32F:     return { GL_RED, GL_FLOAT };
        case PixelFormat::RG32F:    return { GL_RG, GL_FLOAT };
        case PixelFormat::RGB32F:   return { GL_RGB, GL_FLOAT };
        case PixelFormat::RGBA32F:  return { GL_RGBA, GL_FLOAT };
        case PixelFormat::Depth32F: return { GL_DEPTH_COMPONENT, GL_FLOAT };
        case PixelFormat::R32UI:    return { GL_RED_INTEGER, GL_UNSIGNED_INT };
        default:                    return { GL_RGBA, GL_UNSIGNED_BYTE };
        }
    }

    GLenum TargetOf(TextureType t)
    {
        switch (t) {
        case TextureType::Tex2DArray: return GL_TEXTURE_2D_ARRAY;
        case TextureType::Cube:       return GL_TEXTURE_CUBE_MAP;
        case TextureType::CubeArray:  return GL_TEXTURE_CUBE_MAP_ARRAY;
        case TextureType::Tex3D:      return GL_TEXTURE_3D;
        case TextureType::Tex2DMS:    return GL_TEXTURE_2D_MULTISAMPLE;
        default:                      return GL_TEXTURE_2D;
        }
    }

    GLenum ToGL(Filter f, MipFilter m)
    {
        if (f == Filter::Nearest) {
            if (m == MipFilter::Nearest) return GL_NEAREST_MIPMAP_NEAREST;
            if (m == MipFilter::Linear)  return GL_NEAREST_MIPMAP_LINEAR;
            return GL_NEAREST;
        }
        if (m == MipFilter::Nearest) return GL_LINEAR_MIPMAP_NEAREST;
        if (m == MipFilter::Linear)  return GL_LINEAR_MIPMAP_LINEAR;
        return GL_LINEAR;
    }
    GLenum ToGL(Wrap w)
    {
        switch (w) {
        case Wrap::MirroredRepeat: return GL_MIRRORED_REPEAT;
        case Wrap::ClampToEdge:    return GL_CLAMP_TO_EDGE;
        case Wrap::ClampToBorder:  return GL_CLAMP_TO_BORDER;
        default:                   return GL_REPEAT;
        }
    }
    GLenum ToGL(CompareOp op)
    {
        switch (op) {
        case CompareOp::Never:        return GL_NEVER;
        case CompareOp::Less:         return GL_LESS;
        case CompareOp::Equal:        return GL_EQUAL;
        case CompareOp::LessEqual:    return GL_LEQUAL;
        case CompareOp::Greater:      return GL_GREATER;
        case CompareOp::NotEqual:     return GL_NOTEQUAL;
        case CompareOp::GreaterEqual: return GL_GEQUAL;
        default:                      return GL_ALWAYS;
        }
    }
    GLenum ToGL(BlendFactor f)
    {
        switch (f) {
        case BlendFactor::Zero:             return GL_ZERO;
        case BlendFactor::One:              return GL_ONE;
        case BlendFactor::SrcColor:         return GL_SRC_COLOR;
        case BlendFactor::OneMinusSrcColor: return GL_ONE_MINUS_SRC_COLOR;
        case BlendFactor::DstColor:         return GL_DST_COLOR;
        case BlendFactor::OneMinusDstColor: return GL_ONE_MINUS_DST_COLOR;
        case BlendFactor::SrcAlpha:         return GL_SRC_ALPHA;
        case BlendFactor::OneMinusSrcAlpha: return GL_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::DstAlpha:         return GL_DST_ALPHA;
        default:                            return GL_ONE_MINUS_DST_ALPHA;
        }
    }
    GLenum ToGL(BlendOp op)
    {
        switch (op) {
        case BlendOp::Subtract:        return GL_FUNC_SUBTRACT;
        case BlendOp::ReverseSubtract: return GL_FUNC_REVERSE_SUBTRACT;
        case BlendOp::Min:             return GL_MIN;
        case BlendOp::Max:             return GL_MAX;
        default:                       return GL_FUNC_ADD;
        }
    }
    GLenum ToGL(PrimitiveType p)
    {
        switch (p) {
        case PrimitiveType::TriangleStrip: return GL_TRIANGLE_STRIP;
        case PrimitiveType::Lines:         return GL_LINES;
        case PrimitiveType::LineStrip:     return GL_LINE_STRIP;
        case PrimitiveType::Points:        return GL_POINTS;
        default:                           return GL_TRIANGLES;
        }
    }
    GLenum ToGL(ShaderStage s)
    {
        switch (s) {
        case ShaderStage::Fragment: return GL_FRAGMENT_SHADER;
        case ShaderStage::Compute:  return GL_COMPUTE_SHADER;
        default:                    return GL_VERTEX_SHADER;
        }
    }
    const char* StageName(ShaderStage s)
    {
        switch (s) {
        case ShaderStage::Fragment: return "fragment";
        case ShaderStage::Compute:  return "compute";
        default:                    return "vertex";
        }
    }

    // Scratch texture unit for uploads and parameter changes, so they never disturb a unit a group is bound to.
    constexpr int kScratchUnit = 31;
    constexpr uint32_t kBackBufferId = 0xFFFFFFFFu;   // Device::BackBuffer(): the window's framebuffer, not a texture
    constexpr size_t kTransientChunk = 4u << 20;
    constexpr size_t kTransientAlign = 256;           // the largest UBO/SSBO offset alignment GL allows a driver to ask
}

class GLDevice final : public Device
{
public:
    explicit GLDevice(const DeviceCreateInfo& ci) : m_window(ci.window) {}

    bool Init(const DeviceCreateInfo& ci)
    {
        glewExperimental = GL_TRUE;
        if (glewInit() != GLEW_OK) {
            Debug::Error("RHI/GL") << "glewInit failed\n";
            return false;
        }
        GLint major = 0, minor = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        glGetIntegerv(GL_MINOR_VERSION, &minor);
        if (major < 4 || (major == 4 && minor < 3)) {
            Debug::Error("RHI/GL") << "OpenGL " << major << "." << minor << " context; 4.3 is needed\n";
            return false;
        }

        auto str = [](GLenum e) { const GLubyte* v = glGetString(e); return std::string(v ? reinterpret_cast<const char*>(v) : "?"); };
        m_info.backend = Backend::OpenGL;
        m_info.vendor = str(GL_VENDOR);
        m_info.renderer = str(GL_RENDERER);
        m_info.version = str(GL_VERSION);
        if (m_info.vendor.find("NVIDIA") != std::string::npos) m_info.vendorId = 0x10DE;
        else if (m_info.vendor.find("ATI") != std::string::npos || m_info.vendor.find("AMD") != std::string::npos) m_info.vendorId = 0x1002;
        else if (m_info.vendor.find("Intel") != std::string::npos) m_info.vendorId = 0x8086;
        glGetIntegerv(GL_MAX_SAMPLES, &m_info.maxSamples);
        GLfloat aniso = 1.0f;
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &aniso);
        glGetError();   // the query isn't core before 4.6
        m_info.maxAnisotropy = std::max(1.0f, aniso);
        m_info.compute = glDispatchCompute && glBindImageTexture && glMemoryBarrier;
        m_info.storageFormats = m_info.compute;
        // The extension SPIRV-Cross asks for when a vertex shader writes gl_Layer. (Not the older AMD_vertex_shader_layer.)
        m_info.layerFromVertexShader = HasGLExtension("GL_ARB_shader_viewport_layer_array");
        m_info.layerExtension = m_info.layerFromVertexShader ? "GL_ARB_shader_viewport_layer_array" : "";
        m_info.timestampQueries = true;
        m_ati = HasGLExtension("GL_ATI_meminfo");
        m_nvx = HasGLExtension("GL_NVX_gpu_memory_info");
        m_info.videoMemoryBytes = QueryVideoMemory();

        GLint flags = 0;
        glGetIntegerv(GL_CONTEXT_FLAGS, &flags);
        Debug::Info("RHI/GL") << "GL vendor: " << m_info.vendor << " | renderer: " << m_info.renderer
            << " | version: " << m_info.version << " | GLSL: " << str(GL_SHADING_LANGUAGE_VERSION)
            << ((flags & GL_CONTEXT_FLAG_DEBUG_BIT) ? " | debug context" : "") << "\n";

        if (glDebugMessageCallback) {
            glEnable(GL_DEBUG_OUTPUT);
            glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
            glDebugMessageCallback(GLDebugCallback, nullptr);
        }

        SetVSync(ci.vsync);

        m_debug = ci.debug && glPushDebugGroup && glPopDebugGroup;

        // GL's side of a default RenderState (ApplyState only sends differences from m_state).
        m_state = RenderState{};
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDepthFunc(GL_LESS);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);
        glDisable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);

        m_backDesc.format = Format::RGBA8;
        m_backDesc.debugName = "BackBuffer";
        if (m_window) {
            int w = 0, h = 0;
            glfwGetFramebufferSize(m_window, &w, &h);
            OnWindowResized(w, h);
        }
        return true;
    }

    // GL has no portable memory query: NVX (NVIDIA), GLX_MESA_query_renderer (Mesa), ATI_meminfo's free memory at
    // startup (AMD proprietary), in that order. Windows goes through DXGI instead (GPUInfo), which also covers the
    // Radeon 520, whose driver exposes neither extension.
    long long QueryVideoMemory()
    {
        long long bytes = 0;
        if (m_nvx) {
            GLint kb = 0;
            glGetIntegerv(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &kb);
            bytes = static_cast<long long>(kb) * 1024;
        }
#ifndef _WIN32
        if (bytes <= 0) {
            // GLX_MESA_query_renderer: Mesa's video memory in MB (an integrated GPU reports what it may take from RAM).
            using QueryFn = int (*)(int attribute, unsigned int* value);
            constexpr int GLX_RENDERER_VIDEO_MEMORY_MESA = 0x8187;
            if (auto query = reinterpret_cast<QueryFn>(glfwGetProcAddress("glXQueryCurrentRendererIntegerMESA"))) {
                unsigned int mb = 0;
                if (query(GLX_RENDERER_VIDEO_MEMORY_MESA, &mb) && mb > 0) bytes = static_cast<long long>(mb) << 20;
            }
        }
#endif
        if (bytes <= 0 && m_ati) {
            GLint tex[4] = {};
            glGetIntegerv(GL_TEXTURE_FREE_MEMORY_ATI, tex);
            if (tex[0] > 0) bytes = static_cast<long long>(tex[0]) * 1024;   // free at startup: close to the total
        }
        return bytes;
    }

    const DeviceInfo& Info() const override { return m_info; }

    // ---- Frame -------------------------------------------------------------------------------------------------------
    void BeginFrame() override
    {
        // Last frame's draws may still be reading the chunks: new storage under the same names.
        for (size_t i = 0; i < m_chunks.size() && i <= m_chunk; ++i) {
            glBindBuffer(GL_COPY_WRITE_BUFFER, m_chunks[i].id);
            glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(m_chunks[i].size), nullptr, GL_STREAM_DRAW);
        }
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        m_chunk = 0;
        m_chunkOffset = 0;
    }
    void Present() override { CheckNoPass("Present"); if (m_window) glfwSwapBuffers(m_window); }
    void EndFrame() override { CheckNoPass("EndFrame"); }
    void SetVSync(bool enabled) override { glfwSwapInterval(enabled ? 1 : 0); }
    void OnWindowResized(int width, int height) override
    {
        m_backDesc.width = std::max(1, width);
        m_backDesc.height = std::max(1, height);
    }
    void Finish() override { glFinish(); }
    Texture BackBuffer() const override { return Texture(kBackBufferId); }

    // ---- Textures ----------------------------------------------------------------------------------------------------
    struct TexInfo { TextureDesc desc; GLenum target = GL_TEXTURE_2D; bool anisoSet = false; };

    Texture CreateTexture(const TextureDesc& desc) override
    {
        GLuint id = 0;
        glGenTextures(1, &id);
        TexInfo& ti = m_textures[id];
        Specify(id, ti, desc, /*existing*/ 0);
        return Texture(id);
    }

    void ReallocateTexture(Texture tex, const TextureDesc& desc) override
    {
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end()) return;
        DropFramebuffersOf(tex.id);
        const int oldMips = it->second.desc.mips;
        Specify(tex.id, it->second, desc, oldMips);
    }

    // Allocates every level of `desc` (mutable storage, so ReallocateTexture can re-specify the same name), then the
    // sampling state. existingMips: levels the texture had, freed beyond the new chain (zero-sized images).
    void Specify(GLuint id, TexInfo& ti, const TextureDesc& desc, int existingMips)
    {
        ti.desc = desc;
        ti.desc.mips = std::max(1, desc.mips);
        ti.target = TargetOf(desc.type);
        const GLFormat f = ToGL(desc.format);

        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(ti.target, id);

        if (desc.type == TextureType::Tex2DMS) {
            glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, std::max(1, desc.samples), f.internal,
                desc.width, desc.height, GL_TRUE);
        } else {
            const bool compressed = IsCompressedFormat(desc.format);
            for (int m = 0; m < ti.desc.mips; ++m) {
                const int w = std::max(1, desc.width >> m), h = std::max(1, desc.height >> m);
                const int d = desc.type == TextureType::Tex3D ? std::max(1, desc.depth >> m) : desc.depth;
                switch (desc.type) {
                case TextureType::Cube:
                    for (int face = 0; face < 6; ++face) {
                        if (compressed && !desc.compressOnUpload)
                            glCompressedTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, m, f.internal, w, h, 0,
                                static_cast<GLsizei>(FormatImageSize(desc.format, w, h)), nullptr);
                        else
                            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, m, f.internal, w, h, 0, f.format, f.type, nullptr);
                    }
                    break;
                case TextureType::Tex2DArray:
                case TextureType::CubeArray:
                case TextureType::Tex3D:
                    if (compressed && !desc.compressOnUpload)
                        glCompressedTexImage3D(ti.target, m, f.internal, w, h, d, 0,
                            static_cast<GLsizei>(FormatImageSize(desc.format, w, h) * d), nullptr);
                    else
                        glTexImage3D(ti.target, m, f.internal, w, h, d, 0, f.format, f.type, nullptr);
                    break;
                default:
                    if (compressed && !desc.compressOnUpload)
                        glCompressedTexImage2D(GL_TEXTURE_2D, m, f.internal, w, h, 0,
                            static_cast<GLsizei>(FormatImageSize(desc.format, w, h)), nullptr);
                    else
                        glTexImage2D(GL_TEXTURE_2D, m, f.internal, w, h, 0, f.format, f.type, nullptr);
                    break;
                }
            }
            // A smaller chain than before: the old extra levels would stay allocated. Zero-sized images release them.
            if (desc.type == TextureType::Tex2D)
                for (int m = ti.desc.mips; m < existingMips; ++m)
                    glTexImage2D(GL_TEXTURE_2D, m, GL_RGBA8, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(ti.target, GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(ti.target, GL_TEXTURE_MAX_LEVEL, ti.desc.mips - 1);
            ApplySampler(ti, desc.sampler, /*force*/ true);
        }
        glBindTexture(ti.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
    }

    // Texture parameters for `s` on the texture bound to the scratch unit.
    void ApplySampler(TexInfo& ti, const SamplerDesc& s, bool force)
    {
        const GLenum t = ti.target;
        if (t == GL_TEXTURE_2D_MULTISAMPLE) return;
        const SamplerDesc& old = ti.desc.sampler;
        if (force || s.minFilter != old.minFilter || s.mipFilter != old.mipFilter)
            glTexParameteri(t, GL_TEXTURE_MIN_FILTER, ToGL(s.minFilter, s.mipFilter));
        if (force || s.magFilter != old.magFilter)
            glTexParameteri(t, GL_TEXTURE_MAG_FILTER, s.magFilter == Filter::Nearest ? GL_NEAREST : GL_LINEAR);
        if (force || s.wrapS != old.wrapS) glTexParameteri(t, GL_TEXTURE_WRAP_S, ToGL(s.wrapS));
        if (force || s.wrapT != old.wrapT) glTexParameteri(t, GL_TEXTURE_WRAP_T, ToGL(s.wrapT));
        if ((force || s.wrapR != old.wrapR) && (t == GL_TEXTURE_CUBE_MAP || t == GL_TEXTURE_CUBE_MAP_ARRAY || t == GL_TEXTURE_3D))
            glTexParameteri(t, GL_TEXTURE_WRAP_R, ToGL(s.wrapR));
        if (s.maxAnisotropy > 1.0f || ti.anisoSet) {
            glTexParameterf(t, GL_TEXTURE_MAX_ANISOTROPY, std::max(1.0f, s.maxAnisotropy));
            ti.anisoSet = true;
        }
        if (force || s.lodBias != old.lodBias) glTexParameterf(t, GL_TEXTURE_LOD_BIAS, s.lodBias);
        if (force || s.compare != old.compare || s.compareOp != old.compareOp) {
            glTexParameteri(t, GL_TEXTURE_COMPARE_MODE, s.compare ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
            glTexParameteri(t, GL_TEXTURE_COMPARE_FUNC, ToGL(s.compareOp));
        }
        if (force || s.borderColor != old.borderColor)
            glTexParameterfv(t, GL_TEXTURE_BORDER_COLOR, &s.borderColor.x);
        ti.desc.sampler = s;
    }

    void DestroyTexture(Texture tex) override
    {
        if (!tex || tex.id == kBackBufferId) return;
        DropFramebuffersOf(tex.id);
        GLuint id = tex.id;
        glDeleteTextures(1, &id);
        m_textures.erase(tex.id);
    }

    const TextureDesc* GetTextureDesc(Texture tex) const override
    {
        if (tex.id == kBackBufferId) return &m_backDesc;
        auto it = m_textures.find(tex.id);
        return it == m_textures.end() ? nullptr : &it->second.desc;
    }

    void UploadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height,
                       PixelFormat format, const void* data) override
    {
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end()) return;
        const TexInfo& ti = it->second;
        const GLPixel p = ToGL(format);
        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(ti.target, tex.id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        switch (ti.desc.type) {
        case TextureType::Cube:
            glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, mip, x, y, width, height, p.format, p.type, data);
            break;
        case TextureType::Tex2DArray:
        case TextureType::CubeArray:
        case TextureType::Tex3D:
            glTexSubImage3D(ti.target, mip, x, y, layer, width, height, 1, p.format, p.type, data);
            break;
        default:
            if (ti.desc.compressOnUpload && IsCompressedFormat(ti.desc.format)) {
                // Uncompressed data into a compressed level: re-specified whole, so the driver compresses it (sub-image
                // updates of compressed formats aren't portable).
                glTexImage2D(GL_TEXTURE_2D, mip, ToGL(ti.desc.format).internal, width, height, 0, p.format, p.type, data);
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, mip, x, y, width, height, p.format, p.type, data);
            }
            break;
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glBindTexture(ti.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
    }

    void UploadCompressedTexture(Texture tex, int mip, int layer, int width, int height,
                                 const void* data, size_t bytes) override
    {
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end()) return;
        const TexInfo& ti = it->second;
        const GLFormat f = ToGL(ti.desc.format);
        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(ti.target, tex.id);
        switch (ti.desc.type) {
        case TextureType::Cube:
            glCompressedTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, mip, 0, 0, width, height, f.internal,
                static_cast<GLsizei>(bytes), data);
            break;
        case TextureType::Tex2DArray:
        case TextureType::CubeArray:
            glCompressedTexSubImage3D(ti.target, mip, 0, 0, layer, width, height, 1, f.internal,
                static_cast<GLsizei>(bytes), data);
            break;
        default:
            glCompressedTexSubImage2D(GL_TEXTURE_2D, mip, 0, 0, width, height, f.internal, static_cast<GLsizei>(bytes), data);
            break;
        }
        glBindTexture(ti.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
    }

    void GenerateMips(Texture tex) override
    {
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end()) return;
        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(it->second.target, tex.id);
        glGenerateMipmap(it->second.target);
        glBindTexture(it->second.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
    }

    void CopyTexture(Texture src, int srcMip, int srcLayer, int srcX, int srcY,
                     Texture dst, int dstMip, int dstLayer, int dstX, int dstY, int width, int height) override
    {
        auto s = m_textures.find(src.id), d = m_textures.find(dst.id);
        if (s == m_textures.end() || d == m_textures.end()) return;
        glCopyImageSubData(src.id, s->second.target, srcMip, srcX, srcY, srcLayer,
                           dst.id, d->second.target, dstMip, dstX, dstY, dstLayer, width, height, 1);
    }

    // Whole level (every layer for arrays) into `out`, as glGetTexImage gives it.
    bool GetLevel(const TexInfo& ti, GLuint id, int mip, int face, PixelFormat format, std::vector<uint8_t>& out)
    {
        const int w = std::max(1, ti.desc.width >> mip), h = std::max(1, ti.desc.height >> mip);
        const bool layered = ti.desc.type == TextureType::Tex2DArray || ti.desc.type == TextureType::CubeArray
                          || ti.desc.type == TextureType::Tex3D;
        const int layers = layered ? (ti.desc.type == TextureType::Tex3D ? std::max(1, ti.desc.depth >> mip) : ti.desc.depth) : 1;
        out.resize(static_cast<size_t>(w) * h * layers * PixelSize(format));
        const GLPixel p = ToGL(format);
        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(ti.target, id);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        const GLenum target = ti.desc.type == TextureType::Cube ? GLenum(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face) : ti.target;
        glGetTexImage(target, mip, p.format, p.type, out.data());
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glBindTexture(ti.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
        return true;
    }

    bool ReadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height,
                     PixelFormat format, void* out) override
    {
        if (tex.id == kBackBufferId) {
            const GLPixel bp = ToGL(format);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glReadBuffer(GL_BACK);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(x, y, width, height, bp.format, bp.type, out);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            return true;
        }
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end() || it->second.desc.type == TextureType::Tex2DMS) return false;
        const TexInfo& ti = it->second;
        const TextureType type = ti.desc.type;
        const GLPixel p = ToGL(format);
        if (type == TextureType::Tex2DArray || type == TextureType::CubeArray || type == TextureType::Tex3D) {
            // One layer through a read framebuffer: glGetTexImage would read every layer of the level (the 16-light
            // point shadow array is 1.5 GB at 2048).
            if (!m_readFbo) glGenFramebuffers(1, &m_readFbo);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, m_readFbo);
            const bool depth = IsDepthFormat(ti.desc.format);
            glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, tex.id, mip, layer);
            glReadBuffer(depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(x, y, width, height, p.format, p.type, out);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, 0, 0, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            return true;
        }
        const bool cube = type == TextureType::Cube;
        std::vector<uint8_t> level;
        GetLevel(ti, tex.id, mip, cube ? layer : 0, format, level);
        const int w = std::max(1, ti.desc.width >> mip);
        const size_t px = PixelSize(format);
        for (int row = 0; row < height; ++row)
            std::memcpy(static_cast<uint8_t*>(out) + static_cast<size_t>(row) * width * px,
                level.data() + (static_cast<size_t>(y + row) * w + x) * px, static_cast<size_t>(width) * px);
        return true;
    }

    struct PendingRead {
        GLuint pbo = 0; GLsync fence = nullptr; size_t bytes = 0;
        size_t cropOffset = 0, cropBytes = 0;   // the requested layers inside what was read
    };
    std::unordered_map<uint32_t, PendingRead> m_reads;
    uint32_t m_nextRead = 1;

    Readback RequestReadTexture(Texture tex, int mip, int firstLayer, int layerCount, PixelFormat format) override
    {
        auto it = m_textures.find(tex.id);
        if (it == m_textures.end()) return {};
        const TexInfo& ti = it->second;
        const int w = std::max(1, ti.desc.width >> mip), h = std::max(1, ti.desc.height >> mip);
        const size_t layerBytes = static_cast<size_t>(w) * h * PixelSize(format);
        const bool cube = ti.desc.type == TextureType::Cube;
        const bool layered = ti.desc.type == TextureType::Tex2DArray || ti.desc.type == TextureType::CubeArray;

        PendingRead pr;
        glGenBuffers(1, &pr.pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pr.pbo);
        const GLPixel p = ToGL(format);
        glActiveTexture(GL_TEXTURE0 + kScratchUnit);
        glBindTexture(ti.target, tex.id);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        if (cube) {
            // With a pack buffer bound, glGetTexImage only queues a GPU copy (the pointer is an offset into the buffer).
            pr.bytes = layerBytes * layerCount;
            glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(pr.bytes), nullptr, GL_STREAM_READ);
            for (int f = 0; f < layerCount; ++f)
                glGetTexImage(GL_TEXTURE_CUBE_MAP_POSITIVE_X + firstLayer + f, mip, p.format, p.type,
                    reinterpret_cast<void*>(layerBytes * f));
            pr.cropOffset = 0;
            pr.cropBytes = pr.bytes;
        } else {
            const int layers = layered ? ti.desc.depth : 1;
            pr.bytes = layerBytes * layers;
            glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(pr.bytes), nullptr, GL_STREAM_READ);
            glGetTexImage(ti.target, mip, p.format, p.type, nullptr);
            pr.cropOffset = layered ? layerBytes * firstLayer : 0;
            pr.cropBytes = layerBytes * (layered ? layerCount : 1);
        }
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glBindTexture(ti.target, 0);
        glActiveTexture(GL_TEXTURE0 + m_activeUnit);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        pr.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

        const uint32_t id = m_nextRead++;
        m_reads[id] = pr;
        return Readback(id);
    }

    bool FinishReadback(Readback rb, std::vector<uint8_t>& out, bool wait) override
    {
        auto it = m_reads.find(rb.id);
        if (it == m_reads.end()) return false;
        PendingRead& p = it->second;
        const GLenum r = glClientWaitSync(p.fence, wait ? GL_SYNC_FLUSH_COMMANDS_BIT : 0,
            wait ? GLuint64(1000000000) : GLuint64(0));
        if (r == GL_TIMEOUT_EXPIRED) return false;
        out.clear();
        glBindBuffer(GL_PIXEL_PACK_BUFFER, p.pbo);
        if (const void* data = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(p.bytes), GL_MAP_READ_BIT)) {
            const uint8_t* b = static_cast<const uint8_t*>(data) + p.cropOffset;
            out.assign(b, b + p.cropBytes);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        CancelReadback(rb);
        return true;
    }

    void CancelReadback(Readback rb) override
    {
        auto it = m_reads.find(rb.id);
        if (it == m_reads.end()) return;
        if (it->second.fence) glDeleteSync(it->second.fence);
        if (it->second.pbo) glDeleteBuffers(1, &it->second.pbo);
        m_reads.erase(it);
    }

    Sampler CreateSampler(const SamplerDesc& s) override
    {
        GLuint id = 0;
        glGenSamplers(1, &id);
        glSamplerParameteri(id, GL_TEXTURE_MIN_FILTER, ToGL(s.minFilter, s.mipFilter));
        glSamplerParameteri(id, GL_TEXTURE_MAG_FILTER, s.magFilter == Filter::Nearest ? GL_NEAREST : GL_LINEAR);
        glSamplerParameteri(id, GL_TEXTURE_WRAP_S, ToGL(s.wrapS));
        glSamplerParameteri(id, GL_TEXTURE_WRAP_T, ToGL(s.wrapT));
        glSamplerParameteri(id, GL_TEXTURE_WRAP_R, ToGL(s.wrapR));
        if (s.wrapS == Wrap::ClampToBorder || s.wrapT == Wrap::ClampToBorder || s.wrapR == Wrap::ClampToBorder)
            glSamplerParameterfv(id, GL_TEXTURE_BORDER_COLOR, &s.borderColor.x);
        if (s.compare) {
            glSamplerParameteri(id, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glSamplerParameteri(id, GL_TEXTURE_COMPARE_FUNC, ToGL(s.compareOp));
        }
        if (s.maxAnisotropy > 1.0f) glSamplerParameterf(id, GL_TEXTURE_MAX_ANISOTROPY, s.maxAnisotropy);
        if (s.lodBias != 0.0f) glSamplerParameterf(id, GL_TEXTURE_LOD_BIAS, s.lodBias);
        return Sampler(id);
    }
    void DestroySampler(Sampler s) override { GLuint id = s.id; if (id) glDeleteSamplers(1, &id); }

    // ---- Buffers -----------------------------------------------------------------------------------------------------
    std::unordered_map<uint32_t, size_t> m_buffers;   // size

    // Buffers are created and filled through GL_COPY_WRITE_BUFFER: binding them to their real target here would change
    // the bound VAO's index buffer (GL_ELEMENT_ARRAY_BUFFER is VAO state).
    Buffer CreateBuffer(size_t size, uint32_t /*usage*/, BufferMemory memory, const void* data, const char*) override
    {
        GLuint id = 0;
        glGenBuffers(1, &id);
        m_buffers[id] = size;
        glBindBuffer(GL_COPY_WRITE_BUFFER, id);
        glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(size), data,
            memory == BufferMemory::GpuOnly ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        return Buffer(id);
    }
    void UpdateBuffer(Buffer buf, size_t offset, size_t size, const void* data) override
    {
        if (!buf || size == 0) return;
        glBindBuffer(GL_COPY_WRITE_BUFFER, buf.id);
        glBufferSubData(GL_COPY_WRITE_BUFFER, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size), data);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    }
    void DestroyBuffer(Buffer buf) override
    {
        if (!buf) return;
        GLuint id = buf.id;
        glDeleteBuffers(1, &id);
        m_buffers.erase(buf.id);
    }

    struct Chunk { GLuint id; size_t size; };
    std::vector<Chunk> m_chunks;
    size_t m_chunk = 0, m_chunkOffset = 0;

    BufferSlice AllocTransient(const void* data, size_t size) override
    {
        // Never empty: a storage buffer with no elements still needs something bound.
        const size_t bytes = std::max<size_t>((size + 15) & ~size_t(15), 16);
        while (m_chunk < m_chunks.size() && m_chunkOffset + bytes > m_chunks[m_chunk].size) { ++m_chunk; m_chunkOffset = 0; }
        if (m_chunk >= m_chunks.size()) {
            Chunk c{ 0, std::max(kTransientChunk, bytes) };
            glGenBuffers(1, &c.id);
            glBindBuffer(GL_COPY_WRITE_BUFFER, c.id);
            glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(c.size), nullptr, GL_STREAM_DRAW);
            m_buffers[c.id] = c.size;
            m_chunks.push_back(c);
            m_chunk = m_chunks.size() - 1;
            m_chunkOffset = 0;
        }
        glBindBuffer(GL_COPY_WRITE_BUFFER, m_chunks[m_chunk].id);
        if (data && size > 0)
            glBufferSubData(GL_COPY_WRITE_BUFFER, static_cast<GLintptr>(m_chunkOffset), static_cast<GLsizeiptr>(size), data);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        const BufferSlice s(Buffer(m_chunks[m_chunk].id), m_chunkOffset, bytes);
        m_chunkOffset = (m_chunkOffset + bytes + kTransientAlign - 1) & ~(kTransientAlign - 1);
        return s;
    }

    // ---- Programs ----------------------------------------------------------------------------------------------------
    struct ProgInfo {
        shaders::CompiledProgram info;
        std::vector<BindingSlot> resources;   // set 1
    };
    std::unordered_map<uint32_t, ProgInfo> m_programs;

    Program CreateProgram(const std::vector<ShaderSource>& vulkanStages, const ProgramLayout& layout, const char* debugName,
                          std::string* errorLog) override
    {
        static const std::vector<BindingSlot> kNone;
        auto slotsOf = [this](BindGroupLayout l) -> const std::vector<BindingSlot>* {
            auto it = m_layouts.find(l.id);
            return it == m_layouts.end() ? nullptr : &it->second;
        };
        const char* name = debugName ? debugName : "?";
        auto fail = [&](const std::string& log) {
            Debug::Error("RHI/GL") << "Program " << name << " failed to build:\n" << log << "\n";
            if (errorLog) *errorLog = log;
            return Program{};
        };
        shaders::SetLayouts sets{ slotsOf(layout.frame), slotsOf(layout.resources) };
        ProgInfo pi;
        if (!shaders::Compile(vulkanStages, sets, pi.info)) return fail(pi.info.log);
        if (sets.resources) pi.resources = *sets.resources;
        else for (const shaders::Binding& b : pi.info.bindings) if (b.set == kSetResources) pi.resources.push_back(b.slot);

        // The binary first: with it there is no need to generate the GLSL. It depends on the sources and the numbering.
        uint64_t cacheKey = pi.info.key;
        for (const std::vector<BindingSlot>* l : { sets.frame ? sets.frame : &kNone, static_cast<const std::vector<BindingSlot>*>(&pi.resources) })
            for (const BindingSlot& b : *l) cacheKey = (cacheKey ^ (static_cast<uint64_t>(b.type) << 8 | static_cast<uint64_t>(b.binding + 1))) * 1099511628211ull;
        cacheKey = GLProgramBinaryCache::Key(cacheKey);
        if (GLuint cached = GLProgramBinaryCache::TryLoad(cacheKey)) {
            m_programs[cached] = std::move(pi);
            return Program(cached);
        }
        GLProgramBinaryCache::EnableParallelCompile();

        std::string crossLog;
        const std::vector<std::string> glsl = shaders::ToOpenGL(pi.info, sets.frame ? *sets.frame : kNone, pi.resources, crossLog);
        if (glsl.empty()) return fail(crossLog);
        std::vector<ShaderSource> stages;
        for (size_t i = 0; i < glsl.size(); ++i) stages.push_back({ pi.info.stages[i], glsl[i] });

        // All stages queued before anything is queried: with parallel shader compile the driver works on them at once.
        std::vector<GLuint> shaders;
        for (const ShaderSource& s : stages) {
            GLuint sh = glCreateShader(ToGL(s.stage));
            const char* src = s.code.c_str();
            glShaderSource(sh, 1, &src, nullptr);
            glCompileShader(sh);
            shaders.push_back(sh);
        }

        GLuint prog = glCreateProgram();
        for (GLuint s : shaders) glAttachShader(prog, s);
        GLProgramBinaryCache::MarkRetrievable(prog);
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            std::string log;
            for (size_t i = 0; i < shaders.size(); ++i) {
                GLint compiled = 0;
                glGetShaderiv(shaders[i], GL_COMPILE_STATUS, &compiled);
                if (!compiled) {
                    char buf[4096] = {};
                    glGetShaderInfoLog(shaders[i], sizeof(buf), nullptr, buf);
                    log += std::string(StageName(stages[i].stage)) + " shader: " + buf + "\n";
                }
            }
            char buf[4096] = {};
            glGetProgramInfoLog(prog, sizeof(buf), nullptr, buf);
            log += std::string("link: ") + buf;
            fail(log);
        }
        for (GLuint s : shaders) { glDetachShader(prog, s); glDeleteShader(s); }
        if (!ok) { glDeleteProgram(prog); return {}; }
        GLProgramBinaryCache::Store(prog, cacheKey);
        m_programs[prog] = std::move(pi);
        return Program(prog);
    }
    void DestroyProgram(Program p) override
    {
        if (!p) return;
        if (m_program == p.id) { glUseProgram(0); m_program = 0; m_current = nullptr; }
        glDeleteProgram(p.id);
        m_programs.erase(p.id);
    }
    const std::vector<UniformBlock>& GetUniformBlocks(Program p) override
    {
        static const std::vector<UniformBlock> none;
        auto it = m_programs.find(p.id);
        return it == m_programs.end() ? none : it->second.info.constants;
    }

    // ---- Pipelines ---------------------------------------------------------------------------------------------------
    struct PipelineInfo {
        GLuint      program = 0;
        bool        ownsProgram = false;
        bool        compute = false;
        GLuint      vao = 0;
        uint32_t    strides[16] = {};
        GLenum      primitive = GL_TRIANGLES;
        RenderState state;
        std::vector<BindingSlot> resources;   // set 1, when the program has no shared layout
    };
    std::unordered_map<uint32_t, PipelineInfo> m_pipelines;   // node-based: m_current points into it
    uint32_t m_nextPipeline = 1;

    struct VaoEntry { std::string key; GLuint vao; };
    std::vector<VaoEntry> m_vaos;   // one per vertex layout: a handful in the whole engine

    GLuint VaoFor(const VertexLayout& l)
    {
        std::string key;
        auto add = [&key](uint32_t v) { key.append(reinterpret_cast<const char*>(&v), 4); };
        for (const VertexAttribute& a : l.attributes) { add(a.location); add(a.binding); add(static_cast<uint32_t>(a.format)); add(a.offset); }
        for (const VertexBinding& b : l.bindings) { add(b.binding); add(b.stride); add(b.perInstance ? 1u : 0u); }
        for (const VaoEntry& e : m_vaos) if (e.key == key) return e.vao;

        GLuint id = 0;
        glGenVertexArrays(1, &id);
        glBindVertexArray(id);
        for (const VertexAttribute& a : l.attributes) {
            switch (a.format) {
            case VertexFormat::Float1:     glVertexAttribFormat(a.location, 1, GL_FLOAT, GL_FALSE, a.offset); break;
            case VertexFormat::Float2:     glVertexAttribFormat(a.location, 2, GL_FLOAT, GL_FALSE, a.offset); break;
            case VertexFormat::Float3:     glVertexAttribFormat(a.location, 3, GL_FLOAT, GL_FALSE, a.offset); break;
            case VertexFormat::Float4:     glVertexAttribFormat(a.location, 4, GL_FLOAT, GL_FALSE, a.offset); break;
            case VertexFormat::UByte4Norm: glVertexAttribFormat(a.location, 4, GL_UNSIGNED_BYTE, GL_TRUE, a.offset); break;
            case VertexFormat::UInt1:      glVertexAttribIFormat(a.location, 1, GL_UNSIGNED_INT, a.offset); break;
            case VertexFormat::Int1:       glVertexAttribIFormat(a.location, 1, GL_INT, a.offset); break;
            }
            glVertexAttribBinding(a.location, a.binding);
            glEnableVertexAttribArray(a.location);
        }
        for (const VertexBinding& b : l.bindings) glVertexBindingDivisor(b.binding, b.perInstance ? 1 : 0);
        glBindVertexArray(m_boundVao);
        m_vaos.push_back({ std::move(key), id });
        return id;
    }

    Pipeline CreateGraphicsPipeline(const GraphicsPipelineDesc& d) override
    {
        if (!d.program) return {};
        PipelineInfo p;
        p.program = d.program.id;
        p.resources = m_programs[d.program.id].resources;
        p.ownsProgram = d.ownsProgram;
        p.vao = VaoFor(d.vertices);
        for (const VertexBinding& b : d.vertices.bindings) if (b.binding < 16) p.strides[b.binding] = b.stride;
        p.primitive = ToGL(d.primitive);
        p.state = d.state;
        p.state.depthWrite = d.state.depthTest && d.state.depthWrite;
        const uint32_t id = m_nextPipeline++;
        m_pipelines.emplace(id, p);
        return Pipeline(id);
    }
    Pipeline CreateComputePipeline(Program program, bool ownsProgram, const char*) override
    {
        if (!program) return {};
        PipelineInfo p;
        p.program = program.id;
        p.resources = m_programs[program.id].resources;
        p.ownsProgram = ownsProgram;
        p.compute = true;
        const uint32_t id = m_nextPipeline++;
        m_pipelines.emplace(id, p);
        return Pipeline(id);
    }
    void DestroyPipeline(Pipeline handle) override
    {
        auto it = m_pipelines.find(handle.id);
        if (it == m_pipelines.end()) return;
        if (m_current == &it->second) m_current = nullptr;
        const PipelineInfo p = it->second;
        m_pipelines.erase(it);
        if (p.ownsProgram) DestroyProgram(Program(p.program));
    }

    // ---- Bind groups -------------------------------------------------------------------------------------------------
    // A layout gives each binding its GL number (shaders::GLNumber); a group is the list of what to bind.
    struct GroupInfo { uint32_t layout = 0; std::vector<BindEntry> entries; };
    std::unordered_map<uint32_t, std::vector<BindingSlot>> m_layouts;
    std::unordered_map<uint32_t, GroupInfo> m_groups;
    uint32_t m_nextLayout = 1, m_nextGroup = 1;

    BindGroupLayout CreateBindGroupLayout(const std::vector<BindingSlot>& slots) override
    {
        m_layouts[m_nextLayout] = slots;
        return BindGroupLayout(m_nextLayout++);
    }
    void DestroyBindGroupLayout(BindGroupLayout l) override { m_layouts.erase(l.id); }
    BindGroup CreateBindGroup(BindGroupLayout layout, const std::vector<BindEntry>& entries) override
    {
        m_groups[m_nextGroup] = { layout.id, entries };
        return BindGroup(m_nextGroup++);
    }
    void UpdateBindGroup(BindGroup g, const std::vector<BindEntry>& entries) override
    {
        auto it = m_groups.find(g.id);
        if (it != m_groups.end()) it->second.entries = entries;
    }
    void DestroyBindGroup(BindGroup g) override { m_groups.erase(g.id); }

    GLenum m_unitTarget[32] = {};   // last target bound on each unit (what a null texture unbinds)

    // Every binding of the layout: what the entries don't mention is unbound.
    void Bind(int set, const std::vector<BindingSlot>& layout, const std::vector<BindEntry>& entries)
    {
        static const BindEntry kNothing;
        for (const BindingSlot& s : layout) {
            const BindEntry* found = &kNothing;
            for (const BindEntry& x : entries) if (x.type == s.type && x.binding == s.binding) found = &x;
            const BindEntry& e = *found;
            const int number = shaders::GLNumber(set, layout, s.type, s.binding);
            const GLuint slot = static_cast<GLuint>(number);
            switch (s.type) {
            case BindingType::Texture: {
                if (number >= kScratchUnit) break;
                if (number != m_activeUnit) { glActiveTexture(GL_TEXTURE0 + slot); m_activeUnit = number; }
                auto it = m_textures.find(e.texture.id);
                if (it == m_textures.end()) {
                    glBindTexture(m_unitTarget[slot] ? m_unitTarget[slot] : GL_TEXTURE_2D, 0);
                } else {
                    glBindTexture(it->second.target, e.texture.id);
                    m_unitTarget[slot] = it->second.target;
                }
                glBindSampler(slot, e.sampler.id);
                break;
            }
            case BindingType::StorageImage: {
                auto it = m_textures.find(e.texture.id);
                if (it == m_textures.end()) { glBindImageTexture(slot, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8); break; }
                const TextureType t = it->second.desc.type;
                const GLboolean layered = (t != TextureType::Tex2D && t != TextureType::Tex2DMS) ? GL_TRUE : GL_FALSE;
                glBindImageTexture(slot, e.texture.id, e.mip, layered, 0, GL_READ_WRITE, ToGL(it->second.desc.format).internal);
                m_computeImages.push_back(number);
                break;
            }
            case BindingType::UniformBuffer: BindRange(GL_UNIFORM_BUFFER, slot, e.buffer); break;
            case BindingType::StorageBuffer: BindRange(GL_SHADER_STORAGE_BUFFER, slot, e.buffer); break;
            }
        }
    }
    void BindRange(GLenum target, GLuint slot, const BufferSlice& b)
    {
        auto it = m_buffers.find(b.buffer.id);
        if (it == m_buffers.end()) { glBindBufferBase(target, slot, 0); return; }
        const size_t size = b.size ? b.size : it->second - std::min(b.offset, it->second);
        glBindBufferRange(target, slot, b.buffer.id, static_cast<GLintptr>(b.offset), static_cast<GLsizeiptr>(size));
    }

    // ---- Passes ------------------------------------------------------------------------------------------------------
    struct Point { GLuint tex = 0; int mip = 0; int layer = 0; bool operator==(const Point&) const = default; };
    struct Fbo { GLuint id = 0; Point color[4]; int count = 0; Point depth; };
    std::vector<Fbo> m_fbos;

    void Attach(GLenum point, const Point& p)
    {
        auto it = m_textures.find(p.tex);
        if (it == m_textures.end()) return;
        const TextureType type = it->second.desc.type;
        if (p.layer == kAllLayers)
            glFramebufferTexture(GL_FRAMEBUFFER, point, p.tex, p.mip);
        else if (type == TextureType::Cube)
            glFramebufferTexture2D(GL_FRAMEBUFFER, point, GL_TEXTURE_CUBE_MAP_POSITIVE_X + p.layer, p.tex, p.mip);
        else if (type == TextureType::Tex2DArray || type == TextureType::CubeArray || type == TextureType::Tex3D)
            glFramebufferTextureLayer(GL_FRAMEBUFFER, point, p.tex, p.mip, p.layer);
        else
            glFramebufferTexture2D(GL_FRAMEBUFFER, point, type == TextureType::Tex2DMS ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D,
                p.tex, p.mip);
    }

    // The framebuffer with exactly these attachments, created the first time. Left bound to GL_FRAMEBUFFER.
    GLuint FramebufferFor(const Point* color, int count, const Point& depth, const char* name)
    {
        for (const Fbo& f : m_fbos)
            if (f.count == count && f.depth == depth && std::equal(color, color + count, f.color)) {
                glBindFramebuffer(GL_FRAMEBUFFER, f.id);
                return f.id;
            }
        Fbo f;
        f.count = count;
        f.depth = depth;
        for (int i = 0; i < count; ++i) f.color[i] = color[i];
        glGenFramebuffers(1, &f.id);
        glBindFramebuffer(GL_FRAMEBUFFER, f.id);
        for (int i = 0; i < count; ++i) Attach(GL_COLOR_ATTACHMENT0 + i, color[i]);
        if (depth.tex) {
            auto it = m_textures.find(depth.tex);
            const bool stencil = it != m_textures.end() && HasStencil(it->second.desc.format);
            Attach(stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, depth);
        }
        static const GLenum bufs[4] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3 };
        if (count > 0) { glDrawBuffers(count, bufs); glReadBuffer(GL_COLOR_ATTACHMENT0); }
        else { glDrawBuffer(GL_NONE); glReadBuffer(GL_NONE); }
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE)
            Debug::Error("RHI/GL") << "Pass '" << name << "': framebuffer incomplete (0x" << std::hex << status << std::dec << ")\n";
        m_fbos.push_back(f);
        return f.id;
    }
    void DropFramebuffersOf(uint32_t tex)
    {
        for (size_t i = 0; i < m_fbos.size();) {
            const Fbo& f = m_fbos[i];
            bool uses = f.depth.tex == tex;
            for (int c = 0; c < f.count; ++c) uses |= f.color[c].tex == tex;
            if (!uses) { ++i; continue; }
            glDeleteFramebuffers(1, &f.id);
            m_fbos.erase(m_fbos.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    void CheckNoPass(const char* what)
    {
        if (!m_inPass) return;
        Debug::Error("RHI/GL") << what << " inside pass '" << m_pass.name << "'\n";
        EndRenderPass();
    }

    void BeginRenderPass(const RenderPassDesc& desc) override
    {
        CheckNoPass("BeginRenderPass");
        m_pass = desc;
        m_inPass = true;
        if (m_debug) glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0, -1, desc.name);

        const int count = std::min<int>(static_cast<int>(desc.colors.size()), 4);
        const bool window = count > 0 && desc.colors[0].texture.id == kBackBufferId;
        const TextureDesc* size = GetTextureDesc(count > 0 ? desc.colors[0].texture : desc.depth.texture);
        const int mip = count > 0 ? desc.colors[0].mip : desc.depth.mip;
        m_passW = size ? std::max(1, size->width >> mip) : 1;
        m_passH = size ? std::max(1, size->height >> mip) : 1;

        if (window) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else {
            Point color[4];
            for (int i = 0; i < count; ++i) color[i] = { desc.colors[i].texture.id, desc.colors[i].mip, desc.colors[i].layer };
            Point depth;
            if (desc.depth.texture) depth = { desc.depth.texture.id, desc.depth.mip, desc.depth.layer };
            FramebufferFor(color, count, depth, desc.name);
        }
        SetViewport(0, 0, m_passW, m_passH);
        SetScissor(0, 0, m_passW, m_passH);

        // DontCare is just not clearing: glInvalidateFramebuffer is only a hint, and one more thing for an old driver to
        // get wrong.
        for (int i = 0; i < count; ++i)
            if (desc.colors[i].load == LoadOp::Clear) glClearBufferfv(GL_COLOR, i, &desc.colors[i].clear.x);
        if (desc.depth.texture && desc.depth.load == LoadOp::Clear) {
            if (!m_state.depthWrite) { glDepthMask(GL_TRUE); m_state.depthWrite = true; }   // it masks clears too
            glClearBufferfv(GL_DEPTH, 0, &desc.depth.clear);
        }
        ResetPassState();
    }

    void ResetPassState()
    {
        m_current = nullptr;
        for (size_t& n : m_constantSize) n = 0;
    }

    void EndRenderPass() override
    {
        if (!m_inPass) return;
        m_inPass = false;
        auto resolve = [this](const Point& from, bool depth, Texture to) {
            const Point none, target{ to.id, 0, 0 };
            const GLuint src = depth ? FramebufferFor(nullptr, 0, from, "resolve source") : FramebufferFor(&from, 1, none, "resolve source");
            const GLuint dst = depth ? FramebufferFor(nullptr, 0, target, "resolve target") : FramebufferFor(&target, 1, none, "resolve target");
            glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst);
            SetScissor(0, 0, m_passW, m_passH);   // it clips blits
            glBlitFramebuffer(0, 0, m_passW, m_passH, 0, 0, m_passW, m_passH, depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT, GL_NEAREST);
        };
        for (const ColorTarget& c : m_pass.colors)
            if (c.resolve) resolve({ c.texture.id, c.mip, c.layer }, false, c.resolve);
        if (m_pass.depth.resolve) resolve({ m_pass.depth.texture.id, m_pass.depth.mip, m_pass.depth.layer }, true, m_pass.depth.resolve);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (m_debug) glPopDebugGroup();
        ResetPassState();
    }

    void BeginComputePass(const ComputePassDesc& desc) override
    {
        CheckNoPass("BeginComputePass");
        if (m_debug) glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0, -1, desc.name);
        m_computeBarrier = 0;
        if (!desc.writes.empty()) m_computeBarrier |= GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT;
        if (!desc.bufferWrites.empty()) m_computeBarrier |= GL_SHADER_STORAGE_BARRIER_BIT | GL_UNIFORM_BARRIER_BIT | GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT;
        m_computeImages.clear();
        ResetPassState();
    }
    void EndComputePass() override
    {
        if (m_computeBarrier) glMemoryBarrier(m_computeBarrier);
        for (int slot : m_computeImages) glBindImageTexture(static_cast<GLuint>(slot), 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        m_computeImages.clear();
        if (m_debug) glPopDebugGroup();
        ResetPassState();
    }

    // ---- Inside a pass -----------------------------------------------------------------------------------------------
    void ApplyState(const RenderState& s)
    {
        auto cap = [](GLenum c, bool on) { if (on) glEnable(c); else glDisable(c); };
        if (s.depthTest != m_state.depthTest) cap(GL_DEPTH_TEST, s.depthTest);
        if (s.depthWrite != m_state.depthWrite) glDepthMask(s.depthWrite ? GL_TRUE : GL_FALSE);
        if (s.depthFunc != m_state.depthFunc) glDepthFunc(ToGL(s.depthFunc));
        if (s.blend != m_state.blend) cap(GL_BLEND, s.blend);
        if (s.srcRGB != m_state.srcRGB || s.dstRGB != m_state.dstRGB || s.srcAlpha != m_state.srcAlpha || s.dstAlpha != m_state.dstAlpha)
            glBlendFuncSeparate(ToGL(s.srcRGB), ToGL(s.dstRGB), ToGL(s.srcAlpha), ToGL(s.dstAlpha));
        if (s.blendOp != m_state.blendOp) glBlendEquation(ToGL(s.blendOp));
        if (s.cull != m_state.cull) {
            cap(GL_CULL_FACE, s.cull != CullMode::None);
            if (s.cull != CullMode::None) glCullFace(s.cull == CullMode::Front ? GL_FRONT : GL_BACK);
        }
        if (s.depthBiasSlope != m_state.depthBiasSlope || s.depthBiasConstant != m_state.depthBiasConstant) {
            cap(GL_POLYGON_OFFSET_FILL, s.depthBiasSlope != 0.0f || s.depthBiasConstant != 0.0f);
            glPolygonOffset(s.depthBiasSlope, s.depthBiasConstant);
        }
        if (s.depthClamp != m_state.depthClamp) cap(GL_DEPTH_CLAMP, s.depthClamp);
        m_state = s;
    }

    void SetPipeline(Pipeline handle) override
    {
        auto it = m_pipelines.find(handle.id);
        m_current = it != m_pipelines.end() ? &it->second : nullptr;
        if (!m_current) return;
        if (m_program != m_current->program) { glUseProgram(m_current->program); m_program = m_current->program; }
        if (m_current->compute) return;
        if (m_boundVao != m_current->vao) { glBindVertexArray(m_current->vao); m_boundVao = m_current->vao; }
        ApplyState(m_current->state);
    }
    void SetBindGroup(int set, BindGroup g) override
    {
        auto it = m_groups.find(g.id);
        if (it == m_groups.end()) return;
        auto layout = m_layouts.find(it->second.layout);
        if (layout != m_layouts.end()) Bind(set, layout->second, it->second.entries);
    }
    void SetResources(int set, const std::vector<BindEntry>& entries, BindGroupLayout layout) override
    {
        auto it = m_layouts.find(layout.id);
        if (it != m_layouts.end()) Bind(set, it->second, entries);
        else if (m_current && set == kSetResources) Bind(set, m_current->resources, entries);
    }

    uint8_t m_constantData[3][kMaxConstantsSize] = {};
    size_t  m_constantSize[3] = {};

    using Device::SetConstants;
    void SetConstants(ConstantSlot slot, const void* data, size_t size) override
    {
        const int i = static_cast<int>(slot);
        if (size == 0 || size > kMaxConstantsSize) return;
        if (m_constantSize[i] == size && std::memcmp(m_constantData[i], data, size) == 0) return;   // already bound
        std::memcpy(m_constantData[i], data, size);
        m_constantSize[i] = size;
        BindRange(GL_UNIFORM_BUFFER, static_cast<GLuint>(shaders::GLConstantNumber(slot)), AllocTransient(data, size));
    }

    void SetVertexBuffer(uint32_t binding, const BufferSlice& b) override
    {
        if (!m_current || m_current->compute || binding >= 16) return;
        glBindVertexBuffer(binding, b.buffer.id, static_cast<GLintptr>(b.offset), static_cast<GLsizei>(m_current->strides[binding]));
    }
    void SetIndexBuffer(const BufferSlice& b, IndexType type) override
    {
        if (!m_current || m_current->compute) return;
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b.buffer.id);   // state of the pipeline's vertex array
        m_indexOffset = b.offset;
        m_indexType = type;
    }
    void SetViewport(int x, int y, int width, int height) override { glViewport(x, y, width, height); }
    void SetScissor(int x, int y, int width, int height) override
    {
        const bool on = x > 0 || y > 0 || x + width < m_passW || y + height < m_passH;
        if (on != m_scissorOn) { if (on) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST); m_scissorOn = on; }
        if (on) glScissor(x, y, std::max(0, width), std::max(0, height));
    }
    void Draw(int first, int count, int instances) override
    {
        if (!m_current || m_current->compute || count <= 0 || instances <= 0) return;
        if (instances == 1) glDrawArrays(m_current->primitive, first, count);
        else glDrawArraysInstanced(m_current->primitive, first, count, instances);
    }
    void DrawIndexed(int indexCount, int firstIndex, int instances) override
    {
        if (!m_current || m_current->compute || indexCount <= 0 || instances <= 0) return;
        const bool u16 = m_indexType == IndexType::UInt16;
        const GLenum type = u16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
        const void* offset = reinterpret_cast<const void*>(m_indexOffset + static_cast<size_t>(firstIndex) * (u16 ? 2 : 4));
        if (instances == 1) glDrawElements(m_current->primitive, indexCount, type, offset);
        else glDrawElementsInstanced(m_current->primitive, indexCount, type, offset, instances);
    }
    void Dispatch(uint32_t x, uint32_t y, uint32_t z) override { if (m_current && m_current->compute) glDispatchCompute(x, y, z); }

    // Every GL binding point a world's renderer uses back to 0: textures on every unit and target, samplers, image
    // units, indexed SSBO/UBO bindings, program, VAO, buffers, framebuffer. Deleting a bound object is meant to unbind
    // it, but an old AMD driver (Radeon 520, 21.19) kept a stale reference after leaving a match and crashed (null write
    // inside the driver) on the next scene's first draw.
    void ResetBindings() override
    {
        GLint units = 0, images = 0, ssbos = 0, ubos = 0;
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
        glGetIntegerv(GL_MAX_IMAGE_UNITS, &images);
        glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &ssbos);
        glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &ubos);

        static const GLenum kTargets[] = {
            GL_TEXTURE_2D, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_CUBE_MAP_ARRAY,
            GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_3D,
        };
        for (GLint u = 0; u < std::min(units, 32); ++u) {
            glActiveTexture(GL_TEXTURE0 + u);
            for (GLenum t : kTargets) glBindTexture(t, 0);
            glBindSampler(u, 0);
            m_unitTarget[u] = 0;
        }
        glActiveTexture(GL_TEXTURE0);
        m_activeUnit = 0;

        for (GLint i = 0; i < std::min(images, 8); ++i)
            glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        for (GLint i = 0; i < std::min(ssbos, 16); ++i)
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, 0);
        for (GLint i = 0; i < std::min(ubos, 16); ++i)
            glBindBufferBase(GL_UNIFORM_BUFFER, i, 0);

        glUseProgram(0);
        m_program = 0;
        m_current = nullptr;
        // The vertex arrays are shared by every mesh and outlive the world: their buffers are references too.
        for (const VaoEntry& e : m_vaos) {
            glBindVertexArray(e.vao);
            for (GLuint b = 0; b < 16; ++b) glBindVertexBuffer(b, 0, 0, 16);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
        glBindVertexArray(0);
        m_boundVao = 0;
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
    }

    // ---- Timestamps --------------------------------------------------------------------------------------------------
    Query CreateTimestampQuery() override { GLuint q = 0; glGenQueries(1, &q); return Query(q); }
    void DestroyQuery(Query q) override { GLuint id = q.id; if (id) glDeleteQueries(1, &id); }
    void WriteTimestamp(Query q) override { glQueryCounter(q.id, GL_TIMESTAMP); }
    bool GetTimestamp(Query q, uint64_t& ns) override
    {
        GLint available = 0;
        glGetQueryObjectiv(q.id, GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) return false;
        GLuint64 t = 0;
        glGetQueryObjectui64v(q.id, GL_QUERY_RESULT, &t);
        ns = t;
        return true;
    }

    // ---- Diagnostics -------------------------------------------------------------------------------------------------
    // Free video memory where the driver reports it (AMD: GL_ATI_meminfo, NVIDIA: GL_NVX_gpu_memory_info). Called when a
    // world is set up and torn down, so a leak across matches, or the peak while two worlds' render targets coexist
    // during a scene switch, shows in the log.
    void LogMemory(const char* when) override
    {
        if (m_ati) {
            GLint tex[4] = {}, vbo[4] = {};
            glGetIntegerv(GL_TEXTURE_FREE_MEMORY_ATI, tex);
            glGetIntegerv(GL_VBO_FREE_MEMORY_ATI, vbo);
            // AMD's integrated GPUs (Vega) report negative values once their carve-out is exhausted and they spill into
            // shared memory (down to -687 MB in the alpha test): logged as such, not as a free amount.
            if (tex[0] < 0 || vbo[0] < 0)
                Debug::Warning("GPUMemory") << when << ": dedicated memory exhausted (driver reports " << tex[0] / 1024
                    << " MB for textures, " << vbo[0] / 1024 << " MB for buffers; using shared memory)\n";
            else
                Debug::Info("GPUMemory") << when << ": free for textures " << tex[0] / 1024 << " MB, for buffers "
                    << vbo[0] / 1024 << " MB\n";
        } else if (m_nvx) {
            GLint total = 0, avail = 0;
            glGetIntegerv(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &total);
            glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &avail);
            Debug::Info("GPUMemory") << when << ": " << avail / 1024 << " / " << total / 1024 << " MB free\n";
        } else {
            static bool told = false;
            if (!told) Debug::Info("GPUMemory") << "The driver exposes no free-memory query (ATI_meminfo / NVX)\n";
            told = true;
        }
    }
    // Drains glGetError() into the log (a few at most: the queue is short). Catches errors without a debug context,
    // where drivers may report nothing through the debug callback.
    void LogErrors(const char* where) override
    {
        for (int i = 0; i < 8; ++i) {
            const GLenum e = glGetError();
            if (e == GL_NO_ERROR) return;
            Debug::Warning("GL") << where << ": glGetError 0x" << std::hex << e << std::dec << "\n";
        }
    }

private:
    GLFWwindow* m_window = nullptr;
    DeviceInfo  m_info;
    TextureDesc m_backDesc;
    RenderState m_state;                  // what GL is set to
    bool m_ati = false, m_nvx = false, m_debug = false;
    std::unordered_map<uint32_t, TexInfo> m_textures;
    GLuint m_boundVao = 0;
    GLuint m_program = 0;
    int    m_activeUnit = 0;
    GLuint m_readFbo = 0;                 // ReadTexture of array layers

    bool           m_inPass = false;
    RenderPassDesc m_pass;
    int            m_passW = 1, m_passH = 1;
    bool           m_scissorOn = false;
    const PipelineInfo* m_current = nullptr;
    size_t         m_indexOffset = 0;
    IndexType      m_indexType = IndexType::UInt32;
    GLbitfield     m_computeBarrier = 0;
    std::vector<int> m_computeImages;     // image units bound by the open compute pass
};

Device* CreateGLDevice(const DeviceCreateInfo& info)
{
    auto* dev = new GLDevice(info);
    if (!dev->Init(info)) { delete dev; return nullptr; }
    return dev;
}
}
