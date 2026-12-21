#pragma once
// RENDER HARDWARE INTERFACE. Everything the engine draws goes through this API; the graphics API underneath is picked at
// startup (CreateDevice): OpenGL 4.3 (RHI/OpenGL) or Vulkan 1.2 (RHI/Vulkan).
//
// The model is EXPLICIT, the one Vulkan, D3D12 and Metal share, so a backend never has to guess:
//   - RENDER PASSES (BeginRenderPass) name their targets, what happens to the old contents of each (load / clear / don't
//     care), whether the result is kept, where a multisampled target resolves, and every texture written earlier that
//     the pass samples (`reads`). That is all a backend needs for its barriers and layout transitions.
//   - PIPELINES are immutable objects with the shaders, vertex layout, fixed-function state and target formats.
//   - Resources are bound in GROUPS by how often they change: set 0 (kSetFrame) lights, shadows and environment, once per
//     viewpoint; set 1 (kSetResources) a submesh's textures and factors, or a full-screen pass's inputs. The numbers are
//     the shader's `layout(set = S, binding = B)`.
//   - Small uniform data goes through SetConstants into the three uniform blocks of set 2 (ConstantSlot), and everything
//     else the CPU writes per frame through AllocTransient: memory that lives until the frame ends, never rewritten.
//   - Nothing survives a pass: pipeline, groups, constants and vertex buffers are set again inside each one.
//
// Shaders are Vulkan GLSL (#version 450), compiled to SPIR-V; the OpenGL backend gets GLSL 4.30 generated from it
// (RHI/Shaders/ShaderCompiler.hpp).
//
// Clip space depth is Vulkan's: z in [0, w], so use glm's *_ZO projections; a depth texture holds NDC z as it is.
// The vertical axis is OpenGL's for every target in both backends (texture row 0 = bottom = v 0, NDC y up, gl_FragCoord
// from the bottom-left): a texture rendered by one backend holds the same image as the other's. Only the final image
// differs in how it reaches the screen, which the backend takes care of (Present).
//
// Render thread only.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <glm/glm.hpp>

struct GLFWwindow;

namespace rhi
{
    enum class Backend : uint8_t { OpenGL, Vulkan };
    const char* BackendName(Backend b);

    // ---- Handles ---------------------------------------------------------------------------------------------------
    // 0 = none. Plain values: copying one doesn't add a reference, Destroy* invalidates every copy.
    template <typename Tag>
    struct Handle {
        uint32_t id = 0;
        constexpr Handle() = default;
        constexpr explicit Handle(uint32_t i) : id(i) {}
        explicit operator bool() const { return id != 0; }
        bool operator==(const Handle& o) const { return id == o.id; }
        bool operator!=(const Handle& o) const { return id != o.id; }
        bool operator<(const Handle& o) const { return id < o.id; }
    };
    using Texture         = Handle<struct TextureTag>;
    using Buffer          = Handle<struct BufferTag>;
    using Program         = Handle<struct ProgramTag>;
    using Pipeline        = Handle<struct PipelineTag>;
    using Sampler         = Handle<struct SamplerTag>;
    using BindGroupLayout = Handle<struct BindGroupLayoutTag>;
    using BindGroup       = Handle<struct BindGroupTag>;
    using Query           = Handle<struct QueryTag>;          // GPU timestamp
    using Readback        = Handle<struct ReadbackTag>;       // asynchronous texture read

    // ---- Formats ---------------------------------------------------------------------------------------------------
    enum class Format : uint8_t {
        Undefined,
        R8, RG8, RGB8, RGBA8, SRGB8, SRGB8_A8,
        R16F, RG16F, RGBA16F,
        R32F, RG32F, RGBA32F,
        R32UI,
        D32F, D24S8, D32FS8,
        BC1, BC1_SRGB, BC3, BC3_SRGB, BC7, BC7_SRGB,
    };
    bool IsDepthFormat(Format f);
    bool HasStencil(Format f);
    bool IsCompressedFormat(Format f);
    bool IsSRGBFormat(Format f);
    // Bytes of a w x h image of this format (block-compressed: whole 4x4 blocks).
    size_t FormatImageSize(Format f, int w, int h);

    // Layout of CPU-side pixel data (uploads and reads). Rows are tightly packed, row 0 first (= the bottom row, v 0).
    enum class PixelFormat : uint8_t {
        R8, RG8, RGB8, RGBA8,
        R16F, RG16F, RGBA16F,      // raw half floats
        R32F, RG32F, RGB32F, RGBA32F,
        Depth32F,
        R32UI,
    };
    size_t PixelSize(PixelFormat p);

    enum class TextureType : uint8_t { Tex2D, Tex2DArray, Cube, CubeArray, Tex3D, Tex2DMS };

    // ---- Sampling --------------------------------------------------------------------------------------------------
    enum class Filter : uint8_t { Nearest, Linear };
    enum class MipFilter : uint8_t { None, Nearest, Linear };
    enum class Wrap : uint8_t { Repeat, MirroredRepeat, ClampToEdge, ClampToBorder };
    enum class CompareOp : uint8_t { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };

    struct SamplerDesc {
        Filter    minFilter = Filter::Linear;
        Filter    magFilter = Filter::Linear;
        MipFilter mipFilter = MipFilter::None;
        Wrap      wrapS = Wrap::Repeat, wrapT = Wrap::Repeat, wrapR = Wrap::Repeat;
        float     maxAnisotropy = 1.0f;
        float     lodBias = 0.0f;
        bool      compare = false;              // depth comparison (sampler*Shadow)
        CompareOp compareOp = CompareOp::LessEqual;
        glm::vec4 borderColor{ 0.0f };          // only 0/1 colours are portable (Vulkan has a fixed set)
        bool operator==(const SamplerDesc&) const = default;

        static SamplerDesc NearestClamp() { SamplerDesc d; d.minFilter = d.magFilter = Filter::Nearest; d.wrapS = d.wrapT = d.wrapR = Wrap::ClampToEdge; return d; }
        static SamplerDesc LinearClamp()  { SamplerDesc d; d.wrapS = d.wrapT = d.wrapR = Wrap::ClampToEdge; return d; }
    };

    struct TextureDesc {
        TextureType type = TextureType::Tex2D;
        Format      format = Format::RGBA8;
        int         width = 1, height = 1;
        int         depth = 1;      // array layers (Tex2DArray), cube faces x cubes (CubeArray: a multiple of 6), depth (Tex3D)
        int         mips = 1;       // levels allocated; uploads/renders/GenerateMips fill them
        int         samples = 1;    // Tex2DMS only
        bool        storage = false;           // bound as a storage image
        bool        asyncCompute = false;      // an async compute pass reads or writes it (ComputePassDesc::async)
        // The format is block-compressed but uploads come as uncompressed RGBA8: OpenGL compresses them in the driver;
        // a backend that can't keeps the texture uncompressed (RGBA8 / SRGB8_A8) instead.
        bool        compressOnUpload = false;
        SamplerDesc sampler;                   // the texture's own sampling state (GL texture parameters)
        const char* debugName = nullptr;
    };

    // ---- Buffers ---------------------------------------------------------------------------------------------------
    enum BufferUsage : uint32_t {
        BufferVertex = 1u << 0, BufferIndex = 1u << 1, BufferUniform = 1u << 2, BufferStorage = 1u << 3,
    };
    // Static: filled at creation (UpdateBuffer between passes is allowed but costs a copy). GpuOnly: only shaders write
    // it. Data the CPU writes every frame doesn't get a buffer: AllocTransient.
    enum class BufferMemory : uint8_t { Static, GpuOnly };

    // Part of a buffer. size 0 = from offset to the end.
    struct BufferSlice {
        Buffer buffer;
        size_t offset = 0;
        size_t size = 0;
        BufferSlice() = default;
        BufferSlice(Buffer b, size_t o = 0, size_t s = 0) : buffer(b), offset(o), size(s) {}
        explicit operator bool() const { return bool(buffer); }
    };

    // ---- Vertex input ----------------------------------------------------------------------------------------------
    enum class VertexFormat : uint8_t { Float1, Float2, Float3, Float4, UByte4Norm, UInt1, Int1 };
    struct VertexAttribute { uint32_t location; uint32_t binding; VertexFormat format; uint32_t offset; };
    struct VertexBinding   { uint32_t binding; uint32_t stride; bool perInstance = false; };
    struct VertexLayout {
        std::vector<VertexAttribute> attributes;
        std::vector<VertexBinding>   bindings;
    };
    enum class IndexType : uint8_t { UInt16, UInt32 };

    // ---- Resource binding ------------------------------------------------------------------------------------------
    inline constexpr int kSetFrame = 0;
    inline constexpr int kSetResources = 1;

    enum class BindingType : uint8_t { Texture, StorageImage, UniformBuffer, StorageBuffer };

    // One binding of a set's layout.
    struct BindingSlot {
        BindingType type = BindingType::Texture;
        int         binding = 0;
        TextureType dim = TextureType::Tex2D;   // textures: what the shader declares (what stands in for a null one)
        bool        depthCompare = false;       // sampler*Shadow
        bool operator==(const BindingSlot&) const = default;
    };

    // What goes in a binding. A null or missing texture or buffer reads as zero (black).
    struct BindEntry {
        BindingType type = BindingType::Texture;
        int         binding = 0;
        Texture     texture;
        Sampler     sampler;       // null = the texture's own sampling
        int         mip = 0;       // storage images
        BufferSlice buffer;

        static BindEntry Tex(int binding, Texture t, Sampler s = {}) { BindEntry e; e.binding = binding; e.texture = t; e.sampler = s; return e; }
        static BindEntry Image(int binding, Texture t, int mip = 0)  { BindEntry e; e.type = BindingType::StorageImage; e.binding = binding; e.texture = t; e.mip = mip; return e; }
        static BindEntry Ubo(int binding, const BufferSlice& b)      { BindEntry e; e.type = BindingType::UniformBuffer; e.binding = binding; e.buffer = b; return e; }
        static BindEntry Ssbo(int binding, const BufferSlice& b)     { BindEntry e; e.type = BindingType::StorageBuffer; e.binding = binding; e.buffer = b; return e; }
    };

    // The uniform blocks fed by SetConstants, in every program: set 2, binding = the value here, as in
    // `layout(set = 2, binding = 0, std140) uniform Pass { ... };`. Dynamic offsets into the frame's memory, so a draw's
    // matrices cost a copy and an offset, not a new group.
    enum class ConstantSlot : int {
        Draw = 0,             // matrices of a draw / parameters of a pass
        Material = 1,         // a Material's parameters (fragment stage)
        MaterialVertex = 2,   // a Material's parameters for its vertex stage
    };
    inline constexpr size_t kMaxConstantsSize = 4096;

    // ---- Programs --------------------------------------------------------------------------------------------------
    enum class ShaderStage : uint8_t { Vertex, Fragment, Compute };
    struct ShaderSource { ShaderStage stage; std::string code; };

    // Layouts shared with other programs, so a group stays bound across them. Null resources: built from what the
    // program declares (full-screen and compute passes).
    struct ProgramLayout {
        BindGroupLayout frame;
        BindGroupLayout resources;
    };

    // A constants block (ConstantSlot) as the compiler laid it out: lets a Material write its parameters by name.
    struct UniformMember { std::string name; uint32_t offset = 0; uint32_t size = 0; };
    struct UniformBlock  { int slot = 0; uint32_t size = 0; std::vector<UniformMember> members; };

    // ---- Pipelines -------------------------------------------------------------------------------------------------
    enum class BlendFactor : uint8_t {
        Zero, One, SrcColor, OneMinusSrcColor, DstColor, OneMinusDstColor,
        SrcAlpha, OneMinusSrcAlpha, DstAlpha, OneMinusDstAlpha,
    };
    enum class BlendOp : uint8_t { Add, Subtract, ReverseSubtract, Min, Max };
    enum class CullMode : uint8_t { None, Back, Front };
    enum class PrimitiveType : uint8_t { Triangles, TriangleStrip, Lines, LineStrip, Points };

    // Fixed-function state. The defaults are a full-screen pass's: no depth, no blending. Front faces are CCW.
    struct RenderState {
        bool        depthTest = false;
        bool        depthWrite = false;      // only with depthTest
        CompareOp   depthFunc = CompareOp::Less;
        bool        blend = false;
        BlendFactor srcRGB = BlendFactor::SrcAlpha, dstRGB = BlendFactor::OneMinusSrcAlpha;
        BlendFactor srcAlpha = BlendFactor::SrcAlpha, dstAlpha = BlendFactor::OneMinusSrcAlpha;
        BlendOp     blendOp = BlendOp::Add;
        CullMode    cull = CullMode::Back;
        float       depthBiasSlope = 0.0f, depthBiasConstant = 0.0f;   // glPolygonOffset(slope, constant)
        bool        depthClamp = false;
        bool operator==(const RenderState&) const = default;

        static RenderState Opaque() { RenderState s; s.depthTest = s.depthWrite = true; return s; }
        // Depth-tested against what is there, not written, blended over it.
        static RenderState Blended(BlendFactor src, BlendFactor dst)
        {
            RenderState s;
            s.depthTest = s.blend = true;
            s.srcRGB = s.srcAlpha = src;
            s.dstRGB = s.dstAlpha = dst;
            return s;
        }
    };

    // The formats a pipeline renders to; must match the pass it is used in.
    struct TargetFormats {
        Format color[4] = { Format::Undefined, Format::Undefined, Format::Undefined, Format::Undefined };
        int    colorCount = 0;
        Format depth = Format::Undefined;
        int    samples = 1;
        bool operator==(const TargetFormats&) const = default;

        static TargetFormats Color(Format c, Format depth = Format::Undefined, int samples = 1)
        {
            TargetFormats t; t.color[0] = c; t.colorCount = 1; t.depth = depth; t.samples = samples; return t;
        }
        static TargetFormats DepthOnly(Format d) { TargetFormats t; t.depth = d; return t; }
    };

    struct GraphicsPipelineDesc {
        Program       program;
        bool          ownsProgram = false;   // destroying the pipeline destroys the program too
        VertexLayout  vertices;
        PrimitiveType primitive = PrimitiveType::Triangles;
        RenderState   state;
        TargetFormats targets;
        const char*   debugName = nullptr;
    };

    // ---- Passes ----------------------------------------------------------------------------------------------------
    enum class LoadOp : uint8_t { Load, Clear, DontCare };   // the target's old contents when the pass starts
    enum class StoreOp : uint8_t { Store, DontCare };        // what is left of it when the pass ends

    // Layer that attaches every layer of an array/cube texture (the vertex shader picks one with gl_Layer).
    inline constexpr int kAllLayers = -1;

    struct ColorTarget {
        Texture   texture;
        LoadOp    load = LoadOp::Load;
        glm::vec4 clear{ 0.0f };
        StoreOp   store = StoreOp::Store;
        int       mip = 0, layer = 0;
        Texture   resolve;                  // a multisampled target's average goes here when the pass ends
    };
    struct DepthTarget {
        Texture   texture;
        LoadOp    load = LoadOp::Load;
        float     clear = 1.0f;
        StoreOp   store = StoreOp::Store;
        int       mip = 0, layer = 0;
        Texture   resolve;                  // sample 0
    };
    struct RenderPassDesc {
        const char*              name = "pass";
        std::vector<ColorTarget> colors;    // up to 4
        DepthTarget              depth;
        // Textures written on the GPU earlier that this pass samples. (Uploaded ones are always ready.) Undeclared, a
        // read is reported in the log and fixed at the cost of splitting the pass.
        std::vector<Texture>     reads;
    };
    struct ComputePassDesc {
        const char*          name = "compute";
        std::vector<Texture> reads;
        std::vector<Texture> writes;         // storage images, readable by any later pass that declares them
        std::vector<Buffer>  bufferWrites;   // storage buffers, readable by everything after the pass
        // May run on the GPU's compute queue, at the same time as the passes that come after it, until one of them
        // declares (or is) a use of what it writes: there the device makes the graphics queue wait. Only with
        // DeviceInfo::asyncCompute; otherwise it runs in order like any other. Its textures must have been created with
        // TextureDesc::asyncCompute, and the only buffers it may use are AllocTransient's.
        bool                 async = false;
    };

    // ---- Device information ----------------------------------------------------------------------------------------
    struct DeviceInfo {
        Backend     backend = Backend::OpenGL;
        std::string vendor, renderer, version;   // "NVIDIA Corporation", "NVIDIA GeForce RTX 3060/PCIe/SSE2", "4.6.0 ..."
        uint32_t    vendorId = 0;                // PCI id when known (0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel)
        int         maxSamples = 1;
        float       maxAnisotropy = 1.0f;
        bool        compute = false;             // compute shaders + image load/store + SSBO writes
        bool        storageFormats = false;      // storage images in R8, RG8, R16F, RG16F and RG32F too (not only RGBA8, RGBA16F and 32-bit ones)
        bool        asyncCompute = false;        // there is a compute queue besides the graphics one
        bool        layerFromVertexShader = false; // gl_Layer written by the vertex shader...
        std::string layerExtension;              // ...enabled by this GLSL extension (empty when unsupported)
        bool        timestampQueries = false;
        // Video memory the backend could measure, bytes (0 = unknown). GPUInfo prefers DXGI on Windows.
        long long   videoMemoryBytes = 0;
        bool        integrated = false;          // known integrated GPU (Vulkan device type)
        bool        integratedKnown = false;
    };
    // ---- The device ------------------------------------------------------------------------------------------------
    class Device {
    public:
        virtual ~Device() = default;

        virtual const DeviceInfo& Info() const = 0;

        // Frame boundaries. BeginFrame at the start of every render loop iteration (before any GPU work of that
        // frame); Present shows the back buffer and ends the frame (skip it when minimised: EndFrame then).
        virtual void BeginFrame() = 0;
        virtual void Present() = 0;
        virtual void EndFrame() = 0;
        virtual void SetVSync(bool enabled) = 0;
        // The window's framebuffer changed size (the back buffer follows it).
        virtual void OnWindowResized(int width, int height) = 0;
        // Waits for the GPU to finish everything submitted.
        virtual void Finish() = 0;
        // What Present shows: an RGBA8 colour target of the window's size. Can be rendered to and read, not sampled.
        virtual Texture BackBuffer() const = 0;

        // -- Textures (between passes) --
        virtual Texture CreateTexture(const TextureDesc& desc) = 0;
        // Replaces a texture's storage with a new description under the same handle. Contents are undefined until
        // uploaded, and bind groups holding it must be rebuilt.
        virtual void    ReallocateTexture(Texture tex, const TextureDesc& desc) = 0;
        virtual void    DestroyTexture(Texture tex) = 0;
        virtual const TextureDesc* GetTextureDesc(Texture tex) const = 0;
        // x/y/width/height in texels of `mip`. layer: array layer / cube face (CubeArray: cube * 6 + face) / 3D slice.
        virtual void    UploadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height,
                                      PixelFormat format, const void* data) = 0;
        // A whole compressed level (data in the texture's block format).
        virtual void    UploadCompressedTexture(Texture tex, int mip, int layer, int width, int height,
                                                const void* data, size_t bytes) = 0;
        // Fills mips 1.. from mip 0 (every layer).
        virtual void    GenerateMips(Texture tex) = 0;
        // Texel copy between same-format, single-sampled textures.
        virtual void    CopyTexture(Texture src, int srcMip, int srcLayer, int srcX, int srcY,
                                    Texture dst, int dstMip, int dstLayer, int dstX, int dstY, int width, int height) = 0;
        // Synchronous read (waits for the GPU): the texels of one level/layer, converted to `format`.
        virtual bool    ReadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height,
                                    PixelFormat format, void* out) = 0;
        // Asynchronous read: queued now, polled later without stalling.
        virtual Readback RequestReadTexture(Texture tex, int mip, int firstLayer, int layerCount, PixelFormat format) = 0;
        // False while the GPU hasn't got there yet (true at once with wait). On true the readback is consumed.
        virtual bool    FinishReadback(Readback rb, std::vector<uint8_t>& out, bool wait) = 0;
        virtual void    CancelReadback(Readback rb) = 0;

        virtual Sampler CreateSampler(const SamplerDesc& desc) = 0;
        virtual void    DestroySampler(Sampler s) = 0;

        // -- Buffers --
        virtual Buffer  CreateBuffer(size_t size, uint32_t usage, BufferMemory memory, const void* data = nullptr,
                                     const char* debugName = nullptr) = 0;
        virtual void    UpdateBuffer(Buffer buf, size_t offset, size_t size, const void* data) = 0;   // between passes
        virtual void    DestroyBuffer(Buffer buf) = 0;
        // A copy of `data` any command of this frame can read (vertex, index, uniform or storage). Any time, inside
        // passes too. Gone at the next BeginFrame.
        virtual BufferSlice AllocTransient(const void* data, size_t size) = 0;

        // -- Programs and pipelines --
        // Null on a compile/link error (logged, also into errorLog when given). debugName labels the log lines.
        virtual Program CreateProgram(const std::vector<ShaderSource>& stages, const ProgramLayout& layout,
                                      const char* debugName = nullptr, std::string* errorLog = nullptr) = 0;
        virtual void    DestroyProgram(Program p) = 0;
        // Its ConstantSlot blocks.
        virtual const std::vector<UniformBlock>& GetUniformBlocks(Program p) = 0;

        virtual Pipeline CreateGraphicsPipeline(const GraphicsPipelineDesc& desc) = 0;
        virtual Pipeline CreateComputePipeline(Program program, bool ownsProgram, const char* debugName = nullptr) = 0;
        virtual void     DestroyPipeline(Pipeline p) = 0;

        // -- Bind groups --
        virtual BindGroupLayout CreateBindGroupLayout(const std::vector<BindingSlot>& slots) = 0;
        virtual void      DestroyBindGroupLayout(BindGroupLayout layout) = 0;
        // Kept until destroyed: for resources that don't change (a submesh's textures and factors).
        virtual BindGroup CreateBindGroup(BindGroupLayout layout, const std::vector<BindEntry>& entries) = 0;
        // Other contents under the same handle, whoever holds it (after a ReallocateTexture, for one). Between passes.
        virtual void      UpdateBindGroup(BindGroup g, const std::vector<BindEntry>& entries) = 0;
        virtual void      DestroyBindGroup(BindGroup g) = 0;

        // -- Passes --
        virtual void    BeginRenderPass(const RenderPassDesc& desc) = 0;
        virtual void    EndRenderPass() = 0;
        virtual void    BeginComputePass(const ComputePassDesc& desc) = 0;
        virtual void    EndComputePass() = 0;

        // -- Inside a pass --
        virtual void    SetPipeline(Pipeline p) = 0;
        virtual void    SetBindGroup(int set, BindGroup g) = 0;
        // A group for this pass only. layout null: the current pipeline's.
        virtual void    SetResources(int set, const std::vector<BindEntry>& entries, BindGroupLayout layout = {}) = 0;
        virtual void    SetConstants(ConstantSlot slot, const void* data, size_t size) = 0;
        template <typename T> void SetConstants(ConstantSlot slot, const T& block)
        {
            static_assert(sizeof(T) % 16 == 0 && sizeof(T) <= kMaxConstantsSize, "std140 block: pad it to 16 bytes");
            SetConstants(slot, &block, sizeof(T));
        }
        virtual void    SetVertexBuffer(uint32_t binding, const BufferSlice& buffer) = 0;
        virtual void    SetIndexBuffer(const BufferSlice& buffer, IndexType type) = 0;
        // The whole target when the pass begins.
        virtual void    SetViewport(int x, int y, int width, int height) = 0;
        virtual void    SetScissor(int x, int y, int width, int height) = 0;
        virtual void    Draw(int first, int count, int instances = 1) = 0;
        virtual void    DrawIndexed(int indexCount, int firstIndex, int instances = 1) = 0;
        virtual void    Dispatch(uint32_t x, uint32_t y, uint32_t z) = 0;

        // -- Timestamps --
        virtual Query   CreateTimestampQuery() = 0;
        virtual void    DestroyQuery(Query q) = 0;
        virtual void    WriteTimestamp(Query q) = 0;
        // False if not available yet (never waits). Nanoseconds on the GPU clock.
        virtual bool    GetTimestamp(Query q, uint64_t& nanoseconds) = 0;

        // -- Diagnostics --
        // Drops every reference the API's own binding points hold (before a world's resources are deleted: an old GL
        // driver kept stale ones, see GLDevice).
        virtual void    ResetBindings() = 0;
        // Free video memory into the log ("when" labels the line), where the API can tell.
        virtual void    LogMemory(const char* when) = 0;
        // Pending API errors into the log (GL: glGetError).
        virtual void    LogErrors(const char* where) = 0;
    };

    // ---- Global device ---------------------------------------------------------------------------------------------
    struct DeviceCreateInfo {
        GLFWwindow* window = nullptr;
        bool        debug = false;   // GL debug context / Vulkan validation layers
        bool        vsync = false;
    };

    // The current device (null before CreateDevice / after DestroyDevice).
    Device* Get();
    inline Device& D() { return *Get(); }
    // Creates the device for `backend` on a window created for it (Window::Create picks the GLFW hints). Null with the
    // reason logged on failure (the caller falls back to another backend).
    Device* CreateDevice(Backend backend, const DeviceCreateInfo& info);
    void    DestroyDevice();
    // Convenience: create a 2D texture with data in one call.
    Texture CreateTexture2D(Format format, int width, int height, int mips, const SamplerDesc& sampler,
                            PixelFormat dataFormat = PixelFormat::RGBA8, const void* data = nullptr,
                            const char* debugName = nullptr);

    // Destroy-and-null helpers.
    inline void Release(Texture& t)         { if (t && Get()) D().DestroyTexture(t); t = {}; }
    inline void Release(Buffer& b)          { if (b && Get()) D().DestroyBuffer(b); b = {}; }
    inline void Release(Program& p)         { if (p && Get()) D().DestroyProgram(p); p = {}; }
    inline void Release(Pipeline& p)        { if (p && Get()) D().DestroyPipeline(p); p = {}; }
    inline void Release(Sampler& s)         { if (s && Get()) D().DestroySampler(s); s = {}; }
    inline void Release(BindGroupLayout& l) { if (l && Get()) D().DestroyBindGroupLayout(l); l = {}; }
    inline void Release(BindGroup& g)       { if (g && Get()) D().DestroyBindGroup(g); g = {}; }
    inline void Release(Query& q)           { if (q && Get()) D().DestroyQuery(q); q = {}; }
}

namespace std
{
    template <typename Tag>
    struct hash<rhi::Handle<Tag>> {
        size_t operator()(const rhi::Handle<Tag>& h) const noexcept { return std::hash<uint32_t>()(h.id); }
    };
}
