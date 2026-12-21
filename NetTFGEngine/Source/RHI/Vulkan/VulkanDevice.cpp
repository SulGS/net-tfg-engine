// Vulkan backend of the RHI. The explicit model of RHI.hpp is Vulkan's, so this is mostly a direct mapping; what the
// backend adds:
//
// Frames: every GPU command goes into the current frame's command buffer, which is always open (the device opens one
// at creation, so loading work before the first BeginFrame is recorded too). Present/EndFrame submit it; BeginFrame
// waits for the frame slot's previous use (kFrames in flight) and recycles its pools. A synchronous read (ReadTexture,
// Finish) submits what was recorded so far, waits, and opens a new command buffer in the same slot.
//
// Passes: BeginRenderPass turns its targets and declared reads into one batch of layout transitions, then begins
// dynamic rendering. A target whose old contents aren't loaded is transitioned from UNDEFINED, which is what lets the
// driver clear it fast instead of decompressing it first.
//
// States: every texture subresource tracks its layout and whether an unconsumed write is pending, so a pass only names
// what it uses and the barrier follows. Between passes uploads, mips and copies leave textures ready to sample. A pass
// that samples something it didn't declare is reported, and fixed by splitting it (Suspend / Resume).
//
// Descriptor sets: 0 = frame, 1 = resources, 2 = constants (three dynamic uniform buffers over the frame's transient
// memory, so SetConstants only changes an offset). Set and pipeline layouts are cached by content: equal layouts are the
// same object and a group fits any pipeline that declares the same slots.
//
// Orientation: offscreen images hold exactly what the OpenGL backend's do (row 0 = bottom, so no Y flip, and the front
// face is clockwise for GL's counter-clockwise); the window's back buffer is an offscreen image too, blitted upside down
// into the swapchain at Present. (The usual alternative is a negative viewport height; the engine's shaders count on
// gl_FragCoord and texture coordinates growing the same way.)

#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <GLFW/glfw3.h>

#include "VulkanDevice.hpp"
#include "RHI/Shaders/ShaderCompiler.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Utils/UserDataPath.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glm/gtc/packing.hpp>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rhi
{
namespace
{
    constexpr uint32_t kFrames = 2;
    constexpr size_t kTransientChunk = 4u << 20;
    constexpr size_t kTransientAlign = 256;       // no GPU asks for a larger uniform/storage offset alignment
    constexpr VkDeviceSize kStagingChunk = 32u << 20;
    constexpr uint32_t kQueriesPerFrame = 256;
    constexpr uint32_t kDummyVertexBinding = 30;

    uint64_t Fnv(uint64_t h, const void* data, size_t n)
    {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
        return h;
    }

    const char* VkResultName(VkResult r)
    {
        switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        default: return "VkResult";
        }
    }

#define VK_CHECK(expr) do { VkResult r_ = (expr); if (r_ != VK_SUCCESS) { \
        Debug::Error("RHI/Vulkan") << #expr << " failed: " << VkResultName(r_) << " (" << int(r_) << ")\n"; } } while (0)

    VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
    {
        static std::mutex m;
        static std::unordered_map<int32_t, int> seen;
        {
            std::lock_guard<std::mutex> lock(m);
            if (++seen[data ? data->messageIdNumber : 0] > 5) return VK_FALSE;
        }
        const char* msg = data && data->pMessage ? data->pMessage : "";
        if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
            Debug::Warning("Vulkan") << "ERROR: " << msg << " | stack: " << Debug::CallerStack(1, 10) << "\n";
        else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
            Debug::Warning("Vulkan") << msg << "\n";
        return VK_FALSE;
    }

    // ---- Formats ---------------------------------------------------------------------------------------------------
    // The VkFormat a texture is stored in. RGB formats are stored RGBA (3-channel sampling is rarely supported), and a
    // compressOnUpload texture stays uncompressed (no driver-side compression in Vulkan).
    VkFormat StorageFormat(const TextureDesc& d, bool& rgbExpand)
    {
        rgbExpand = false;
        switch (d.format) {
        case Format::R8:       return VK_FORMAT_R8_UNORM;
        case Format::RG8:      return VK_FORMAT_R8G8_UNORM;
        case Format::RGB8:     rgbExpand = true; return VK_FORMAT_R8G8B8A8_UNORM;
        case Format::RGBA8:    return VK_FORMAT_R8G8B8A8_UNORM;
        case Format::SRGB8:    rgbExpand = true; return VK_FORMAT_R8G8B8A8_SRGB;
        case Format::SRGB8_A8: return VK_FORMAT_R8G8B8A8_SRGB;
        case Format::R16F:     return VK_FORMAT_R16_SFLOAT;
        case Format::RG16F:    return VK_FORMAT_R16G16_SFLOAT;
        case Format::RGBA16F:  return VK_FORMAT_R16G16B16A16_SFLOAT;
        case Format::R32F:     return VK_FORMAT_R32_SFLOAT;
        case Format::RG32F:    return VK_FORMAT_R32G32_SFLOAT;
        case Format::RGBA32F:  return VK_FORMAT_R32G32B32A32_SFLOAT;
        case Format::R32UI:    return VK_FORMAT_R32_UINT;
        case Format::D32F:     return VK_FORMAT_D32_SFLOAT;
        case Format::D24S8:    return VK_FORMAT_D24_UNORM_S8_UINT;
        case Format::D32FS8:   return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case Format::BC1:      return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case Format::BC1_SRGB: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case Format::BC3:      return VK_FORMAT_BC3_UNORM_BLOCK;
        case Format::BC3_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
        case Format::BC7:      return d.compressOnUpload ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_BC7_UNORM_BLOCK;
        case Format::BC7_SRGB: return d.compressOnUpload ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_BC7_SRGB_BLOCK;
        default:               return VK_FORMAT_R8G8B8A8_UNORM;
        }
    }

    bool IsDepthVk(VkFormat f)
    {
        return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT
            || f == VK_FORMAT_D16_UNORM;
    }
    bool HasStencilVk(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }
    bool IsBlockVk(VkFormat f) { return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK; }
    uint32_t BlockBytes(VkFormat f)
    {
        switch (f) {
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return 8;
        default: return 16;
        }
    }

    // Bytes per texel of uncompressed storage formats.
    uint32_t TexelSize(VkFormat f)
    {
        switch (f) {
        case VK_FORMAT_R8_UNORM: return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: return 2;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT:
        case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D24_UNORM_S8_UINT: return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        default: return 4;
        }
    }

    // Texels <-> float4 for the conversions between PixelFormat data and storage formats (uploads that don't match,
    // every readback). Integer formats go through the float as their raw value.
    void DecodePixel(PixelFormat p, const uint8_t* src, float out[4])
    {
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
        auto f32 = [&](int i) { float v; std::memcpy(&v, src + i * 4, 4); return v; };
        auto f16 = [&](int i) { uint16_t v; std::memcpy(&v, src + i * 2, 2); return glm::unpackHalf1x16(v); };
        switch (p) {
        case PixelFormat::R8:      out[0] = src[0] / 255.0f; break;
        case PixelFormat::RG8:     out[0] = src[0] / 255.0f; out[1] = src[1] / 255.0f; break;
        case PixelFormat::RGB8:    for (int c = 0; c < 3; ++c) out[c] = src[c] / 255.0f; break;
        case PixelFormat::RGBA8:   for (int c = 0; c < 4; ++c) out[c] = src[c] / 255.0f; break;
        case PixelFormat::R16F:    out[0] = f16(0); break;
        case PixelFormat::RG16F:   out[0] = f16(0); out[1] = f16(1); break;
        case PixelFormat::RGBA16F: for (int c = 0; c < 4; ++c) out[c] = f16(c); break;
        case PixelFormat::R32F: case PixelFormat::Depth32F: out[0] = f32(0); break;
        case PixelFormat::RG32F:   out[0] = f32(0); out[1] = f32(1); break;
        case PixelFormat::RGB32F:  for (int c = 0; c < 3; ++c) out[c] = f32(c); break;
        case PixelFormat::RGBA32F: for (int c = 0; c < 4; ++c) out[c] = f32(c); break;
        case PixelFormat::R32UI:   { uint32_t v; std::memcpy(&v, src, 4); out[0] = static_cast<float>(v); break; }
        }
    }
    void EncodePixel(PixelFormat p, const float in[4], uint8_t* dst)
    {
        auto u8 = [](float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        auto f16 = [&](int i, float v) { const uint16_t h = glm::packHalf1x16(v); std::memcpy(dst + i * 2, &h, 2); };
        auto f32 = [&](int i, float v) { std::memcpy(dst + i * 4, &v, 4); };
        switch (p) {
        case PixelFormat::R8:      dst[0] = u8(in[0]); break;
        case PixelFormat::RG8:     dst[0] = u8(in[0]); dst[1] = u8(in[1]); break;
        case PixelFormat::RGB8:    for (int c = 0; c < 3; ++c) dst[c] = u8(in[c]); break;
        case PixelFormat::RGBA8:   for (int c = 0; c < 4; ++c) dst[c] = u8(in[c]); break;
        case PixelFormat::R16F:    f16(0, in[0]); break;
        case PixelFormat::RG16F:   f16(0, in[0]); f16(1, in[1]); break;
        case PixelFormat::RGBA16F: for (int c = 0; c < 4; ++c) f16(c, in[c]); break;
        case PixelFormat::R32F: case PixelFormat::Depth32F: f32(0, in[0]); break;
        case PixelFormat::RG32F:   f32(0, in[0]); f32(1, in[1]); break;
        case PixelFormat::RGB32F:  for (int c = 0; c < 3; ++c) f32(c, in[c]); break;
        case PixelFormat::RGBA32F: for (int c = 0; c < 4; ++c) f32(c, in[c]); break;
        case PixelFormat::R32UI:   { const uint32_t v = static_cast<uint32_t>(in[0]); std::memcpy(dst, &v, 4); break; }
        }
    }
    // The PixelFormat whose layout matches a storage format byte for byte.
    bool NativePixelFormat(VkFormat f, PixelFormat& p)
    {
        switch (f) {
        case VK_FORMAT_R8_UNORM:                p = PixelFormat::R8; return true;
        case VK_FORMAT_R8G8_UNORM:              p = PixelFormat::RG8; return true;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:           p = PixelFormat::RGBA8; return true;
        case VK_FORMAT_R16_SFLOAT:              p = PixelFormat::R16F; return true;
        case VK_FORMAT_R16G16_SFLOAT:           p = PixelFormat::RG16F; return true;
        case VK_FORMAT_R16G16B16A16_SFLOAT:     p = PixelFormat::RGBA16F; return true;
        case VK_FORMAT_R32_SFLOAT:              p = PixelFormat::R32F; return true;
        case VK_FORMAT_R32G32_SFLOAT:           p = PixelFormat::RG32F; return true;
        case VK_FORMAT_R32G32B32A32_SFLOAT:     p = PixelFormat::RGBA32F; return true;
        case VK_FORMAT_R32_UINT:                p = PixelFormat::R32UI; return true;
        case VK_FORMAT_D32_SFLOAT:              p = PixelFormat::Depth32F; return true;
        default: return false;
        }
    }

    VkFilter ToVk(Filter f) { return f == Filter::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR; }
    VkSamplerAddressMode ToVk(Wrap w)
    {
        switch (w) {
        case Wrap::MirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case Wrap::ClampToEdge:    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case Wrap::ClampToBorder:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default:                   return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    VkCompareOp ToVk(CompareOp op)
    {
        switch (op) {
        case CompareOp::Never:        return VK_COMPARE_OP_NEVER;
        case CompareOp::Less:         return VK_COMPARE_OP_LESS;
        case CompareOp::Equal:        return VK_COMPARE_OP_EQUAL;
        case CompareOp::LessEqual:    return VK_COMPARE_OP_LESS_OR_EQUAL;
        case CompareOp::Greater:      return VK_COMPARE_OP_GREATER;
        case CompareOp::NotEqual:     return VK_COMPARE_OP_NOT_EQUAL;
        case CompareOp::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default:                      return VK_COMPARE_OP_ALWAYS;
        }
    }
    VkBlendFactor ToVk(BlendFactor f)
    {
        switch (f) {
        case BlendFactor::Zero:             return VK_BLEND_FACTOR_ZERO;
        case BlendFactor::One:              return VK_BLEND_FACTOR_ONE;
        case BlendFactor::SrcColor:         return VK_BLEND_FACTOR_SRC_COLOR;
        case BlendFactor::OneMinusSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case BlendFactor::DstColor:         return VK_BLEND_FACTOR_DST_COLOR;
        case BlendFactor::OneMinusDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case BlendFactor::SrcAlpha:         return VK_BLEND_FACTOR_SRC_ALPHA;
        case BlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::DstAlpha:         return VK_BLEND_FACTOR_DST_ALPHA;
        default:                            return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        }
    }
    VkBlendOp ToVk(BlendOp op)
    {
        switch (op) {
        case BlendOp::Subtract:        return VK_BLEND_OP_SUBTRACT;
        case BlendOp::ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case BlendOp::Min:             return VK_BLEND_OP_MIN;
        case BlendOp::Max:             return VK_BLEND_OP_MAX;
        default:                       return VK_BLEND_OP_ADD;
        }
    }
    VkPrimitiveTopology ToVk(PrimitiveType p)
    {
        switch (p) {
        case PrimitiveType::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case PrimitiveType::Lines:         return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case PrimitiveType::LineStrip:     return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case PrimitiveType::Points:        return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        default:                           return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        }
    }
    VkFormat ToVk(VertexFormat f)
    {
        switch (f) {
        case VertexFormat::Float1:     return VK_FORMAT_R32_SFLOAT;
        case VertexFormat::Float2:     return VK_FORMAT_R32G32_SFLOAT;
        case VertexFormat::Float3:     return VK_FORMAT_R32G32B32_SFLOAT;
        case VertexFormat::UByte4Norm: return VK_FORMAT_R8G8B8A8_UNORM;
        case VertexFormat::UInt1:      return VK_FORMAT_R32_UINT;
        case VertexFormat::Int1:       return VK_FORMAT_R32_SINT;
        default:                       return VK_FORMAT_R32G32B32A32_SFLOAT;
        }
    }

    // What a layout's users are, for the source side of a barrier when no write is pending.
    VkPipelineStageFlags StagesOf(VkImageLayout l)
    {
        switch (l) {
        case VK_IMAGE_LAYOUT_UNDEFINED:                        return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:         return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:         return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:             return VK_PIPELINE_STAGE_TRANSFER_BIT;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:                  return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        default:                                               return VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
    }

    struct Usage { VkImageLayout layout; VkPipelineStageFlags stage; VkAccessFlags access; bool write; };
    Usage UsageSampled()  { return { VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, false }; }
    Usage UsageStorage()  { return { VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, true }; }
    Usage UsageColor()    { return { VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true }; }
    Usage UsageDepth()    { return { VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, true }; }
    Usage UsageTransferSrc() { return { VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, false }; }
    Usage UsageTransferDst() { return { VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, true }; }

    template <typename T>
    struct Table {
        std::vector<T> items{ T{} };     // id 0 = none
        std::vector<uint32_t> freeIds;
        uint32_t Add(T&& t)
        {
            if (!freeIds.empty()) { const uint32_t id = freeIds.back(); freeIds.pop_back(); items[id] = std::move(t); return id; }
            items.push_back(std::move(t));
            return static_cast<uint32_t>(items.size() - 1);
        }
        T* Get(uint32_t id) { return (id > 0 && id < items.size() && items[id].alive) ? &items[id] : nullptr; }
        void Remove(uint32_t id) { if (id > 0 && id < items.size()) { items[id] = T{}; freeIds.push_back(id); } }
    };
}

class VulkanDevice final : public Device
{
    // ---- Resource records ----------------------------------------------------------------------------------------
    struct SubState {
        VkImageLayout        layout = VK_IMAGE_LAYOUT_UNDEFINED;
        bool                 pendingWrite = false;
        VkPipelineStageFlags writeStage = 0;
        VkAccessFlags        writeAccess = 0;
    };
    struct VTexture {
        bool              alive = false;
        TextureDesc       desc;
        VkFormat          format = VK_FORMAT_UNDEFINED;
        bool              rgbExpand = false;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        VkImage           image = VK_NULL_HANDLE;
        VmaAllocation     alloc = nullptr;
        uint32_t          mips = 1, layers = 1;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        VkImageViewType   viewType = VK_IMAGE_VIEW_TYPE_2D;
        VkImageView       sampledView = VK_NULL_HANDLE;
        int               baseMip = 0, maxMip = 0;
        std::unordered_map<uint64_t, VkImageView> views;   // attachment / storage views
        std::vector<SubState> state;                        // [layer * mips + mip]
        bool              internal = false;                // back buffer: not destroyed by the user
        bool              allSampled = false;              // every subresource sampled-ready (fast path per draw)
        uint64_t          asyncRead = 0, asyncWrite = 0;   // last async batch that uses it (m_asyncBatch)
    };
    struct VBuffer {
        bool          alive = false;
        VkBuffer      buffer = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        uint8_t*      mapped = nullptr;            // transient chunks only
        size_t        size = 0;
    };
    struct VSetLayout {
        bool alive = false;
        std::vector<BindingSlot> slots;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;   // owned by m_setLayoutCache
    };
    struct VGroup {
        bool alive = false;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        std::vector<BindingSlot> slots;
        std::vector<uint32_t> textures;
    };
    struct VProgram {
        bool alive = false;
        std::string name;
        shaders::CompiledProgram info;
        std::vector<VkShaderModule> modules;
        VkDescriptorSetLayout sets[2] = {};
        bool usesSet[2] = {};                      // the shaders read something of that set
        std::vector<BindingSlot> resources;        // set 1's slots
        VkPipelineLayout layout = VK_NULL_HANDLE;  // owned by m_pipelineLayoutCache
    };
    // Formats of a pass or pipeline; they must agree.
    struct Formats {
        VkFormat color[4] = {};
        uint32_t count = 0;
        VkFormat depth = VK_FORMAT_UNDEFINED;
        uint32_t samples = 1;
        bool operator==(const Formats&) const = default;
    };
    struct VPipeline {
        bool alive = false;
        VkPipeline pipeline = VK_NULL_HANDLE;
        bool compute = false;
        uint32_t program = 0;
        bool ownsProgram = false;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout sets[2] = {};
        bool usesSet[2] = {};
        std::vector<BindingSlot> resources;
        Formats formats;
        std::string name;
    };
    struct VSampler { bool alive = false; SamplerDesc desc; };
    struct VQuery { bool alive = false; uint64_t ns = 0; bool ready = false; };
    struct VReadback {
        bool alive = false;
        VkBuffer buffer = VK_NULL_HANDLE; VmaAllocation alloc = nullptr;
        uint64_t serial = 0;
        VkFormat format = VK_FORMAT_UNDEFINED; PixelFormat want = PixelFormat::RGBA8;
        int w = 0, h = 0, layers = 1;
    };

    struct Chunk { VkBuffer buffer = VK_NULL_HANDLE; VmaAllocation alloc = nullptr; uint8_t* mapped = nullptr; VkDeviceSize size = 0; };
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> cmds; size_t cmdsUsed = 0;             // more than one when async work splits the frame
        VkCommandPool asyncPool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> asyncCmds; size_t asyncCmdsUsed = 0;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
        uint64_t serial = 0;
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        std::vector<VkDescriptorPool> descPools;
        size_t descPool = 0;
        std::vector<uint32_t> transient; size_t transientChunk = 0; size_t transientOffset = 0;   // buffer ids
        std::vector<Chunk> staging;  size_t stagingChunk = 0; VkDeviceSize stagingOffset = 0;
        std::vector<Chunk> dedicatedStaging;
        VkQueryPool queries = VK_NULL_HANDLE; uint32_t queryCount = 0;
        std::vector<std::pair<uint32_t, uint32_t>> queryUses;   // (query id, index)
        bool queriesNeedReset = true;
    };

public:
    explicit VulkanDevice(const DeviceCreateInfo& ci) : m_window(ci.window), m_vsync(ci.vsync), m_debug(ci.debug) {}
    ~VulkanDevice() override { Shutdown(); }

    // =================================================================================================================
    // Creation
    // =================================================================================================================
    bool Init()
    {
        if (volkInitialize() != VK_SUCCESS) {
            Debug::Warning("RHI/Vulkan") << "No Vulkan loader (vulkan-1) found\n";
            return false;
        }
        uint32_t apiVersion = VK_API_VERSION_1_0;
        if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&apiVersion);
        if (apiVersion < VK_API_VERSION_1_2) {
            Debug::Warning("RHI/Vulkan") << "Vulkan loader is " << VK_API_VERSION_MAJOR(apiVersion) << "."
                << VK_API_VERSION_MINOR(apiVersion) << "; 1.2 is needed\n";
            return false;
        }
        if (!CreateInstance(apiVersion)) return false;
        if (glfwCreateWindowSurface(m_instance, m_window, nullptr, &m_surface) != VK_SUCCESS) {
            Debug::Warning("RHI/Vulkan") << "glfwCreateWindowSurface failed\n";
            return false;
        }
        if (!PickDevice()) return false;
        if (!CreateDevice()) return false;
        if (!CreateAllocator()) return false;
        CreateFrames();
        LoadPipelineCache();
        shaders::Initialize();

        int w = 0, h = 0;
        glfwGetFramebufferSize(m_window, &w, &h);
        m_windowW = std::max(1, w);
        m_windowH = std::max(1, h);
        if (!CreateSwapchain()) return false;

        OpenCommandBuffer();
        CreateConstantsLayout();
        CreateDummies();
        CreateBackBuffer();
        return true;
    }

    bool CreateInstance(uint32_t apiVersion)
    {
        uint32_t extCount = 0;
        const char** glfwExt = glfwGetRequiredInstanceExtensions(&extCount);
        if (!glfwExt) {
            Debug::Warning("RHI/Vulkan") << "GLFW can't present with Vulkan on this system\n";
            return false;
        }
        std::vector<const char*> exts(glfwExt, glfwExt + extCount);

        uint32_t layerCount = 0;
        vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
        std::vector<VkLayerProperties> layers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
        std::vector<const char*> enabledLayers;
        if (m_debug) {
            bool found = false;
            for (const auto& l : layers) if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) found = true;
            if (found) enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
            else Debug::Warning("RHI/Vulkan") << "Validation requested but VK_LAYER_KHRONOS_validation isn't installed (Vulkan SDK)\n";
        }
        uint32_t instExtCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, nullptr);
        std::vector<VkExtensionProperties> instExts(instExtCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, instExts.data());
        bool hasDebugUtils = false;
        for (const auto& e : instExts) if (std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) hasDebugUtils = true;
        if (m_debug && hasDebugUtils) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

        VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.pApplicationName = "NetTFGEngine";
        app.pEngineName = "NetTFGEngine";
        app.apiVersion = apiVersion >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
        VkInstanceCreateInfo ci{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        ci.pApplicationInfo = &app;
        ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        ci.ppEnabledExtensionNames = exts.data();
        ci.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
        ci.ppEnabledLayerNames = enabledLayers.data();
        const VkResult r = vkCreateInstance(&ci, nullptr, &m_instance);
        if (r != VK_SUCCESS) {
            Debug::Warning("RHI/Vulkan") << "vkCreateInstance failed: " << VkResultName(r) << "\n";
            return false;
        }
        volkLoadInstance(m_instance);
        m_instanceApi = app.apiVersion;

        if (m_debug && hasDebugUtils) {
            VkDebugUtilsMessengerCreateInfoEXT dci{ VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                            | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            dci.pfnUserCallback = DebugCallback;
            vkCreateDebugUtilsMessengerEXT(m_instance, &dci, nullptr, &m_messenger);
        }
        return true;
    }

    static bool HasExtension(const std::vector<VkExtensionProperties>& exts, const char* name)
    {
        for (const auto& e : exts) if (std::strcmp(e.extensionName, name) == 0) return true;
        return false;
    }

    bool PickDevice()
    {
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
        int bestScore = -1;
        std::string rejected;
        for (VkPhysicalDevice pd : devices) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(pd, &props);
            std::string why;
            if (props.apiVersion < VK_API_VERSION_1_2) why = "Vulkan < 1.2";

            uint32_t extCount = 0;
            vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
            std::vector<VkExtensionProperties> exts(extCount);
            vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());
            if (!HasExtension(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) why = "no swapchain";
            const bool core13 = props.apiVersion >= VK_API_VERSION_1_3 && m_instanceApi >= VK_API_VERSION_1_3;
            if (!core13 && !HasExtension(exts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) why = "no dynamic rendering";

            VkPhysicalDeviceFeatures f;
            vkGetPhysicalDeviceFeatures(pd, &f);
            if (!f.textureCompressionBC) why = "no BC texture compression";
            if (!f.imageCubeArray) why = "no cube map arrays";

            uint32_t qCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> qs(qCount);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, qs.data());
            int family = -1;
            for (uint32_t i = 0; i < qCount; ++i) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, m_surface, &present);
                if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) {
                    family = static_cast<int>(i);
                    break;
                }
            }
            if (family < 0) why = "no graphics+compute+present queue";
            // One that only computes: the hardware's own path for work next to the graphics queue's.
            int asyncFamily = -1;
            for (uint32_t i = 0; i < qCount && asyncFamily < 0; ++i)
                if ((qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) asyncFamily = static_cast<int>(i);

            if (!why.empty()) {
                rejected += std::string(" ") + props.deviceName + " (" + why + ")";
                continue;
            }
            int score = 1;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score = 1000;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score = 100;
            if (score > bestScore) {
                bestScore = score;
                m_physical = pd;
                m_queueFamily = static_cast<uint32_t>(family);
                m_asyncFamily = asyncFamily;
                m_props = props;
                m_core13 = core13;
                m_hasMemoryBudget = HasExtension(exts, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            }
        }
        if (!m_physical) {
            Debug::Warning("RHI/Vulkan") << "No suitable GPU:" << (rejected.empty() ? " none found" : rejected) << "\n";
            return false;
        }
        return true;
    }

    bool CreateDevice()
    {
        VkPhysicalDeviceFeatures supported;
        vkGetPhysicalDeviceFeatures(m_physical, &supported);
        VkPhysicalDeviceVulkan12Features sup12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceFeatures2 sup2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        sup2.pNext = &sup12;
        vkGetPhysicalDeviceFeatures2(m_physical, &sup2);

        VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        f2.features.samplerAnisotropy = supported.samplerAnisotropy;
        f2.features.depthClamp = supported.depthClamp;
        f2.features.imageCubeArray = VK_TRUE;
        f2.features.textureCompressionBC = VK_TRUE;
        f2.features.fragmentStoresAndAtomics = supported.fragmentStoresAndAtomics;
        f2.features.shaderImageGatherExtended = supported.shaderImageGatherExtended;
        f2.features.independentBlend = supported.independentBlend;
        f2.features.shaderStorageImageExtendedFormats = supported.shaderStorageImageExtendedFormats;
        if (!supported.shaderStorageImageExtendedFormats || !sup12.timelineSemaphore) m_asyncFamily = -1;
        m_depthClamp = supported.depthClamp == VK_TRUE;
        m_anisotropy = supported.samplerAnisotropy == VK_TRUE;

        VkPhysicalDeviceVulkan12Features f12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        f12.shaderOutputLayer = sup12.shaderOutputLayer;
        f12.hostQueryReset = sup12.hostQueryReset;
        f12.timelineSemaphore = sup12.timelineSemaphore;
        m_outputLayer = sup12.shaderOutputLayer == VK_TRUE;
        f2.pNext = &f12;

        VkPhysicalDeviceVulkan13Features f13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR };
        if (m_core13) { f13.dynamicRendering = VK_TRUE; f12.pNext = &f13; }
        else { dr.dynamicRendering = VK_TRUE; f12.pNext = &dr; }

        std::vector<const char*> exts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        if (!m_core13) exts.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        if (m_hasMemoryBudget) exts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci[2] = { { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }, { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO } };
        qci[0].queueFamilyIndex = m_queueFamily;
        qci[1].queueFamilyIndex = static_cast<uint32_t>(std::max(m_asyncFamily, 0));
        for (VkDeviceQueueCreateInfo& q : qci) { q.queueCount = 1; q.pQueuePriorities = &priority; }
        VkDeviceCreateInfo ci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        ci.pNext = &f2;
        ci.queueCreateInfoCount = m_asyncFamily >= 0 ? 2 : 1;
        ci.pQueueCreateInfos = qci;
        ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        ci.ppEnabledExtensionNames = exts.data();
        const VkResult r = vkCreateDevice(m_physical, &ci, nullptr, &m_device);
        if (r != VK_SUCCESS) {
            Debug::Warning("RHI/Vulkan") << "vkCreateDevice failed: " << VkResultName(r) << "\n";
            return false;
        }
        volkLoadDevice(m_device);
        vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);
        if (m_asyncFamily >= 0) {
            vkGetDeviceQueue(m_device, static_cast<uint32_t>(m_asyncFamily), 0, &m_asyncQueue);
            VkSemaphoreTypeCreateInfo type{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            sci.pNext = &type;
            VK_CHECK(vkCreateSemaphore(m_device, &sci, nullptr, &m_graphicsTimeline));
            VK_CHECK(vkCreateSemaphore(m_device, &sci, nullptr, &m_asyncTimeline));
        }
        m_cmdBeginRendering = m_core13 ? vkCmdBeginRendering : vkCmdBeginRenderingKHR;
        m_cmdEndRendering = m_core13 ? vkCmdEndRendering : vkCmdEndRenderingKHR;
        if (!m_cmdBeginRendering || !m_cmdEndRendering) {
            Debug::Warning("RHI/Vulkan") << "Dynamic rendering entry points missing\n";
            return false;
        }

        // Device information for the engine.
        m_info.backend = Backend::Vulkan;
        m_info.vendorId = m_props.vendorID;
        m_info.vendor = m_props.vendorID == 0x10DE ? "NVIDIA Corporation" : m_props.vendorID == 0x1002 ? "AMD"
                      : m_props.vendorID == 0x8086 ? "Intel" : "Unknown";
        m_info.renderer = m_props.deviceName;
        m_info.version = "Vulkan " + std::to_string(VK_API_VERSION_MAJOR(m_props.apiVersion)) + "."
            + std::to_string(VK_API_VERSION_MINOR(m_props.apiVersion)) + "." + std::to_string(VK_API_VERSION_PATCH(m_props.apiVersion))
            + " driver " + std::to_string(m_props.driverVersion);
        const VkSampleCountFlags counts = m_props.limits.framebufferColorSampleCounts & m_props.limits.framebufferDepthSampleCounts;
        m_info.maxSamples = (counts & VK_SAMPLE_COUNT_8_BIT) ? 8 : (counts & VK_SAMPLE_COUNT_4_BIT) ? 4 : (counts & VK_SAMPLE_COUNT_2_BIT) ? 2 : 1;
        m_info.maxAnisotropy = m_anisotropy ? m_props.limits.maxSamplerAnisotropy : 1.0f;
        m_info.compute = true;
        m_info.storageFormats = supported.shaderStorageImageExtendedFormats == VK_TRUE;
        m_info.asyncCompute = m_asyncFamily >= 0;
        m_info.layerFromVertexShader = m_outputLayer;
        m_info.layerExtension = m_outputLayer ? "GL_ARB_shader_viewport_layer_array" : "";
        m_info.timestampQueries = m_props.limits.timestampComputeAndGraphics == VK_TRUE;
        m_info.integrated = m_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        m_info.integratedKnown = m_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
                              || m_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        VkPhysicalDeviceMemoryProperties mem;
        vkGetPhysicalDeviceMemoryProperties(m_physical, &mem);
        for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
            if (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                m_info.videoMemoryBytes = std::max<long long>(m_info.videoMemoryBytes, static_cast<long long>(mem.memoryHeaps[i].size));

        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_D32_SFLOAT, &fp);
        m_depthLinear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;

        Debug::Info("RHI/Vulkan") << "Device: " << m_info.renderer << " | " << m_info.version
            << (m_core13 ? " | dynamic rendering (1.3)" : " | VK_KHR_dynamic_rendering")
            << (m_outputLayer ? " | layer from VS" : "") << (m_asyncFamily >= 0 ? " | async compute" : "") << (m_debug ? " | debug" : "") << "\n";
        return true;
    }

    bool CreateAllocator()
    {
        VmaVulkanFunctions funcs{};
        funcs.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
        funcs.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
        VmaAllocatorCreateInfo ci{};
        ci.physicalDevice = m_physical;
        ci.device = m_device;
        ci.instance = m_instance;
        ci.vulkanApiVersion = VK_API_VERSION_1_2;
        ci.pVulkanFunctions = &funcs;
        if (m_hasMemoryBudget) ci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        if (vmaCreateAllocator(&ci, &m_allocator) != VK_SUCCESS) {
            Debug::Warning("RHI/Vulkan") << "vmaCreateAllocator failed\n";
            return false;
        }
        return true;
    }

    void CreateFrames()
    {
        for (Frame& f : m_frames) {
            VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
            pci.queueFamilyIndex = m_queueFamily;
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            VK_CHECK(vkCreateCommandPool(m_device, &pci, nullptr, &f.pool));
            if (m_asyncFamily >= 0) {
                pci.queueFamilyIndex = static_cast<uint32_t>(m_asyncFamily);
                VK_CHECK(vkCreateCommandPool(m_device, &pci, nullptr, &f.asyncPool));
            }
            VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            VK_CHECK(vkCreateFence(m_device, &fci, nullptr, &f.fence));
            VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            VK_CHECK(vkCreateSemaphore(m_device, &sci, nullptr, &f.imageAvailable));
            if (m_info.timestampQueries) {
                VkQueryPoolCreateInfo qci{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
                qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qci.queryCount = kQueriesPerFrame;
                VK_CHECK(vkCreateQueryPool(m_device, &qci, nullptr, &f.queries));
            }
        }
    }

    // ---- Pipeline cache on disk ----------------------------------------------------------------------------------------
    std::filesystem::path PipelineCachePath() const
    {
        const auto dir = UserDataPath::Directory();
        if (dir.empty()) return {};
        char name[64];
        std::snprintf(name, sizeof(name), "vk_pipelines_%08x_%08x.bin", m_props.vendorID, m_props.deviceID);
        return dir / "shader_cache" / name;
    }
    void LoadPipelineCache()
    {
        std::vector<char> data;
        const auto path = PipelineCachePath();
        if (!path.empty()) {
            std::ifstream f(path, std::ios::binary);
            if (f) data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        ci.initialDataSize = data.size();
        ci.pInitialData = data.empty() ? nullptr : data.data();
        if (vkCreatePipelineCache(m_device, &ci, nullptr, &m_pipelineCache) != VK_SUCCESS) {
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            vkCreatePipelineCache(m_device, &ci, nullptr, &m_pipelineCache);
        }
    }
    void SavePipelineCache()
    {
        if (!m_pipelineCache) return;
        size_t size = 0;
        vkGetPipelineCacheData(m_device, m_pipelineCache, &size, nullptr);
        if (size == 0) return;
        std::vector<char> data(size);
        vkGetPipelineCacheData(m_device, m_pipelineCache, &size, data.data());
        const auto path = PipelineCachePath();
        if (path.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(size));
    }

    // ---- Swapchain and back buffer -------------------------------------------------------------------------------------
    bool CreateSwapchain()
    {
        VkSurfaceCapabilitiesKHR caps;
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical, m_surface, &caps));
        uint32_t fmtCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &fmtCount, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &fmtCount, fmts.data());
        // UNORM like GL's default framebuffer: the shaders write display-encoded values themselves.
        VkSurfaceFormatKHR chosen = fmts.empty() ? VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : fmts[0];
        for (const auto& f : fmts)
            if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM)
                && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; break; }

        uint32_t pmCount = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &pmCount, nullptr);
        std::vector<VkPresentModeKHR> modes(pmCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &pmCount, modes.data());
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        if (!m_vsync) {
            for (auto m : modes) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = m;
            for (auto m : modes) if (m == VK_PRESENT_MODE_MAILBOX_KHR && mode != VK_PRESENT_MODE_IMMEDIATE_KHR) mode = m;
        }

        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) {
            extent.width = static_cast<uint32_t>(m_windowW);
            extent.height = static_cast<uint32_t>(m_windowH);
        }
        extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
        if (extent.width == 0 || extent.height == 0) return false;   // minimised: try again later

        uint32_t imageCount = caps.minImageCount + 1;
        if (caps.maxImageCount > 0) imageCount = std::min(imageCount, caps.maxImageCount);

        VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        ci.surface = m_surface;
        ci.minImageCount = imageCount;
        ci.imageFormat = chosen.format;
        ci.imageColorSpace = chosen.colorSpace;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        ci.presentMode = mode;
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = m_swapchain;
        VkSwapchainKHR sc = VK_NULL_HANDLE;
        const VkResult r = vkCreateSwapchainKHR(m_device, &ci, nullptr, &sc);
        if (r != VK_SUCCESS) {
            Debug::Error("RHI/Vulkan") << "vkCreateSwapchainKHR failed: " << VkResultName(r) << "\n";
            return false;
        }
        DestroySwapchainObjects();
        m_swapchain = sc;
        m_swapFormat = chosen.format;
        m_swapExtent = extent;
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(m_device, m_swapchain, &n, nullptr);
        m_swapImages.resize(n);
        vkGetSwapchainImagesKHR(m_device, m_swapchain, &n, m_swapImages.data());
        m_renderFinished.resize(n);
        for (auto& s : m_renderFinished) {
            VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            vkCreateSemaphore(m_device, &sci, nullptr, &s);
        }
        m_swapchainDirty = false;
        return true;
    }
    void DestroySwapchainObjects()
    {
        for (auto s : m_renderFinished) if (s) vkDestroySemaphore(m_device, s, nullptr);
        m_renderFinished.clear();
        if (m_swapchain) vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
        m_swapchain = VK_NULL_HANDLE;
        m_swapImages.clear();
    }

    void CreateBackBuffer()
    {
        TextureDesc c;
        c.format = Format::RGBA8;
        c.width = m_windowW;
        c.height = m_windowH;
        c.sampler = SamplerDesc::NearestClamp();
        c.debugName = "BackBuffer";
        if (!m_backColor) {
            m_backColor = CreateTexture(c).id;
            m_textures.Get(m_backColor)->internal = true;
        } else {
            ReallocateTexture(Texture(m_backColor), c);
        }
    }
    Texture BackBuffer() const override { return Texture(m_backColor); }

    // =================================================================================================================
    // Device interface: frames
    // =================================================================================================================
    const DeviceInfo& Info() const override { return m_info; }

    // The slot's next command buffer of a pool, begun.
    VkCommandBuffer NextCommandBuffer(VkCommandPool pool, std::vector<VkCommandBuffer>& cmds, size_t& used)
    {
        if (used >= cmds.size()) {
            VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            ai.commandPool = pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkCommandBuffer c = VK_NULL_HANDLE;
            VK_CHECK(vkAllocateCommandBuffers(m_device, &ai, &c));
            cmds.push_back(c);
        }
        VkCommandBuffer cmd = cmds[used++];
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
        return cmd;
    }
    // Nothing of the slot is running any more: its command buffers from the first again.
    void RestartCommandBuffers(Frame& f)
    {
        VK_CHECK(vkResetCommandPool(m_device, f.pool, 0));
        if (f.asyncPool) VK_CHECK(vkResetCommandPool(m_device, f.asyncPool, 0));
        f.cmdsUsed = f.asyncCmdsUsed = 0;
        m_cmd = NextCommandBuffer(f.pool, f.cmds, f.cmdsUsed);
        m_cmdOpen = true;
    }

    // ---- Async compute -------------------------------------------------------------------------------------------------
    // A run of async passes is a BATCH: its own command buffer for the compute queue. Around it the graphics work is cut
    // in pieces, submitted as they end:
    //
    //     graphics   | A: what the batch needs |  B: passes that go on meanwhile  | C: the first use of its results... |
    //     compute                              |  the batch  |
    //
    // Two timeline semaphores order them: the batch waits for A, C waits for the batch. The textures both queues use are
    // created shared between them, so no ownership changes hands; the waits carry the memory.

    // Submits the open graphics command buffer, with whatever it had to wait for.
    void SubmitGraphics(VkFence fence, VkSemaphore waitBinary = VK_NULL_HANDLE, VkSemaphore signalBinary = VK_NULL_HANDLE)
    {
        VK_CHECK(vkEndCommandBuffer(m_cmd));
        VkSemaphore waits[2], signals[2];
        uint64_t waitValues[2] = {}, signalValues[2] = {};
        VkPipelineStageFlags waitStages[2];
        uint32_t waitCount = 0, signalCount = 0;
        if (waitBinary) { waits[waitCount] = waitBinary; waitStages[waitCount++] = VK_PIPELINE_STAGE_TRANSFER_BIT; }
        if (m_waitForBatch) {
            waits[waitCount] = m_asyncTimeline;
            waitValues[waitCount] = m_waitForBatch;
            waitStages[waitCount++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            m_waitForBatch = 0;
        }
        if (signalBinary) signals[signalCount++] = signalBinary;
        if (m_graphicsTimeline) { signals[signalCount] = m_graphicsTimeline; signalValues[signalCount++] = ++m_graphicsPiece; }
        VkTimelineSemaphoreSubmitInfo ti{ VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        ti.waitSemaphoreValueCount = waitCount;
        ti.pWaitSemaphoreValues = waitValues;
        ti.signalSemaphoreValueCount = signalCount;
        ti.pSignalSemaphoreValues = signalValues;
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        if (m_graphicsTimeline) si.pNext = &ti;
        si.waitSemaphoreCount = waitCount;
        si.pWaitSemaphores = waits;
        si.pWaitDstStageMask = waitStages;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &m_cmd;
        si.signalSemaphoreCount = signalCount;
        si.pSignalSemaphores = signals;
        if (fence) VK_CHECK(vkResetFences(m_device, 1, &fence));
        const VkResult r = vkQueueSubmit(m_queue, 1, &si, fence);
        if (r != VK_SUCCESS) Debug::Error("RHI/Vulkan") << "vkQueueSubmit failed: " << VkResultName(r) << "\n";
    }
    void CutGraphics()
    {
        SubmitGraphics(VK_NULL_HANDLE);
        Frame& f = m_frames[m_frameIndex];
        m_cmd = NextCommandBuffer(f.pool, f.cmds, f.cmdsUsed);
    }

    // Sends the open batch, if there is one, to the compute queue.
    void SubmitBatch()
    {
        if (!m_asyncCmd) return;
        VK_CHECK(vkEndCommandBuffer(m_asyncCmd));
        VkTimelineSemaphoreSubmitInfo ti{ VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        ti.waitSemaphoreValueCount = ti.signalSemaphoreValueCount = 1;
        ti.pWaitSemaphoreValues = &m_batchAfterPiece;
        ti.pSignalSemaphoreValues = &m_asyncBatch;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.pNext = &ti;
        si.waitSemaphoreCount = si.signalSemaphoreCount = si.commandBufferCount = 1;
        si.pWaitSemaphores = &m_graphicsTimeline;
        si.pWaitDstStageMask = &stage;
        si.pSignalSemaphores = &m_asyncTimeline;
        si.pCommandBuffers = &m_asyncCmd;
        const VkResult r = vkQueueSubmit(m_asyncQueue, 1, &si, VK_NULL_HANDLE);
        if (r != VK_SUCCESS) Debug::Error("RHI/Vulkan") << "vkQueueSubmit (compute) failed: " << VkResultName(r) << "\n";
        m_asyncCmd = VK_NULL_HANDLE;
    }
    // What the graphics queue does from here on comes after every batch so far.
    void JoinAsync()
    {
        if (m_joinedBatch == m_asyncBatch) return;
        SubmitBatch();
        CutGraphics();
        m_waitForBatch = m_joinedBatch = m_asyncBatch;
    }
    bool WrittenByBatch(const VTexture& t) const { return t.asyncWrite > m_joinedBatch; }
    bool UsedByBatch(const VTexture& t) const { return std::max(t.asyncWrite, t.asyncRead) > m_joinedBatch; }

    // Leaves m_cmd on the batch's command buffer until EndComputePass.
    void BeginAsyncPass(const ComputePassDesc& desc)
    {
        // Every texture enters the compute queue ready to be sampled: that queue can't wait for a colour output or a depth
        // test. If one isn't, the batch has to come after a new piece of graphics work that makes it so.
        bool ready = m_asyncCmd != VK_NULL_HANDLE;
        auto each = [&](auto&& fn) {
            for (Texture r : desc.reads) if (VTexture* t = m_textures.Get(r.id)) fn(*t);
            for (Texture w : desc.writes) if (VTexture* t = m_textures.Get(w.id)) fn(*t);
        };
        each([&](VTexture& t) {
            if (!t.desc.asyncCompute) ReportOnce("Async pass '" + std::string(desc.name) + "' uses " + (t.desc.debugName ? t.desc.debugName : "a texture")
                + ", which wasn't created with asyncCompute");
            if (!SampledReady(t)) ready = false;
        });
        if (!ready) {
            SubmitBatch();
            each([&](VTexture& t) { TransitionAll(t, UsageSampled()); });
            FlushBarriers();
            CutGraphics();
            m_batchAfterPiece = m_graphicsPiece;
            Frame& f = m_frames[m_frameIndex];
            m_asyncCmd = NextCommandBuffer(f.asyncPool, f.asyncCmds, f.asyncCmdsUsed);
            ++m_asyncBatch;
        }
        for (Texture r : desc.reads) if (VTexture* t = m_textures.Get(r.id)) t->asyncRead = m_asyncBatch;
        for (Texture w : desc.writes) if (VTexture* t = m_textures.Get(w.id)) t->asyncWrite = m_asyncBatch;
        m_graphicsCmd = m_cmd;
        m_cmd = m_asyncCmd;
        m_onAsync = true;
    }

    void OpenCommandBuffer()
    {
        Frame& f = m_frames[m_frameIndex];
        RestartCommandBuffers(f);
        f.serial = m_recordSerial;
        // Frames in order: nothing of this command buffer overlaps the previous one's work (a compute pass writing a
        // buffer the last frame's fragments may still read, attachments reused).
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(m_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        if (f.queries && f.queriesNeedReset) {
            vkCmdResetQueryPool(m_cmd, f.queries, 0, kQueriesPerFrame);
            f.queriesNeedReset = false;
            f.queryCount = 0;
        }
    }

    // Submits the open command buffer of this slot (optionally presenting) and moves to the next slot.
    void SubmitFrame(bool present, uint32_t imageIndex, bool acquired)
    {
        Frame& f = m_frames[m_frameIndex];
        JoinAsync();   // the fence then covers the batches too
        const bool shown = present && acquired;
        SubmitGraphics(f.fence, shown ? f.imageAvailable : VK_NULL_HANDLE, shown ? m_renderFinished[imageIndex] : VK_NULL_HANDLE);
        f.submitted = true;
        m_cmdOpen = false;
        ++m_recordSerial;

        if (present && acquired) {
            VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &m_renderFinished[imageIndex];
            pi.swapchainCount = 1;
            pi.pSwapchains = &m_swapchain;
            pi.pImageIndices = &imageIndex;
            const VkResult pr = vkQueuePresentKHR(m_queue, &pi);
            if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) m_swapchainDirty = true;
        }
        m_frameIndex = (m_frameIndex + 1) % kFrames;
    }

    // Waits for the slot's previous submission and recycles what it used.
    void RecycleFrame(Frame& f)
    {
        if (f.submitted) {
            vkWaitForFences(m_device, 1, &f.fence, VK_TRUE, UINT64_MAX);
            f.submitted = false;
            m_completedSerial = std::max(m_completedSerial, f.serial);
        }
        // Timestamps of that frame, before the pool is reset.
        if (f.queries && f.queryCount > 0) {
            std::vector<uint64_t> results(f.queryCount);
            if (vkGetQueryPoolResults(m_device, f.queries, 0, f.queryCount, results.size() * 8, results.data(), 8,
                    VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                for (const auto& [id, idx] : f.queryUses)
                    if (VQuery* q = m_queries.Get(id)) {
                        q->ns = static_cast<uint64_t>(static_cast<double>(results[idx]) * m_props.limits.timestampPeriod);
                        q->ready = true;
                    }
            }
        }
        f.queryUses.clear();
        f.queryCount = 0;
        f.queriesNeedReset = true;
        for (VkDescriptorPool p : f.descPools) vkResetDescriptorPool(m_device, p, 0);
        f.descPool = 0;
        f.transientChunk = 0; f.transientOffset = 0;
        f.stagingChunk = 0; f.stagingOffset = 0;
        for (Chunk& c : f.dedicatedStaging) vmaDestroyBuffer(m_allocator, c.buffer, c.alloc);
        f.dedicatedStaging.clear();
        CollectGarbage();
    }

    void BeginFrame() override
    {
        if (m_cmdOpen) return;
        RecycleFrame(m_frames[m_frameIndex]);
        OpenCommandBuffer();
    }

    void Present() override
    {
        CheckNoPass("Present");
        if (!m_cmdOpen) BeginFrame();
        if (m_swapchainDirty) RecreateSwapchain();
        uint32_t imageIndex = 0;
        bool acquired = false;
        if (m_swapchain) {
            Frame& f = m_frames[m_frameIndex];
            const VkResult r = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX, f.imageAvailable, VK_NULL_HANDLE, &imageIndex);
            if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
                acquired = true;
                if (r == VK_SUBOPTIMAL_KHR) m_swapchainDirty = true;
            } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
                m_swapchainDirty = true;
            }
        }
        if (acquired) {
            // Back buffer (GL orientation: row 0 = bottom) -> swapchain image (row 0 = top): a vertically flipped blit.
            VTexture* bb = m_textures.Get(m_backColor);
            TransitionAll(*bb, UsageTransferSrc());
            FlushBarriers();
            VkImage dst = m_swapImages[imageIndex];
            ImageBarrier(dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.srcOffsets[0] = { 0, 0, 0 };
            blit.srcOffsets[1] = { bb->desc.width, bb->desc.height, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.dstOffsets[0] = { 0, static_cast<int32_t>(m_swapExtent.height), 0 };
            blit.dstOffsets[1] = { static_cast<int32_t>(m_swapExtent.width), 0, 1 };
            vkCmdBlitImage(m_cmd, bb->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1, &blit, VK_FILTER_NEAREST);
            ImageBarrier(dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        }
        SubmitFrame(true, imageIndex, acquired);
    }

    void EndFrame() override
    {
        if (!m_cmdOpen) return;
        CheckNoPass("EndFrame");
        SubmitFrame(false, 0, false);
    }

    void SetVSync(bool enabled) override
    {
        if (enabled == m_vsync) return;
        m_vsync = enabled;
        m_swapchainDirty = true;
    }

    void OnWindowResized(int width, int height) override
    {
        if (width <= 0 || height <= 0) return;
        if (width == m_windowW && height == m_windowH) return;
        m_windowW = width;
        m_windowH = height;
        CheckNoPass("OnWindowResized");
        CreateBackBuffer();
        m_swapchainDirty = true;
    }

    void RecreateSwapchain()
    {
        vkDeviceWaitIdle(m_device);
        int w = 0, h = 0;
        glfwGetFramebufferSize(m_window, &w, &h);
        if (w <= 0 || h <= 0) return;
        CreateSwapchain();
    }

    // Submits what was recorded, waits for it, and opens a new command buffer (same slot: its pools stay as they are).
    void FlushAndWait()
    {
        CheckNoPass("A synchronous read");
        Frame& f = m_frames[m_frameIndex];
        JoinAsync();
        SubmitGraphics(f.fence);
        vkWaitForFences(m_device, 1, &f.fence, VK_TRUE, UINT64_MAX);
        m_completedSerial = std::max(m_completedSerial, m_recordSerial);
        ++m_recordSerial;
        // The timestamps written so far stay where they are (results read when the slot is recycled).
        m_cmdOpen = false;
        RestartCommandBuffers(f);
        f.serial = m_recordSerial;
        f.submitted = false;
        CollectGarbage();
    }

    void Finish() override
    {
        if (m_cmdOpen) FlushAndWait();
        vkDeviceWaitIdle(m_device);
        m_completedSerial = m_recordSerial - 1;
        CollectGarbage();
    }

    // =================================================================================================================
    // Deferred destruction
    // =================================================================================================================
    void Defer(std::function<void()> fn) { m_garbage.push_back({ m_recordSerial, std::move(fn) }); }
    void CollectGarbage()
    {
        size_t keep = 0;
        for (size_t i = 0; i < m_garbage.size(); ++i) {
            if (m_garbage[i].serial <= m_completedSerial) m_garbage[i].fn();
            else m_garbage[keep++] = std::move(m_garbage[i]);
        }
        m_garbage.resize(keep);
    }

    // =================================================================================================================
    // Barriers
    // =================================================================================================================
    void ImageBarrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                      VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
    {
        VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        b.srcAccessMask = srcAccess;
        b.dstAccessMask = dstAccess;
        vkCmdPipelineBarrier(m_cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    std::vector<VkImageMemoryBarrier> m_pendingImageBarriers;
    VkPipelineStageFlags m_pendingSrc = 0, m_pendingDst = 0;

    // Queues the barriers that make [mip0, mip0 + mipCount) x [layer0, layer0 + layerCount) of `t` ready for `u`.
    // discard: the old contents aren't needed. FlushBarriers emits them (outside rendering).
    void Transition(VTexture& t, uint32_t mip0, uint32_t mipCount, uint32_t layer0, uint32_t layerCount, const Usage& u, bool discard = false)
    {
        // Callers name a 3D texture's slices as layers, but it is a single subresource per mip.
        if (t.desc.type == TextureType::Tex3D) { layer0 = 0; layerCount = 1; }
        const bool sampled = u.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !u.write;
        const bool whole = mip0 == 0 && layer0 == 0 && mipCount == t.mips && layerCount == t.layers;
        if (!m_onAsync && WrittenByBatch(t)) JoinAsync();
        if (sampled && whole && t.allSampled) return;
        if (!m_onAsync && UsedByBatch(t)) JoinAsync();   // it is about to change under the batch
        t.allSampled = sampled && whole;

        auto same = [](const SubState& a, const SubState& b) {
            return a.layout == b.layout && a.pendingWrite == b.pendingWrite && a.writeStage == b.writeStage && a.writeAccess == b.writeAccess;
        };
        auto queue = [&](const SubState& s, uint32_t mip, uint32_t mips, uint32_t layer, uint32_t layers) {
            if (s.layout == u.layout && !s.pendingWrite && !u.write) return;
            VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b.oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : s.layout;
            b.newLayout = u.layout;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = t.image;
            b.subresourceRange = { t.aspect, mip, mips, layer, layers };
            b.srcAccessMask = s.pendingWrite ? s.writeAccess : 0;
            b.dstAccessMask = u.access;
            m_pendingImageBarriers.push_back(b);
            m_pendingSrc |= s.pendingWrite ? s.writeStage : StagesOf(s.layout);
            m_pendingDst |= u.stage;
        };

        // Usually the whole range is in one state: one barrier, however many layers (the point shadow array has 96).
        const SubState first = t.state[layer0 * t.mips + mip0];
        bool uniform = true;
        for (uint32_t l = layer0; l < layer0 + layerCount && uniform; ++l)
            for (uint32_t m = mip0; m < mip0 + mipCount && uniform; ++m) uniform = same(t.state[l * t.mips + m], first);
        if (uniform) {
            queue(first, mip0, mipCount, layer0, layerCount);
        } else {
            for (uint32_t l = layer0; l < layer0 + layerCount; ++l)
                for (uint32_t m = mip0; m < mip0 + mipCount;) {
                    const SubState& s = t.state[l * t.mips + m];
                    uint32_t e = m + 1;
                    while (e < mip0 + mipCount && same(t.state[l * t.mips + e], s)) ++e;
                    queue(s, m, e - m, l, 1);
                    m = e;
                }
        }
        SubState now;
        now.layout = u.layout;
        now.pendingWrite = u.write;
        now.writeStage = u.write ? u.stage : 0;
        now.writeAccess = u.write ? (u.access & (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
            | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)) : 0;
        for (uint32_t l = layer0; l < layer0 + layerCount; ++l)
            for (uint32_t m = mip0; m < mip0 + mipCount; ++m) t.state[l * t.mips + m] = now;
    }
    void TransitionAll(VTexture& t, const Usage& u) { Transition(t, 0, t.mips, 0, t.layers, u); }

    // Every subresource ready to be sampled, with nothing pending?
    static bool SampledReady(VTexture& t)
    {
        if (t.allSampled) return true;
        for (const SubState& s : t.state)
            if (s.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || s.pendingWrite) return false;
        t.allSampled = true;
        return true;
    }

    void FlushBarriers()
    {
        if (m_pendingImageBarriers.empty()) return;
        if (m_onAsync) {
            // The stages of the graphics queue mean nothing here, and its work was waited for already.
            m_pendingSrc &= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
            m_pendingDst &= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        vkCmdPipelineBarrier(m_cmd, m_pendingSrc ? m_pendingSrc : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            m_pendingDst ? m_pendingDst : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
            static_cast<uint32_t>(m_pendingImageBarriers.size()), m_pendingImageBarriers.data());
        m_pendingImageBarriers.clear();
        m_pendingSrc = m_pendingDst = 0;
    }

    // A transfer-written buffer range is read by anything after it; anything before it that read the buffer is done
    // (the barrier before the copy).
    void BufferTransferBarrier(VkBuffer buf, bool before)
    {
        VkBufferMemoryBarrier b{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = buf;
        b.offset = 0;
        b.size = VK_WHOLE_SIZE;
        if (before) {
            b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT
                            | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(m_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &b, 0, nullptr);
        } else {
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT
                            | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(m_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 1, &b, 0, nullptr);
        }
    }

    // =================================================================================================================
    // Upload memory
    // =================================================================================================================
    // Buffers always belong to both queues: unlike an image, sharing one costs nothing.
    void ShareBuffer(VkBufferCreateInfo& bi, const uint32_t (&families)[2]) const
    {
        if (m_asyncFamily < 0) return;
        bi.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bi.queueFamilyIndexCount = 2;
        bi.pQueueFamilyIndices = families;
    }
    Chunk NewChunk(VkDeviceSize size, VkBufferUsageFlags usage)
    {
        Chunk c;
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = size;
        bi.usage = usage;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        VK_CHECK(vmaCreateBuffer(m_allocator, &bi, &ai, &c.buffer, &c.alloc, &info));
        c.mapped = static_cast<uint8_t*>(info.pMappedData);
        c.size = size;
        return c;
    }

    // `size` bytes of this frame's staging memory: buffer, offset and where to write them.
    struct Staging { VkBuffer buffer; VkDeviceSize offset; uint8_t* ptr; };
    Staging AllocStaging(VkDeviceSize size)
    {
        Frame& f = m_frames[m_frameIndex];
        size = (size + 15) & ~VkDeviceSize(15);
        if (size > kStagingChunk / 2) {
            Chunk c = NewChunk(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            f.dedicatedStaging.push_back(c);
            return { c.buffer, 0, c.mapped };
        }
        if (f.stagingChunk < f.staging.size() && f.stagingOffset + size > f.staging[f.stagingChunk].size) {
            ++f.stagingChunk;
            f.stagingOffset = 0;
        }
        if (f.stagingChunk >= f.staging.size()) f.staging.push_back(NewChunk(kStagingChunk, VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
        Chunk& c = f.staging[f.stagingChunk];
        const Staging s{ c.buffer, f.stagingOffset, c.mapped + f.stagingOffset };
        f.stagingOffset += size;
        return s;
    }

    // Memory for this frame's AllocTransient: host-visible chunks written from the start again once the GPU is done with
    // the slot.
    BufferSlice AllocTransient(const void* data, size_t size) override
    {
        Frame& f = m_frames[m_frameIndex];
        const size_t bytes = std::max<size_t>((size + 15) & ~size_t(15), 16);
        // kMaxConstantsSize of slack: the constants' descriptors always cover that much from their offset.
        while (f.transientChunk < f.transient.size()
               && f.transientOffset + bytes + kMaxConstantsSize > m_buffers.Get(f.transient[f.transientChunk])->size) {
            ++f.transientChunk;
            f.transientOffset = 0;
        }
        if (f.transientChunk >= f.transient.size()) {
            VBuffer b;
            b.alive = true;
            b.size = std::max(kTransientChunk, bytes + kMaxConstantsSize);
            VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            bi.size = b.size;
            bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
                     | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            const uint32_t families[2] = { m_queueFamily, static_cast<uint32_t>(std::max(m_asyncFamily, 0)) };
            ShareBuffer(bi, families);
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            VmaAllocationInfo info{};
            VK_CHECK(vmaCreateBuffer(m_allocator, &bi, &ai, &b.buffer, &b.alloc, &info));
            b.mapped = static_cast<uint8_t*>(info.pMappedData);
            if (!b.mapped) return {};
            f.transient.push_back(m_buffers.Add(std::move(b)));
            f.transientChunk = f.transient.size() - 1;
            f.transientOffset = 0;
        }
        const uint32_t id = f.transient[f.transientChunk];
        if (data && size > 0) std::memcpy(m_buffers.Get(id)->mapped + f.transientOffset, data, size);
        const BufferSlice s(Buffer(id), f.transientOffset, bytes);
        f.transientOffset = (f.transientOffset + bytes + kTransientAlign - 1) & ~(kTransientAlign - 1);
        return s;
    }

    // =================================================================================================================
    // Textures
    // =================================================================================================================
    static VkImageViewType ViewTypeOf(TextureType t)
    {
        switch (t) {
        case TextureType::Tex2DArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case TextureType::Cube:       return VK_IMAGE_VIEW_TYPE_CUBE;
        case TextureType::CubeArray:  return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        case TextureType::Tex3D:      return VK_IMAGE_VIEW_TYPE_3D;
        default:                      return VK_IMAGE_VIEW_TYPE_2D;
        }
    }

    VkImageView MakeView(const VTexture& t, VkImageViewType type, uint32_t mip0, uint32_t mipCount, uint32_t layer0, uint32_t layerCount,
                         VkImageAspectFlags aspect)
    {
        VkImageViewCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        ci.image = t.image;
        ci.viewType = type;
        ci.format = t.format;
        ci.subresourceRange = { aspect, mip0, mipCount, layer0, layerCount };
        VkImageView v = VK_NULL_HANDLE;
        VK_CHECK(vkCreateImageView(m_device, &ci, nullptr, &v));
        return v;
    }

    void BuildSampledView(VTexture& t)
    {
        const uint32_t base = static_cast<uint32_t>(std::clamp(t.baseMip, 0, static_cast<int>(t.mips) - 1));
        const uint32_t last = static_cast<uint32_t>(std::clamp(t.maxMip, static_cast<int>(base), static_cast<int>(t.mips) - 1));
        // Depth/stencil images are sampled through their depth aspect.
        const VkImageAspectFlags aspect = IsDepthVk(t.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        t.sampledView = MakeView(t, t.viewType, base, last - base + 1, 0, t.layers, aspect);
    }

    bool AllocateImage(VTexture& t, const TextureDesc& desc)
    {
        t.desc = desc;
        t.desc.mips = std::max(1, desc.mips);
        t.format = StorageFormat(desc, t.rgbExpand);
        t.aspect = IsDepthVk(t.format) ? (VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencilVk(t.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                                        : VK_IMAGE_ASPECT_COLOR_BIT;
        t.mips = static_cast<uint32_t>(t.desc.mips);
        t.samples = desc.type == TextureType::Tex2DMS ? static_cast<VkSampleCountFlagBits>(std::max(1, desc.samples)) : VK_SAMPLE_COUNT_1_BIT;
        t.layers = desc.type == TextureType::Cube ? 6
                 : (desc.type == TextureType::Tex2DArray || desc.type == TextureType::CubeArray) ? static_cast<uint32_t>(std::max(1, desc.depth)) : 1;
        t.viewType = ViewTypeOf(desc.type);
        t.baseMip = 0;
        t.maxMip = static_cast<int>(t.mips) - 1;

        VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ci.imageType = desc.type == TextureType::Tex3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ci.format = t.format;
        ci.extent = { static_cast<uint32_t>(std::max(1, desc.width)), static_cast<uint32_t>(std::max(1, desc.height)),
                      desc.type == TextureType::Tex3D ? static_cast<uint32_t>(std::max(1, desc.depth)) : 1u };
        ci.mipLevels = t.mips;
        ci.arrayLayers = t.layers;
        ci.samples = t.samples;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!IsBlockVk(t.format)) {
            ci.usage |= IsDepthVk(t.format) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            if (desc.storage) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        if (desc.type == TextureType::Cube || desc.type == TextureType::CubeArray) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        const uint32_t families[2] = { m_queueFamily, static_cast<uint32_t>(std::max(m_asyncFamily, 0)) };
        if (desc.asyncCompute && m_asyncFamily >= 0) {
            ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ci.queueFamilyIndexCount = 2;
            ci.pQueueFamilyIndices = families;
        }
        t.asyncRead = t.asyncWrite = 0;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        // Big render targets get their own allocation (drivers like that for compression; and they are freed whole).
        if (static_cast<long long>(desc.width) * desc.height >= 1024LL * 1024 && !IsBlockVk(t.format))
            ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        const VkResult r = vmaCreateImage(m_allocator, &ci, &ai, &t.image, &t.alloc, nullptr);
        if (r != VK_SUCCESS) {
            Debug::Error("RHI/Vulkan") << "vmaCreateImage " << desc.width << "x" << desc.height << " failed: " << VkResultName(r)
                << " (" << (desc.debugName ? desc.debugName : "texture") << ")\n";
            return false;
        }
        t.state.assign(static_cast<size_t>(t.mips) * t.layers, SubState{});
        t.allSampled = false;
        BuildSampledView(t);
        if (m_debug && desc.debugName && vkSetDebugUtilsObjectNameEXT) {
            VkDebugUtilsObjectNameInfoEXT ni{ VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT };
            ni.objectType = VK_OBJECT_TYPE_IMAGE;
            ni.objectHandle = reinterpret_cast<uint64_t>(t.image);
            ni.pObjectName = desc.debugName;
            vkSetDebugUtilsObjectNameEXT(m_device, &ni);
        }
        return true;
    }

    void ReleaseImage(VTexture& t)
    {
        VkImage image = t.image;
        VmaAllocation alloc = t.alloc;
        std::vector<VkImageView> views;
        if (t.sampledView) views.push_back(t.sampledView);
        for (auto& [k, v] : t.views) views.push_back(v);
        VmaAllocator allocator = m_allocator;
        VkDevice device = m_device;
        Defer([=]() {
            for (VkImageView v : views) vkDestroyImageView(device, v, nullptr);
            if (image) vmaDestroyImage(allocator, image, alloc);
        });
        t.image = VK_NULL_HANDLE;
        t.alloc = nullptr;
        t.sampledView = VK_NULL_HANDLE;
        t.views.clear();
    }

    Texture CreateTexture(const TextureDesc& desc) override
    {
        VTexture t;
        t.alive = true;
        if (!AllocateImage(t, desc)) return {};
        return Texture(m_textures.Add(std::move(t)));
    }

    void ReallocateTexture(Texture tex, const TextureDesc& desc) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t) return;
        LeaveRendering("ReallocateTexture");
        ReleaseImage(*t);
        AllocateImage(*t, desc);
    }

    void DestroyTexture(Texture tex) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t || t->internal) return;
        ReleaseImage(*t);
        m_textures.Remove(tex.id);
    }

    const TextureDesc* GetTextureDesc(Texture tex) const override
    {
        auto* self = const_cast<VulkanDevice*>(this);
        VTexture* t = self->m_textures.Get(tex.id);
        return t ? &t->desc : nullptr;
    }

    // Copies `bytes` of tightly packed rows into the texture region (transfer, outside rendering).
    void CopyToImage(VTexture& t, int mip, int layer, int x, int y, int w, int h, const void* data, size_t bytes)
    {
        LeaveRendering("A texture upload");
        Staging s = AllocStaging(bytes);
        std::memcpy(s.ptr, data, bytes);
        Transition(t, static_cast<uint32_t>(mip), 1, static_cast<uint32_t>(layer), 1, UsageTransferDst());
        FlushBarriers();
        VkBufferImageCopy c{};
        c.bufferOffset = s.offset;
        c.imageSubresource = { static_cast<VkImageAspectFlags>(IsDepthVk(t.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT),
                               static_cast<uint32_t>(mip), t.desc.type == TextureType::Tex3D ? 0u : static_cast<uint32_t>(layer), 1 };
        c.imageOffset = { x, y, t.desc.type == TextureType::Tex3D ? layer : 0 };
        c.imageExtent = { static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1 };
        vkCmdCopyBufferToImage(m_cmd, s.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        Transition(t, static_cast<uint32_t>(mip), 1, static_cast<uint32_t>(layer), 1, UsageSampled());
        FlushBarriers();
    }

    void UploadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height,
                       PixelFormat format, const void* data) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t || !data || width <= 0 || height <= 0) return;
        const size_t texels = static_cast<size_t>(width) * height;
        PixelFormat native;
        if (NativePixelFormat(t->format, native) && native == format) {
            CopyToImage(*t, mip, layer, x, y, width, height, data, texels * PixelSize(format));
            return;
        }
        if (!NativePixelFormat(t->format, native)) {
            Debug::Error("RHI/Vulkan") << "UploadTexture: no conversion into this texture's format\n";
            return;
        }
        // Converted through float4 (RGB -> RGBA, float -> half...).
        std::vector<uint8_t> conv(texels * PixelSize(native));
        const size_t inSize = PixelSize(format), outSize = PixelSize(native);
        const uint8_t* src = static_cast<const uint8_t*>(data);
        float px[4];
        for (size_t i = 0; i < texels; ++i) {
            DecodePixel(format, src + i * inSize, px);
            EncodePixel(native, px, conv.data() + i * outSize);
        }
        CopyToImage(*t, mip, layer, x, y, width, height, conv.data(), conv.size());
    }

    void UploadCompressedTexture(Texture tex, int mip, int layer, int width, int height, const void* data, size_t bytes) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t || !data) return;
        if (!IsBlockVk(t->format)) {
            Debug::Error("RHI/Vulkan") << "UploadCompressedTexture into an uncompressed texture\n";
            return;
        }
        CopyToImage(*t, mip, layer, 0, 0, width, height, data, bytes);
    }

    void GenerateMips(Texture tex) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t || t->mips < 2 || IsBlockVk(t->format)) return;
        LeaveRendering("GenerateMips");
        const VkFilter filter = IsDepthVk(t->format) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        for (uint32_t m = 1; m < t->mips; ++m) {
            Transition(*t, m - 1, 1, 0, t->layers, UsageTransferSrc());
            Transition(*t, m, 1, 0, t->layers, UsageTransferDst());
            FlushBarriers();
            VkImageBlit b{};
            b.srcSubresource = { t->aspect, m - 1, 0, t->layers };
            b.srcOffsets[1] = { std::max(1, t->desc.width >> (m - 1)), std::max(1, t->desc.height >> (m - 1)), 1 };
            b.dstSubresource = { t->aspect, m, 0, t->layers };
            b.dstOffsets[1] = { std::max(1, t->desc.width >> m), std::max(1, t->desc.height >> m), 1 };
            vkCmdBlitImage(m_cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1, &b, filter);
        }
        TransitionAll(*t, UsageSampled());
        FlushBarriers();
    }

    // Copies one level/layer region into a new host-visible buffer (outside rendering); the caller owns the buffer.
    bool CopyImageToBuffer(VTexture& t, int mip, int layer, int layerCount, int x, int y, int w, int h, Chunk& out)
    {
        if (t.samples != VK_SAMPLE_COUNT_1_BIT || IsBlockVk(t.format)) return false;
        LeaveRendering("A texture read");
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * TexelSize(t.format) * layerCount;
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = std::max<VkDeviceSize>(bytes, 16);
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(m_allocator, &bi, &ai, &out.buffer, &out.alloc, &info) != VK_SUCCESS) return false;
        out.mapped = static_cast<uint8_t*>(info.pMappedData);
        out.size = bytes;
        Transition(t, static_cast<uint32_t>(mip), 1, static_cast<uint32_t>(layer), static_cast<uint32_t>(layerCount), UsageTransferSrc());
        FlushBarriers();
        VkBufferImageCopy c{};
        c.imageSubresource = { static_cast<VkImageAspectFlags>(IsDepthVk(t.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT),
                               static_cast<uint32_t>(mip), static_cast<uint32_t>(layer), static_cast<uint32_t>(layerCount) };
        c.imageOffset = { x, y, 0 };
        c.imageExtent = { static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1 };
        vkCmdCopyImageToBuffer(m_cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &c);
        Transition(t, static_cast<uint32_t>(mip), 1, static_cast<uint32_t>(layer), static_cast<uint32_t>(layerCount), UsageSampled());
        FlushBarriers();
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(m_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        return true;
    }

    // Storage-format texels -> `format`.
    static void ConvertOut(VkFormat src, const uint8_t* in, size_t texels, PixelFormat format, uint8_t* out)
    {
        PixelFormat native;
        if (NativePixelFormat(src, native) && native == format) {
            std::memcpy(out, in, texels * PixelSize(format));
            return;
        }
        const bool bgra = src == VK_FORMAT_B8G8R8A8_UNORM || src == VK_FORMAT_B8G8R8A8_SRGB;
        if (!bgra && !NativePixelFormat(src, native)) return;
        const size_t inSize = bgra ? 4 : PixelSize(native), outSize = PixelSize(format);
        float px[4];
        for (size_t i = 0; i < texels; ++i) {
            if (bgra) {
                const uint8_t* p = in + i * 4;
                const uint8_t rgba[4] = { p[2], p[1], p[0], p[3] };
                DecodePixel(PixelFormat::RGBA8, rgba, px);
            } else {
                DecodePixel(native, in + i * inSize, px);
            }
            EncodePixel(format, px, out + i * outSize);
        }
    }

    bool ReadTexture(Texture tex, int mip, int layer, int x, int y, int width, int height, PixelFormat format, void* out) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t) return false;
        Chunk buf;
        if (!CopyImageToBuffer(*t, mip, layer, 1, x, y, width, height, buf)) return false;
        FlushAndWait();
        vmaInvalidateAllocation(m_allocator, buf.alloc, 0, VK_WHOLE_SIZE);
        ConvertOut(t->format, buf.mapped, static_cast<size_t>(width) * height, format, static_cast<uint8_t*>(out));
        vmaDestroyBuffer(m_allocator, buf.buffer, buf.alloc);
        return true;
    }

    Readback RequestReadTexture(Texture tex, int mip, int firstLayer, int layerCount, PixelFormat format) override
    {
        VTexture* t = m_textures.Get(tex.id);
        if (!t) return {};
        const int w = std::max(1, t->desc.width >> mip), h = std::max(1, t->desc.height >> mip);
        Chunk buf;
        if (!CopyImageToBuffer(*t, mip, firstLayer, layerCount, 0, 0, w, h, buf)) return {};
        VReadback rb;
        rb.alive = true;
        rb.buffer = buf.buffer;
        rb.alloc = buf.alloc;
        rb.serial = m_recordSerial;
        rb.format = t->format;
        rb.want = format;
        rb.w = w; rb.h = h; rb.layers = layerCount;
        return Readback(m_readbacks.Add(std::move(rb)));
    }

    bool FinishReadback(Readback handle, std::vector<uint8_t>& out, bool wait) override
    {
        VReadback* rb = m_readbacks.Get(handle.id);
        if (!rb) return false;
        if (rb->serial > m_completedSerial) {
            // Its frame may have been submitted already: is the fence of that slot done?
            for (Frame& f : m_frames)
                if (f.submitted && f.serial >= rb->serial && vkGetFenceStatus(m_device, f.fence) == VK_SUCCESS)
                    m_completedSerial = std::max(m_completedSerial, f.serial);
        }
        if (rb->serial > m_completedSerial) {
            if (!wait) return false;
            if (rb->serial == m_recordSerial) FlushAndWait();
            else for (Frame& f : m_frames) if (f.submitted && f.serial >= rb->serial) RecycleWait(f);
        }
        const size_t texels = static_cast<size_t>(rb->w) * rb->h * rb->layers;
        out.resize(texels * PixelSize(rb->want));
        vmaInvalidateAllocation(m_allocator, rb->alloc, 0, VK_WHOLE_SIZE);
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(m_allocator, rb->alloc, &info);
        ConvertOut(rb->format, static_cast<const uint8_t*>(info.pMappedData), texels, rb->want, out.data());
        CancelReadback(handle);
        return true;
    }

    void RecycleWait(Frame& f)
    {
        vkWaitForFences(m_device, 1, &f.fence, VK_TRUE, UINT64_MAX);
        m_completedSerial = std::max(m_completedSerial, f.serial);
    }

    void CancelReadback(Readback handle) override
    {
        VReadback* rb = m_readbacks.Get(handle.id);
        if (!rb) return;
        VkBuffer b = rb->buffer;
        VmaAllocation a = rb->alloc;
        VmaAllocator allocator = m_allocator;
        Defer([=]() { vmaDestroyBuffer(allocator, b, a); });
        m_readbacks.Remove(handle.id);
    }

    // ---- Samplers ------------------------------------------------------------------------------------------------------
    VkSampler GetVkSampler(const SamplerDesc& s, bool depthTexture)
    {
        SamplerDesc d = s;
        if (depthTexture && !m_depthLinear) { d.minFilter = d.magFilter = Filter::Nearest; }
        // Field by field (the struct has padding).
        const uint32_t ints[9] = { static_cast<uint32_t>(d.minFilter), static_cast<uint32_t>(d.magFilter),
            static_cast<uint32_t>(d.mipFilter), static_cast<uint32_t>(d.wrapS), static_cast<uint32_t>(d.wrapT),
            static_cast<uint32_t>(d.wrapR), d.compare ? 1u : 0u, static_cast<uint32_t>(d.compareOp), 0u };
        const float floats[6] = { d.maxAnisotropy, d.lodBias, d.borderColor.r, d.borderColor.g, d.borderColor.b, d.borderColor.a };
        uint64_t key = Fnv(14695981039346656037ull, ints, sizeof(ints));
        key = Fnv(key, floats, sizeof(floats));
        auto it = m_samplerCache.find(key);
        if (it != m_samplerCache.end()) return it->second;
        VkSamplerCreateInfo ci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        ci.magFilter = ToVk(d.magFilter);
        ci.minFilter = ToVk(d.minFilter);
        ci.mipmapMode = d.mipFilter == MipFilter::Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = ToVk(d.wrapS);
        ci.addressModeV = ToVk(d.wrapT);
        ci.addressModeW = ToVk(d.wrapR);
        ci.mipLodBias = d.lodBias;
        ci.anisotropyEnable = (m_anisotropy && d.maxAnisotropy > 1.0f) ? VK_TRUE : VK_FALSE;
        ci.maxAnisotropy = std::min(d.maxAnisotropy, m_props.limits.maxSamplerAnisotropy);
        ci.compareEnable = d.compare ? VK_TRUE : VK_FALSE;
        ci.compareOp = ToVk(d.compareOp);
        ci.minLod = 0.0f;
        // GL without mipmapping samples level 0 only.
        ci.maxLod = d.mipFilter == MipFilter::None ? 0.0f : VK_LOD_CLAMP_NONE;
        const bool white = d.borderColor.r > 0.5f, opaque = d.borderColor.a > 0.5f;
        ci.borderColor = white ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : opaque ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                       : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler sampler = VK_NULL_HANDLE;
        VK_CHECK(vkCreateSampler(m_device, &ci, nullptr, &sampler));
        m_samplerCache[key] = sampler;
        return sampler;
    }

    Sampler CreateSampler(const SamplerDesc& desc) override
    {
        VSampler s;
        s.alive = true;
        s.desc = desc;
        return Sampler(m_samplers.Add(std::move(s)));
    }
    void DestroySampler(Sampler s) override
    {
        m_samplers.Remove(s.id);
    }
    // =================================================================================================================
    // Buffers (device-local; what the CPU writes per frame is AllocTransient's)
    // =================================================================================================================
    Buffer CreateBuffer(size_t size, uint32_t, BufferMemory, const void* data, const char* debugName) override
    {
        VBuffer b;
        b.alive = true;
        b.size = std::max<size_t>((size + 3) & ~size_t(3), 16);
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = b.size;
        // Every usage: they cost nothing on the GPUs this runs on, and RHI usage is only a hint.
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                 | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        const uint32_t families[2] = { m_queueFamily, static_cast<uint32_t>(std::max(m_asyncFamily, 0)) };
        ShareBuffer(bi, families);
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        const VkResult r = vmaCreateBuffer(m_allocator, &bi, &ai, &b.buffer, &b.alloc, nullptr);
        if (r != VK_SUCCESS) {
            Debug::Error("RHI/Vulkan") << "vmaCreateBuffer " << size << " bytes failed: " << VkResultName(r) << " ("
                << (debugName ? debugName : "buffer") << ")\n";
            return {};
        }
        const Buffer handle(m_buffers.Add(std::move(b)));
        if (data) {
            UpdateBuffer(handle, 0, size, data);
        } else {
            LeaveRendering("CreateBuffer");
            vkCmdFillBuffer(m_cmd, m_buffers.Get(handle.id)->buffer, 0, VK_WHOLE_SIZE, 0);
            BufferTransferBarrier(m_buffers.Get(handle.id)->buffer, false);
        }
        return handle;
    }
    void UpdateBuffer(Buffer buf, size_t offset, size_t size, const void* data) override
    {
        VBuffer* b = m_buffers.Get(buf.id);
        if (!b || size == 0 || !data || offset >= b->size) return;
        size = std::min(size, b->size - offset);
        LeaveRendering("UpdateBuffer");
        Staging s = AllocStaging(size);
        std::memcpy(s.ptr, data, size);
        BufferTransferBarrier(b->buffer, true);
        VkBufferCopy c{ s.offset, offset, size };
        vkCmdCopyBuffer(m_cmd, s.buffer, b->buffer, 1, &c);
        BufferTransferBarrier(b->buffer, false);
    }
    void DestroyBuffer(Buffer buf) override
    {
        VBuffer* b = m_buffers.Get(buf.id);
        if (!b || b->mapped) return;
        VkBuffer buffer = b->buffer;
        VmaAllocation alloc = b->alloc;
        VmaAllocator allocator = m_allocator;
        Defer([=]() { vmaDestroyBuffer(allocator, buffer, alloc); });
        m_buffers.Remove(buf.id);
    }

    // =================================================================================================================
    // Image views of targets and storage images
    // =================================================================================================================
    // One level: a single layer (2D), or every layer (2D array, layered rendering).
    VkImageView AttachmentView(VTexture& t, int mip, int layer)
    {
        const bool all = layer == kAllLayers;
        const uint64_t key = (static_cast<uint64_t>(mip) << 32) | (all ? 0xFFFFFFFFull : static_cast<uint32_t>(layer));
        auto it = t.views.find(key);
        if (it != t.views.end()) return it->second;
        VkImageView v = all ? MakeView(t, VK_IMAGE_VIEW_TYPE_2D_ARRAY, mip, 1, 0, t.layers, t.aspect)
                            : MakeView(t, VK_IMAGE_VIEW_TYPE_2D, mip, 1, static_cast<uint32_t>(layer), 1, t.aspect);
        t.views[key] = v;
        return v;
    }
    VkImageView StorageView(VTexture& t, int mip)
    {
        const uint64_t key = (static_cast<uint64_t>(mip) << 32) | 0xFFFFFFFEull;
        auto it = t.views.find(key);
        if (it != t.views.end()) return it->second;
        const VkImageViewType type = t.desc.type == TextureType::Tex3D ? VK_IMAGE_VIEW_TYPE_3D
            : t.layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        VkImageView v = MakeView(t, type, mip, 1, 0, t.layers,
            VK_IMAGE_ASPECT_COLOR_BIT);
        t.views[key] = v;
        return v;
    }

    // =================================================================================================================
    // Layouts and groups
    // =================================================================================================================
    static VkDescriptorType DescriptorTypeOf(BindingType t)
    {
        switch (t) {
        case BindingType::StorageImage:  return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case BindingType::UniformBuffer: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case BindingType::StorageBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        default:                         return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        }
    }
    static constexpr VkShaderStageFlags kAllStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayout SetLayoutFor(const std::vector<BindingSlot>& slots)
    {
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const BindingSlot& s : slots)
            lb.push_back({ static_cast<uint32_t>(s.binding), DescriptorTypeOf(s.type), 1, kAllStages, nullptr });
        std::sort(lb.begin(), lb.end(), [](const auto& a, const auto& b) { return a.binding < b.binding; });
        std::string key;
        for (const auto& b : lb) key += std::to_string(b.binding) + ':' + std::to_string(static_cast<int>(b.descriptorType)) + ',';
        VkDescriptorSetLayout& layout = m_setLayoutCache[key];
        if (layout) return layout;
        VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        ci.bindingCount = static_cast<uint32_t>(lb.size());
        ci.pBindings = lb.data();
        VK_CHECK(vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &layout));
        return layout;
    }

    void CreateConstantsLayout()
    {
        VkDescriptorSetLayoutBinding lb[3];
        for (int i = 0; i < 3; ++i)
            lb[i] = { static_cast<uint32_t>(i), VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, kAllStages, nullptr };
        VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        ci.bindingCount = 3;
        ci.pBindings = lb;
        VK_CHECK(vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_constantsLayout));
    }

    VkPipelineLayout PipelineLayoutFor(VkDescriptorSetLayout frame, VkDescriptorSetLayout resources)
    {
        for (const auto& e : m_pipelineLayoutCache) if (e.frame == frame && e.resources == resources) return e.layout;
        const VkDescriptorSetLayout sets[3] = { frame, resources, m_constantsLayout };
        VkPipelineLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        ci.setLayoutCount = 3;
        ci.pSetLayouts = sets;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VK_CHECK(vkCreatePipelineLayout(m_device, &ci, nullptr, &layout));
        m_pipelineLayoutCache.push_back({ frame, resources, layout });
        return layout;
    }

    BindGroupLayout CreateBindGroupLayout(const std::vector<BindingSlot>& slots) override
    {
        VSetLayout l;
        l.alive = true;
        l.slots = slots;
        l.layout = SetLayoutFor(slots);
        return BindGroupLayout(m_layouts.Add(std::move(l)));
    }
    void DestroyBindGroupLayout(BindGroupLayout l) override { m_layouts.Remove(l.id); }

    static VkDescriptorPool NewDescriptorPool(VkDevice device, uint32_t sets, VkDescriptorPoolCreateFlags flags)
    {
        const VkDescriptorPoolSize sizes[] = {
            { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 8 },
            { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64 },
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sets * 2 },
            { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets * 4 },
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets * 3 },
        };
        VkDescriptorPoolCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        ci.flags = flags;
        ci.maxSets = sets;
        ci.poolSizeCount = 5;
        ci.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateDescriptorPool(device, &ci, nullptr, &pool));
        return pool;
    }
    VkDescriptorSet TryAllocate(VkDescriptorPool pool, VkDescriptorSetLayout layout)
    {
        VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(m_device, &ai, &set) == VK_SUCCESS ? set : VK_NULL_HANDLE;
    }
    // A set that lives as long as the frame.
    VkDescriptorSet AllocateFrameSet(VkDescriptorSetLayout layout)
    {
        Frame& f = m_frames[m_frameIndex];
        for (;;) {
            const bool fresh = f.descPool >= f.descPools.size();
            if (fresh) f.descPools.push_back(NewDescriptorPool(m_device, 512, 0));
            if (VkDescriptorSet set = TryAllocate(f.descPools[f.descPool], layout)) return set;
            if (fresh) return VK_NULL_HANDLE;
            ++f.descPool;   // full: the next pool
        }
    }

    // The texture to put in a slot: the one given, or a dummy of the kind the shader declares.
    VTexture* TextureFor(const BindingSlot& s, uint32_t texId)
    {
        VTexture* t = m_textures.Get(texId);
        if (t && t->viewType == ViewTypeOf(s.dim) && (t->samples != VK_SAMPLE_COUNT_1_BIT) == (s.dim == TextureType::Tex2DMS)) return t;
        const int kind = s.dim == TextureType::Tex2DArray ? 1 : s.dim == TextureType::Cube ? 2 : s.dim == TextureType::CubeArray ? 3
                       : s.dim == TextureType::Tex3D ? 4 : 0;
        return m_textures.Get(s.depthCompare ? m_dummyDepth[kind] : m_dummyColor[kind]);
    }

    void WriteSet(VkDescriptorSet set, const std::vector<BindingSlot>& slots, const std::vector<BindEntry>& entries,
                  std::vector<uint32_t>& sampled)
    {
        static std::vector<VkWriteDescriptorSet> writes;         // render thread only; capacity reused
        static std::vector<VkDescriptorImageInfo> images;
        static std::vector<VkDescriptorBufferInfo> buffers;
        writes.clear(); images.clear(); buffers.clear();
        images.reserve(slots.size());                            // pointed at below: must not move
        buffers.reserve(slots.size());
        for (const BindingSlot& s : slots) {
            const BindEntry* e = nullptr;
            for (const BindEntry& x : entries) if (x.type == s.type && x.binding == s.binding) e = &x;
            VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w.dstSet = set;
            w.dstBinding = static_cast<uint32_t>(s.binding);
            w.descriptorCount = 1;
            w.descriptorType = DescriptorTypeOf(s.type);
            switch (s.type) {
            case BindingType::Texture: {
                VTexture* t = TextureFor(s, e ? e->texture.id : 0);
                VSampler* smp = e ? m_samplers.Get(e->sampler.id) : nullptr;
                SamplerDesc sd = smp ? smp->desc : t->desc.sampler;
                if (s.depthCompare && !sd.compare) { sd.compare = true; sd.compareOp = CompareOp::LessEqual; }
                if (!s.depthCompare) sd.compare = false;
                images.push_back({ GetVkSampler(sd, IsDepthVk(t->format)), t->sampledView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
                w.pImageInfo = &images.back();
                if (e && t == m_textures.Get(e->texture.id)) sampled.push_back(e->texture.id);
                break;
            }
            case BindingType::StorageImage: {
                VTexture* t = e ? m_textures.Get(e->texture.id) : nullptr;
                const int mip = t ? e->mip : 0;
                if (!t) t = m_textures.Get(m_dummyStorage);
                images.push_back({ VK_NULL_HANDLE, StorageView(*t, mip), VK_IMAGE_LAYOUT_GENERAL });
                w.pImageInfo = &images.back();
                break;
            }
            default: {
                const bool ubo = s.type == BindingType::UniformBuffer;
                VBuffer* b = e ? m_buffers.Get(e->buffer.buffer.id) : nullptr;
                const size_t offset = b ? e->buffer.offset : 0;
                size_t range = (b && e->buffer.size) ? e->buffer.size : 0;
                if (!b) b = m_buffers.Get(ubo ? m_dummyUbo : m_dummySsbo);
                if (range == 0) range = b->size - std::min(offset, b->size);
                if (ubo) range = std::min<size_t>(range, m_props.limits.maxUniformBufferRange);
                buffers.push_back({ b->buffer, offset, std::max<size_t>(range, 4) });
                w.pBufferInfo = &buffers.back();
                break;
            }
            }
            writes.push_back(w);
        }
        vkUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    // A set of a persistent pool, filled in.
    bool FillGroup(VGroup& g, const std::vector<BindingSlot>& slots, const std::vector<BindEntry>& entries)
    {
        g.set = VK_NULL_HANDLE;
        for (VkDescriptorPool p : m_groupPools) if ((g.set = TryAllocate(p, g.layout))) { g.pool = p; break; }
        if (!g.set) {
            m_groupPools.push_back(NewDescriptorPool(m_device, 1024, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT));
            g.pool = m_groupPools.back();
            g.set = TryAllocate(g.pool, g.layout);
            if (!g.set) return false;
        }
        g.textures.clear();
        WriteSet(g.set, slots, entries, g.textures);
        return true;
    }
    void FreeSetLater(const VGroup& g)
    {
        VkDevice device = m_device;
        VkDescriptorPool pool = g.pool;
        VkDescriptorSet set = g.set;
        if (set) Defer([=]() { vkFreeDescriptorSets(device, pool, 1, &set); });
    }
    BindGroup CreateBindGroup(BindGroupLayout layout, const std::vector<BindEntry>& entries) override
    {
        VSetLayout* l = m_layouts.Get(layout.id);
        if (!l) return {};
        VGroup g;
        g.alive = true;
        g.layout = l->layout;
        g.slots = l->slots;
        if (!FillGroup(g, g.slots, entries)) return {};
        return BindGroup(m_groups.Add(std::move(g)));
    }
    void UpdateBindGroup(BindGroup handle, const std::vector<BindEntry>& entries) override
    {
        VGroup* g = m_groups.Get(handle.id);
        if (!g) return;
        FreeSetLater(*g);   // frames in flight still read the old one
        FillGroup(*g, g->slots, entries);
    }
    void DestroyBindGroup(BindGroup handle) override
    {
        VGroup* g = m_groups.Get(handle.id);
        if (!g) return;
        FreeSetLater(*g);
        m_groups.Remove(handle.id);
    }

    // =================================================================================================================
    // Programs and pipelines
    // =================================================================================================================
    Program CreateProgram(const std::vector<ShaderSource>& stages, const ProgramLayout& layout, const char* debugName,
                          std::string* errorLog) override
    {
        VProgram p;
        p.alive = true;
        p.name = debugName ? debugName : "program";
        VSetLayout* frame = m_layouts.Get(layout.frame.id);
        VSetLayout* resources = m_layouts.Get(layout.resources.id);
        shaders::SetLayouts sets;
        if (frame) sets.frame = &frame->slots;
        if (resources) sets.resources = &resources->slots;
        if (!shaders::Compile(stages, sets, p.info)) {
            Debug::Error("RHI/Vulkan") << "Program " << p.name << " failed to build:\n" << p.info.log << "\n";
            if (errorLog) *errorLog = p.info.log;
            return {};
        }
        for (const auto& code : p.info.spirv) {
            VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            ci.codeSize = code.size() * 4;
            ci.pCode = code.data();
            VkShaderModule m = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(m_device, &ci, nullptr, &m));
            p.modules.push_back(m);
        }
        for (const shaders::Binding& b : p.info.bindings) {
            if (b.set == kSetResources && !resources) p.resources.push_back(b.slot);
            if (b.set == kSetFrame || b.set == kSetResources) p.usesSet[b.set] = true;
        }
        if (resources) p.resources = resources->slots;
        p.sets[kSetFrame] = frame ? frame->layout : SetLayoutFor({});
        p.sets[kSetResources] = resources ? resources->layout : SetLayoutFor(p.resources);
        p.layout = PipelineLayoutFor(p.sets[0], p.sets[1]);
        return Program(m_programs.Add(std::move(p)));
    }
    void DestroyProgram(Program handle) override
    {
        VProgram* p = m_programs.Get(handle.id);
        if (!p) return;
        for (VkShaderModule m : p->modules) vkDestroyShaderModule(m_device, m, nullptr);   // pipelines don't need them
        m_programs.Remove(handle.id);
    }
    const std::vector<UniformBlock>& GetUniformBlocks(Program handle) override
    {
        static const std::vector<UniformBlock> none;
        VProgram* p = m_programs.Get(handle.id);
        return p ? p->info.constants : none;
    }

    static VPipeline FromProgram(const VProgram& p, uint32_t id, bool owns, const char* name)
    {
        VPipeline out;
        out.alive = true;
        out.program = id;
        out.ownsProgram = owns;
        out.layout = p.layout;
        for (int i = 0; i < 2; ++i) { out.sets[i] = p.sets[i]; out.usesSet[i] = p.usesSet[i]; }
        out.resources = p.resources;
        out.name = name ? name : p.name;
        return out;
    }

    Pipeline CreateComputePipeline(Program program, bool ownsProgram, const char* debugName) override
    {
        VProgram* p = m_programs.Get(program.id);
        if (!p || !p->info.compute) return {};
        VPipeline out = FromProgram(*p, program.id, ownsProgram, debugName);
        out.compute = true;
        VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = p->modules[0];
        ci.stage.pName = "main";
        ci.layout = p->layout;
        const VkResult r = vkCreateComputePipelines(m_device, m_pipelineCache, 1, &ci, nullptr, &out.pipeline);
        if (r != VK_SUCCESS) {
            Debug::Error("RHI/Vulkan") << "Compute pipeline " << out.name << " failed: " << VkResultName(r) << "\n";
            return {};
        }
        return Pipeline(m_pipelines.Add(std::move(out)));
    }

    // The VkFormat a target of `f` is stored in (as StorageFormat does for the texture).
    static VkFormat TargetFormat(Format f)
    {
        if (f == Format::Undefined) return VK_FORMAT_UNDEFINED;
        TextureDesc d;
        d.format = f;
        bool expand = false;
        return StorageFormat(d, expand);
    }

    Pipeline CreateGraphicsPipeline(const GraphicsPipelineDesc& desc) override
    {
        VProgram* p = m_programs.Get(desc.program.id);
        if (!p || p->info.compute) return {};
        VPipeline out = FromProgram(*p, desc.program.id, desc.ownsProgram, desc.debugName);
        out.formats.count = static_cast<uint32_t>(std::clamp(desc.targets.colorCount, 0, 4));
        for (uint32_t i = 0; i < out.formats.count; ++i) out.formats.color[i] = TargetFormat(desc.targets.color[i]);
        out.formats.depth = TargetFormat(desc.targets.depth);
        out.formats.samples = static_cast<uint32_t>(std::max(1, desc.targets.samples));

        // Vertex input: what the shader reads; an input the layout lacks reads zeros.
        std::vector<VkVertexInputBindingDescription> bindings;
        std::vector<VkVertexInputAttributeDescription> attrs;
        bool needDummy = false;
        for (const shaders::VertexInput& in : p->info.vertexInputs) {
            for (uint32_t k = 0; k < in.locations; ++k) {
                VkVertexInputAttributeDescription d{};
                d.location = in.location + k;
                const VertexAttribute* a = nullptr;
                for (const VertexAttribute& x : desc.vertices.attributes) if (x.location == d.location) { a = &x; break; }
                if (a) {
                    d.binding = a->binding;
                    d.format = ToVk(a->format);
                    d.offset = a->offset;
                } else {
                    d.binding = kDummyVertexBinding;
                    d.format = in.base == shaders::BaseType::Int ? VK_FORMAT_R32G32B32A32_SINT
                             : in.base == shaders::BaseType::UInt ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
                    needDummy = true;
                }
                attrs.push_back(d);
            }
        }
        for (const VertexBinding& b : desc.vertices.bindings)
            bindings.push_back({ b.binding, b.stride, b.perInstance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX });
        if (needDummy) bindings.push_back({ kDummyVertexBinding, 0, VK_VERTEX_INPUT_RATE_VERTEX });

        VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        vi.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
        vi.pVertexBindingDescriptions = bindings.data();
        vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();

        VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        ia.topology = ToVk(desc.primitive);

        VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        vp.viewportCount = 1;
        vp.scissorCount = 1;

        const RenderState& st = desc.state;
        VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = st.cull == CullMode::None ? VK_CULL_MODE_NONE : st.cull == CullMode::Front ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
        // Same images as GL, so GL's counter-clockwise is Vulkan's clockwise (its area formula has the other sign).
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.depthBiasEnable = (st.depthBiasSlope != 0.0f || st.depthBiasConstant != 0.0f) ? VK_TRUE : VK_FALSE;
        rs.depthBiasConstantFactor = st.depthBiasConstant;
        rs.depthBiasSlopeFactor = st.depthBiasSlope;
        rs.depthClampEnable = (st.depthClamp && m_depthClamp) ? VK_TRUE : VK_FALSE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(out.formats.samples);

        VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
        ds.depthTestEnable = (st.depthTest && out.formats.depth) ? VK_TRUE : VK_FALSE;
        ds.depthWriteEnable = (ds.depthTestEnable && st.depthWrite) ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = ToVk(st.depthFunc);

        VkPipelineColorBlendAttachmentState att[4]{};
        for (uint32_t i = 0; i < out.formats.count; ++i) {
            att[i].blendEnable = st.blend ? VK_TRUE : VK_FALSE;
            att[i].srcColorBlendFactor = ToVk(st.srcRGB);
            att[i].dstColorBlendFactor = ToVk(st.dstRGB);
            att[i].colorBlendOp = ToVk(st.blendOp);
            att[i].srcAlphaBlendFactor = ToVk(st.srcAlpha);
            att[i].dstAlphaBlendFactor = ToVk(st.dstAlpha);
            att[i].alphaBlendOp = ToVk(st.blendOp);
            // A target the fragment shader doesn't write keeps its contents (as in GL).
            if (p->info.fragmentOutputs & (1u << i))
                att[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        }
        VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        cb.attachmentCount = out.formats.count;
        cb.pAttachments = att;

        const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;

        VkPipelineRenderingCreateInfo rci{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
        rci.colorAttachmentCount = out.formats.count;
        rci.pColorAttachmentFormats = out.formats.color;
        rci.depthAttachmentFormat = out.formats.depth;
        if (HasStencilVk(out.formats.depth)) rci.stencilAttachmentFormat = out.formats.depth;

        std::vector<VkPipelineShaderStageCreateInfo> stages;
        for (size_t s = 0; s < p->modules.size(); ++s) {
            VkPipelineShaderStageCreateInfo si{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
            si.stage = p->info.stages[s] == ShaderStage::Fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            si.module = p->modules[s];
            si.pName = "main";
            stages.push_back(si);
        }

        VkGraphicsPipelineCreateInfo gci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        gci.pNext = &rci;
        gci.stageCount = static_cast<uint32_t>(stages.size());
        gci.pStages = stages.data();
        gci.pVertexInputState = &vi;
        gci.pInputAssemblyState = &ia;
        gci.pViewportState = &vp;
        gci.pRasterizationState = &rs;
        gci.pMultisampleState = &ms;
        gci.pDepthStencilState = &ds;
        gci.pColorBlendState = &cb;
        gci.pDynamicState = &dy;
        gci.layout = p->layout;
        const VkResult r = vkCreateGraphicsPipelines(m_device, m_pipelineCache, 1, &gci, nullptr, &out.pipeline);
        if (r != VK_SUCCESS) {
            Debug::Error("RHI/Vulkan") << "Pipeline " << out.name << " failed: " << VkResultName(r) << "\n";
            return {};
        }
        return Pipeline(m_pipelines.Add(std::move(out)));
    }

    void DestroyPipeline(Pipeline handle) override
    {
        VPipeline* p = m_pipelines.Get(handle.id);
        if (!p) return;
        if (m_pipe == handle.id) m_pipe = 0;
        VkPipeline pipeline = p->pipeline;
        VkDevice device = m_device;
        Defer([=]() { vkDestroyPipeline(device, pipeline, nullptr); });
        if (p->ownsProgram) DestroyProgram(Program(p->program));
        m_pipelines.Remove(handle.id);
    }

    // =================================================================================================================
    // Passes
    // =================================================================================================================
    enum class PassKind : uint8_t { None, Render, Compute };

    // A mistake in how a pass is written: into the log once per message, not once per frame.
    void ReportOnce(const std::string& message)
    {
        if (m_reported.insert(message).second) Debug::Error("RHI/Vulkan") << message << "\n";
    }

    void CheckNoPass(const char* what)
    {
        if (m_passKind == PassKind::None) return;
        ReportOnce(std::string(what) + " inside pass '" + m_pass.name + "'");
        if (m_passKind == PassKind::Render) EndRenderPass(); else EndComputePass();
    }

    // Transfers can't happen inside rendering. Between passes this does nothing; inside one it is a mistake, survived by
    // splitting the pass in two.
    void LeaveRendering(const char* what)
    {
        if (!m_rendering) return;
        ReportOnce(std::string(what) + " inside pass '" + m_pass.name + "': do it before the pass begins");
        Suspend();
    }
    void Suspend()
    {
        m_cmdEndRendering(m_cmd);
        m_rendering = false;
    }
    void Resume()
    {
        PrepareTargets(false);
        FlushBarriers();
        StartRendering(false);
    }

    static Usage UsageDepthResolve()
    {
        // Depth resolves run in the color output stage, whatever the format.
        return { VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, true };
    }

    void PrepareTargets(bool first)
    {
        auto target = [&](Texture tex, int mip, int layer, LoadOp load, const Usage& u) {
            VTexture* t = m_textures.Get(tex.id);
            if (!t) return;
            const bool all = layer == kAllLayers;
            Transition(*t, static_cast<uint32_t>(mip), 1, all ? 0u : static_cast<uint32_t>(layer), all ? t->layers : 1u, u,
                first && load != LoadOp::Load);
        };
        for (const ColorTarget& c : m_pass.colors) {
            target(c.texture, c.mip, c.layer, c.load, UsageColor());
            target(c.resolve, 0, 0, LoadOp::DontCare, UsageColor());
        }
        target(m_pass.depth.texture, m_pass.depth.mip, m_pass.depth.layer, m_pass.depth.load, UsageDepth());
        target(m_pass.depth.resolve, 0, 0, LoadOp::DontCare, UsageDepthResolve());
    }

    static VkAttachmentLoadOp LoadOpOf(LoadOp op)
    {
        return op == LoadOp::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : op == LoadOp::DontCare ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    static VkAttachmentStoreOp StoreOpOf(StoreOp op) { return op == StoreOp::Store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE; }

    void StartRendering(bool first)
    {
        VkRenderingAttachmentInfo colors[4]{};
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        VkRenderingAttachmentInfo stencil{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        uint32_t w = 1, h = 1, layers = 1;
        const uint32_t count = static_cast<uint32_t>(std::min<size_t>(m_pass.colors.size(), 4));
        VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        if (VTexture* t = m_textures.Get(m_pass.depth.texture.id)) {
            const DepthTarget& d = m_pass.depth;
            depth.imageView = AttachmentView(*t, d.mip, d.layer);
            depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth.loadOp = first ? LoadOpOf(d.load) : VK_ATTACHMENT_LOAD_OP_LOAD;
            depth.storeOp = StoreOpOf(d.store);
            depth.clearValue.depthStencil = { d.clear, 0 };
            if (VTexture* r = m_textures.Get(d.resolve.id)) {
                depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                depth.resolveImageView = AttachmentView(*r, 0, 0);
                depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            }
            ri.pDepthAttachment = &depth;
            if (HasStencilVk(t->format)) {
                stencil = depth;
                ri.pStencilAttachment = &stencil;
            }
            w = static_cast<uint32_t>(std::max(1, t->desc.width >> d.mip));
            h = static_cast<uint32_t>(std::max(1, t->desc.height >> d.mip));
            if (d.layer == kAllLayers) layers = t->layers;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const ColorTarget& c = m_pass.colors[i];
            colors[i] = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            VTexture* t = m_textures.Get(c.texture.id);
            if (!t) continue;
            colors[i].imageView = AttachmentView(*t, c.mip, c.layer);
            colors[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colors[i].loadOp = first ? LoadOpOf(c.load) : VK_ATTACHMENT_LOAD_OP_LOAD;
            colors[i].storeOp = StoreOpOf(c.store);
            std::memcpy(colors[i].clearValue.color.float32, &c.clear.x, 16);
            if (VTexture* r = m_textures.Get(c.resolve.id)) {
                colors[i].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                colors[i].resolveImageView = AttachmentView(*r, 0, 0);
                colors[i].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
            w = static_cast<uint32_t>(std::max(1, t->desc.width >> c.mip));
            h = static_cast<uint32_t>(std::max(1, t->desc.height >> c.mip));
            if (c.layer == kAllLayers) layers = t->layers;
        }
        ri.renderArea = { { 0, 0 }, { w, h } };
        ri.layerCount = layers;
        ri.colorAttachmentCount = count;
        ri.pColorAttachments = colors;
        m_cmdBeginRendering(m_cmd, &ri);
        m_rendering = true;
        m_renderExtent = { w, h };
    }

    void BeginLabel(const char* name)
    {
        if (!m_debug || !vkCmdBeginDebugUtilsLabelEXT) return;
        VkDebugUtilsLabelEXT l{ VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
        l.pLabelName = name;
        vkCmdBeginDebugUtilsLabelEXT(m_cmd, &l);
    }
    void EndLabel() { if (m_debug && vkCmdEndDebugUtilsLabelEXT) vkCmdEndDebugUtilsLabelEXT(m_cmd); }

    void ResetPassState()
    {
        m_pipe = 0;
        m_boundLayout = VK_NULL_HANDLE;
        m_bound[0] = m_bound[1] = BoundSet{};
        for (int i = 0; i < 3; ++i) { m_constantSize[i] = 0; m_constantBuffer[i] = m_dummyUbo; m_constantOffset[i] = 0; }
        m_constantsSet = VK_NULL_HANDLE;
        m_constantsDirty = true;
    }

    // Joins before the pass begins if it uses something of a batch still running.
    void JoinForPass(const std::vector<Texture>& textures, bool written = false)
    {
        for (Texture x : textures)
            if (const VTexture* t = m_textures.Get(x.id); t && (written ? UsedByBatch(*t) : WrittenByBatch(*t))) { JoinAsync(); return; }
    }

    void BeginRenderPass(const RenderPassDesc& desc) override
    {
        CheckNoPass("BeginRenderPass");
        SubmitBatch();   // off it goes, while this pass is recorded
        JoinForPass(desc.reads);
        for (const ColorTarget& c : desc.colors) JoinForPass({ c.texture, c.resolve }, true);
        JoinForPass({ desc.depth.texture, desc.depth.resolve }, true);
        m_pass = desc;
        m_passKind = PassKind::Render;
        BeginLabel(desc.name);
        for (Texture r : desc.reads)
            if (VTexture* t = m_textures.Get(r.id)) TransitionAll(*t, UsageSampled());
        PrepareTargets(true);
        FlushBarriers();
        StartRendering(true);

        m_passFormats = Formats{};
        m_passFormats.count = static_cast<uint32_t>(std::min<size_t>(desc.colors.size(), 4));
        for (uint32_t i = 0; i < m_passFormats.count; ++i)
            if (VTexture* t = m_textures.Get(desc.colors[i].texture.id)) { m_passFormats.color[i] = t->format; m_passFormats.samples = t->samples; }
        if (VTexture* t = m_textures.Get(desc.depth.texture.id)) { m_passFormats.depth = t->format; m_passFormats.samples = t->samples; }

        ResetPassState();
        SetViewport(0, 0, static_cast<int>(m_renderExtent.width), static_cast<int>(m_renderExtent.height));
        SetScissor(0, 0, static_cast<int>(m_renderExtent.width), static_cast<int>(m_renderExtent.height));
        const VkDeviceSize zero = 0;
        vkCmdBindVertexBuffers(m_cmd, kDummyVertexBinding, 1, &m_buffers.Get(m_dummyVertex)->buffer, &zero);
    }
    void EndRenderPass() override
    {
        if (m_passKind != PassKind::Render) return;
        if (m_rendering) Suspend();
        EndLabel();
        m_passKind = PassKind::None;
    }

    void BeginComputePass(const ComputePassDesc& desc) override
    {
        CheckNoPass("BeginComputePass");
        m_pass = RenderPassDesc{};
        m_pass.name = desc.name;
        m_compute = desc;
        m_passKind = PassKind::Compute;
        if (desc.async && m_asyncFamily >= 0) {
            BeginAsyncPass(desc);
        } else {
            SubmitBatch();
            JoinForPass(desc.reads);
            JoinForPass(desc.writes, true);
        }
        BeginLabel(desc.name);
        for (Texture r : desc.reads)
            if (VTexture* t = m_textures.Get(r.id)) TransitionAll(*t, UsageSampled());
        for (Texture w : desc.writes)
            if (VTexture* t = m_textures.Get(w.id)) TransitionAll(*t, UsageStorage());
        FlushBarriers();
        if (!desc.bufferWrites.empty()) {
            // Whoever read these buffers before is done.
            if (m_onAsync) ReportOnce(std::string("Async pass '") + desc.name + "' writes buffers");
            vkCmdPipelineBarrier(m_cmd, m_onAsync ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                : VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 0, nullptr);
        }
        ResetPassState();
    }
    void EndComputePass() override
    {
        if (m_passKind != PassKind::Compute) return;
        for (Texture w : m_compute.writes)
            if (VTexture* t = m_textures.Get(w.id)) TransitionAll(*t, UsageSampled());
        FlushBarriers();
        if (!m_compute.bufferWrites.empty() && !m_onAsync) {
            VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT
                             | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
            vkCmdPipelineBarrier(m_cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        EndLabel();
        m_passKind = PassKind::None;
        if (m_onAsync) { m_cmd = m_graphicsCmd; m_onAsync = false; }
    }

    // =================================================================================================================
    // Inside a pass
    // =================================================================================================================
    void SetPipeline(Pipeline handle) override
    {
        if (handle.id == m_pipe && m_pipe) return;
        VPipeline* p = m_pipelines.Get(handle.id);
        if (p && p->compute != (m_passKind == PassKind::Compute)) {
            ReportOnce("Pipeline " + p->name + " doesn't belong in pass '" + m_pass.name + "'");
            p = nullptr;
        }
        if (p && !p->compute && !(p->formats == m_passFormats)) {
            ReportOnce("Pipeline " + p->name + " was built for other target formats than pass '" + m_pass.name + "' has");
            p = nullptr;
        }
        m_pipe = p ? handle.id : 0;
        if (!p) return;
        vkCmdBindPipeline(m_cmd, p->compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline);
        if (p->layout != m_boundLayout) {
            // Sets bound through an incompatible layout are gone: every one again at the next draw.
            m_boundLayout = p->layout;
            m_bound[0].dirty = m_bound[1].dirty = true;
            m_constantsDirty = true;
        }
    }

    // A texture in a group must already be readable: its pass declared it, or it was uploaded.
    void EnsureReadable(uint32_t id)
    {
        VTexture* t = m_textures.Get(id);
        if (!t) return;
        if (!m_onAsync && WrittenByBatch(*t)) {   // too late to wait: the pass is open
            ReportOnce("Pass '" + std::string(m_pass.name) + "' samples " + (t->desc.debugName ? t->desc.debugName : "a texture")
                + ", written by an async pass, without declaring it in reads");
            return;
        }
        if (SampledReady(*t)) return;
        const std::string name = t->desc.debugName ? t->desc.debugName : "texture";
        for (const ColorTarget& c : m_pass.colors)
            if (c.texture.id == id) { ReportOnce("Pass '" + std::string(m_pass.name) + "' samples its own target " + name); return; }
        if (m_pass.depth.texture.id == id) { ReportOnce("Pass '" + std::string(m_pass.name) + "' samples its own depth " + name); return; }
        ReportOnce("Pass '" + std::string(m_pass.name) + "' samples " + name + " without declaring it in reads");
        if (m_rendering) Suspend();
        TransitionAll(*t, UsageSampled());
        FlushBarriers();
    }

    void SetBindGroup(int set, BindGroup handle) override
    {
        VGroup* g = m_groups.Get(handle.id);
        if (!g || set < 0 || set > 1) return;
        if (m_bound[set].set == g->set) return;
        for (uint32_t t : g->textures) EnsureReadable(t);
        m_bound[set] = { g->set, g->layout, true };
    }
    void SetResources(int set, const std::vector<BindEntry>& entries, BindGroupLayout layout) override
    {
        if (set < 0 || set > 1) return;
        const std::vector<BindingSlot>* slots = nullptr;
        VkDescriptorSetLayout vk = VK_NULL_HANDLE;
        if (VSetLayout* l = m_layouts.Get(layout.id)) { slots = &l->slots; vk = l->layout; }
        else if (VPipeline* p = m_pipelines.Get(m_pipe); p && set == kSetResources) { slots = &p->resources; vk = p->sets[set]; }
        if (!slots) return;
        VkDescriptorSet s = AllocateFrameSet(vk);
        if (!s) return;
        m_sampledScratch.clear();
        WriteSet(s, *slots, entries, m_sampledScratch);
        for (uint32_t t : m_sampledScratch) EnsureReadable(t);
        m_bound[set] = { s, vk, true };
    }

    using Device::SetConstants;
    void SetConstants(ConstantSlot slot, const void* data, size_t size) override
    {
        const int i = static_cast<int>(slot);
        if (size == 0 || size > kMaxConstantsSize) return;
        if (m_constantSize[i] == size && std::memcmp(m_constantData[i], data, size) == 0) return;   // already bound
        std::memcpy(m_constantData[i], data, size);
        m_constantSize[i] = size;
        const BufferSlice s = AllocTransient(data, size);
        if (m_constantBuffer[i] != s.buffer.id) { m_constantBuffer[i] = s.buffer.id; m_constantsSet = VK_NULL_HANDLE; }
        m_constantOffset[i] = static_cast<uint32_t>(s.offset);
        m_constantsDirty = true;
    }

    void BindConstants(VkPipelineBindPoint point)
    {
        if (!m_constantsSet) {
            // One set per combination of chunks, a few per pass at most.
            m_constantsSet = AllocateFrameSet(m_constantsLayout);
            VkDescriptorBufferInfo info[3];
            VkWriteDescriptorSet w[3];
            for (int i = 0; i < 3; ++i) {
                info[i] = { m_buffers.Get(m_constantBuffer[i])->buffer, 0, kMaxConstantsSize };
                w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                w[i].dstSet = m_constantsSet;
                w[i].dstBinding = static_cast<uint32_t>(i);
                w[i].descriptorCount = 1;
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                w[i].pBufferInfo = &info[i];
            }
            vkUpdateDescriptorSets(m_device, 3, w, 0, nullptr);
        }
        vkCmdBindDescriptorSets(m_cmd, point, m_boundLayout, shaders::kSetConstants, 1, &m_constantsSet, 3, m_constantOffset);
        m_constantsDirty = false;
    }

    // Everything the next draw or dispatch needs; false when it must be skipped.
    bool Prepare()
    {
        VPipeline* p = m_pipelines.Get(m_pipe);
        if (!p) return false;
        const VkPipelineBindPoint point = p->compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
        for (int i = 0; i < 2; ++i) {
            BoundSet& b = m_bound[i];
            if (!b.set || b.layout != p->sets[i]) {
                if (!p->usesSet[i]) continue;
                ReportOnce("Pipeline " + p->name + " drawn in pass '" + std::string(m_pass.name) + "' without its "
                    + (i == kSetFrame ? "frame" : "resources") + " group");
                return false;
            }
            if (!b.dirty) continue;
            vkCmdBindDescriptorSets(m_cmd, point, p->layout, static_cast<uint32_t>(i), 1, &b.set, 0, nullptr);
            b.dirty = false;
        }
        if (m_constantsDirty) BindConstants(point);
        if (!p->compute && !m_rendering) Resume();
        return true;
    }

    void SetVertexBuffer(uint32_t binding, const BufferSlice& b) override
    {
        VBuffer* buf = m_buffers.Get(b.buffer.id);
        if (!buf) return;
        const VkDeviceSize offset = b.offset;
        vkCmdBindVertexBuffers(m_cmd, binding, 1, &buf->buffer, &offset);
    }
    void SetIndexBuffer(const BufferSlice& b, IndexType type) override
    {
        VBuffer* buf = m_buffers.Get(b.buffer.id);
        if (buf) vkCmdBindIndexBuffer(m_cmd, buf->buffer, b.offset, type == IndexType::UInt16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    }
    void SetViewport(int x, int y, int width, int height) override
    {
        const VkViewport vp{ static_cast<float>(x), static_cast<float>(y), static_cast<float>(std::max(1, width)),
                             static_cast<float>(std::max(1, height)), 0.0f, 1.0f };
        vkCmdSetViewport(m_cmd, 0, 1, &vp);
    }
    void SetScissor(int x, int y, int width, int height) override
    {
        const int x0 = std::max(0, x), y0 = std::max(0, y);
        const int x1 = std::max(x0, x + width), y1 = std::max(y0, y + height);
        const VkRect2D sc{ { x0, y0 }, { static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0) } };
        vkCmdSetScissor(m_cmd, 0, 1, &sc);
    }
    void Draw(int first, int count, int instances) override
    {
        if (count <= 0 || instances <= 0 || m_passKind != PassKind::Render || !Prepare()) return;
        vkCmdDraw(m_cmd, static_cast<uint32_t>(count), static_cast<uint32_t>(instances), static_cast<uint32_t>(first), 0);
    }
    void DrawIndexed(int indexCount, int firstIndex, int instances) override
    {
        if (indexCount <= 0 || instances <= 0 || m_passKind != PassKind::Render || !Prepare()) return;
        vkCmdDrawIndexed(m_cmd, static_cast<uint32_t>(indexCount), static_cast<uint32_t>(instances), static_cast<uint32_t>(firstIndex), 0, 0);
    }
    void Dispatch(uint32_t x, uint32_t y, uint32_t z) override
    {
        if (m_passKind == PassKind::Compute && Prepare()) vkCmdDispatch(m_cmd, x, y, z);
    }
    // Nothing stays bound between passes here.
    void ResetBindings() override { CheckNoPass("ResetBindings"); }

    void CopyTexture(Texture src, int srcMip, int srcLayer, int srcX, int srcY,
                     Texture dst, int dstMip, int dstLayer, int dstX, int dstY, int width, int height) override
    {
        VTexture* s = m_textures.Get(src.id);
        VTexture* d = m_textures.Get(dst.id);
        if (!s || !d) return;
        LeaveRendering("CopyTexture");
        Transition(*s, srcMip, 1, srcLayer, 1, UsageTransferSrc());
        Transition(*d, dstMip, 1, dstLayer, 1, UsageTransferDst());
        FlushBarriers();
        const VkImageAspectFlags aspect = IsDepthVk(s->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageCopy c{};
        c.srcSubresource = { aspect, static_cast<uint32_t>(srcMip), static_cast<uint32_t>(srcLayer), 1 };
        c.dstSubresource = { aspect, static_cast<uint32_t>(dstMip), static_cast<uint32_t>(dstLayer), 1 };
        c.srcOffset = { srcX, srcY, 0 };
        c.dstOffset = { dstX, dstY, 0 };
        c.extent = { static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1 };
        vkCmdCopyImage(m_cmd, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        Transition(*s, srcMip, 1, srcLayer, 1, UsageSampled());
        Transition(*d, dstMip, 1, dstLayer, 1, UsageSampled());
        FlushBarriers();
    }

    // =================================================================================================================
    // Timestamps
    // =================================================================================================================
    Query CreateTimestampQuery() override
    {
        VQuery q;
        q.alive = true;
        return Query(m_queries.Add(std::move(q)));
    }
    void DestroyQuery(Query q) override { m_queries.Remove(q.id); }
    void WriteTimestamp(Query q) override
    {
        Frame& f = m_frames[m_frameIndex];
        VQuery* query = m_queries.Get(q.id);
        if (!query || !f.queries || f.queriesNeedReset || f.queryCount >= kQueriesPerFrame || !m_cmdOpen) return;
        query->ready = false;
        vkCmdWriteTimestamp(m_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.queries, f.queryCount);
        f.queryUses.push_back({ q.id, f.queryCount });
        ++f.queryCount;
    }
    bool GetTimestamp(Query q, uint64_t& ns) override
    {
        VQuery* query = m_queries.Get(q.id);
        if (!query || !query->ready) return false;
        ns = query->ns;
        return true;
    }

    // =================================================================================================================
    // Diagnostics
    // =================================================================================================================
    void LogMemory(const char* when) override
    {
        if (!m_hasMemoryBudget) {
            static bool told = false;
            if (!told) Debug::Info("GPUMemory") << "VK_EXT_memory_budget not available\n";
            told = true;
            return;
        }
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(m_allocator, budgets);
        VkPhysicalDeviceMemoryProperties mem;
        vkGetPhysicalDeviceMemoryProperties(m_physical, &mem);
        for (uint32_t i = 0; i < mem.memoryHeapCount; ++i) {
            if (!(mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            Debug::Info("GPUMemory") << when << ": heap " << i << " " << (budgets[i].usage >> 20) << " / "
                << (budgets[i].budget >> 20) << " MB used (engine " << (budgets[i].statistics.allocationBytes >> 20) << " MB)\n";
        }
    }
    void LogErrors(const char*) override {}

private:
    // ---- Dummies (what an unbound unit reads) ------------------------------------------------------------------------
    void CreateDummies()
    {
        const TextureType types[5] = { TextureType::Tex2D, TextureType::Tex2DArray, TextureType::Cube, TextureType::CubeArray, TextureType::Tex3D };
        for (int k = 0; k < 5; ++k) {
            TextureDesc d;
            d.type = types[k];
            d.format = Format::RGBA8;
            d.depth = (types[k] == TextureType::Cube || types[k] == TextureType::CubeArray) ? 6 : 1;
            d.sampler = SamplerDesc::NearestClamp();
            d.debugName = "Dummy";
            m_dummyColor[k] = CreateTexture(d).id;
            const uint8_t black[4] = { 0, 0, 0, 255 };
            VTexture* t = m_textures.Get(m_dummyColor[k]);
            for (uint32_t l = 0; l < t->layers; ++l) UploadTexture(Texture(m_dummyColor[k]), 0, static_cast<int>(l), 0, 0, 1, 1, PixelFormat::RGBA8, black);
            if (types[k] == TextureType::Tex3D) { m_dummyDepth[k] = m_dummyColor[k]; continue; }
            d.format = Format::D32F;
            m_dummyDepth[k] = CreateTexture(d).id;
            VTexture* dt = m_textures.Get(m_dummyDepth[k]);
            const float one = 1.0f;
            for (uint32_t l = 0; l < dt->layers; ++l) UploadTexture(Texture(m_dummyDepth[k]), 0, static_cast<int>(l), 0, 0, 1, 1, PixelFormat::Depth32F, &one);
        }
        TextureDesc s;
        s.format = Format::RGBA8;
        s.storage = true;
        s.debugName = "DummyStorage";
        m_dummyStorage = CreateTexture(s).id;
        m_dummyUbo = CreateBuffer(65536, BufferUniform, BufferMemory::Static, nullptr, "DummyUBO").id;
        m_dummySsbo = CreateBuffer(65536, BufferStorage, BufferMemory::Static, nullptr, "DummySSBO").id;
        const float zero[16] = {};
        m_dummyVertex = CreateBuffer(sizeof(zero), BufferVertex, BufferMemory::Static, zero, "DummyVertex").id;
    }

    void Shutdown()
    {
        if (!m_device) {
            if (m_surface) vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
            if (m_messenger) vkDestroyDebugUtilsMessengerEXT(m_instance, m_messenger, nullptr);
            if (m_instance) vkDestroyInstance(m_instance, nullptr);
            return;
        }
        if (m_cmdOpen) {
            CheckNoPass("Shutdown");
            SubmitBatch();
            vkEndCommandBuffer(m_cmd);
            m_cmdOpen = false;
        }
        vkDeviceWaitIdle(m_device);
        m_completedSerial = UINT64_MAX;
        SavePipelineCache();
        // Everything still alive, then the device.
        for (auto& t : m_textures.items) if (t.alive) { t.internal = false; ReleaseImage(t); }
        for (auto& b : m_buffers.items) if (b.alive) vmaDestroyBuffer(m_allocator, b.buffer, b.alloc);
        for (auto& p : m_programs.items) for (VkShaderModule m : p.modules) vkDestroyShaderModule(m_device, m, nullptr);
        for (auto& p : m_pipelines.items) if (p.alive) vkDestroyPipeline(m_device, p.pipeline, nullptr);
        for (auto& rb : m_readbacks.items) if (rb.alive) vmaDestroyBuffer(m_allocator, rb.buffer, rb.alloc);
        CollectGarbage();
        for (const auto& e : m_pipelineLayoutCache) vkDestroyPipelineLayout(m_device, e.layout, nullptr);
        for (auto& [k, l] : m_setLayoutCache) vkDestroyDescriptorSetLayout(m_device, l, nullptr);
        if (m_constantsLayout) vkDestroyDescriptorSetLayout(m_device, m_constantsLayout, nullptr);
        for (VkDescriptorPool p : m_groupPools) vkDestroyDescriptorPool(m_device, p, nullptr);
        for (auto& [k, s] : m_samplerCache) vkDestroySampler(m_device, s, nullptr);
        for (Frame& f : m_frames) {
            for (VkDescriptorPool p : f.descPools) vkDestroyDescriptorPool(m_device, p, nullptr);
            for (Chunk& c : f.staging) vmaDestroyBuffer(m_allocator, c.buffer, c.alloc);
            for (Chunk& c : f.dedicatedStaging) vmaDestroyBuffer(m_allocator, c.buffer, c.alloc);
            if (f.queries) vkDestroyQueryPool(m_device, f.queries, nullptr);
            vkDestroySemaphore(m_device, f.imageAvailable, nullptr);
            vkDestroyFence(m_device, f.fence, nullptr);
            vkDestroyCommandPool(m_device, f.pool, nullptr);
            if (f.asyncPool) vkDestroyCommandPool(m_device, f.asyncPool, nullptr);
        }
        if (m_graphicsTimeline) vkDestroySemaphore(m_device, m_graphicsTimeline, nullptr);
        if (m_asyncTimeline) vkDestroySemaphore(m_device, m_asyncTimeline, nullptr);
        DestroySwapchainObjects();
        if (m_pipelineCache) vkDestroyPipelineCache(m_device, m_pipelineCache, nullptr);
        vmaDestroyAllocator(m_allocator);
        vkDestroyDevice(m_device, nullptr);
        vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
        if (m_messenger) vkDestroyDebugUtilsMessengerEXT(m_instance, m_messenger, nullptr);
        vkDestroyInstance(m_instance, nullptr);
        shaders::Shutdown();
        m_device = VK_NULL_HANDLE;
    }

    struct Garbage { uint64_t serial; std::function<void()> fn; };
    struct PipelineLayoutEntry { VkDescriptorSetLayout frame, resources; VkPipelineLayout layout; };
    struct BoundSet { VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorSetLayout layout = VK_NULL_HANDLE; bool dirty = false; };

    GLFWwindow* m_window = nullptr;
    bool m_vsync = false, m_debug = false;
    DeviceInfo m_info;

    VkInstance m_instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_messenger = VK_NULL_HANDLE;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties m_props{};
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0;
    uint32_t m_instanceApi = VK_API_VERSION_1_2;
    bool m_core13 = false, m_hasMemoryBudget = false, m_depthClamp = false, m_anisotropy = false, m_outputLayer = false;
    bool m_depthLinear = true;
    PFN_vkCmdBeginRendering m_cmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering m_cmdEndRendering = nullptr;
    VmaAllocator m_allocator = nullptr;
    VkPipelineCache m_pipelineCache = VK_NULL_HANDLE;

    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    VkFormat m_swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D m_swapExtent{};
    std::vector<VkImage> m_swapImages;
    std::vector<VkSemaphore> m_renderFinished;
    bool m_swapchainDirty = false;
    int m_windowW = 1, m_windowH = 1;

    std::array<Frame, kFrames> m_frames;
    uint32_t m_frameIndex = 0;
    VkCommandBuffer m_cmd = VK_NULL_HANDLE;
    bool m_cmdOpen = false;
    uint64_t m_recordSerial = 1, m_completedSerial = 0;

    // Async compute. -1: no queue for it.
    int             m_asyncFamily = -1;
    VkQueue         m_asyncQueue = VK_NULL_HANDLE;
    VkSemaphore     m_graphicsTimeline = VK_NULL_HANDLE, m_asyncTimeline = VK_NULL_HANDLE;
    uint64_t        m_graphicsPiece = 0;       // last graphics piece submitted (the value it signals)
    uint64_t        m_asyncBatch = 0;          // last batch begun (idem)
    uint64_t        m_joinedBatch = 0;         // last one the graphics work being recorded comes after
    uint64_t        m_batchAfterPiece = 0;     // what the open batch waits for
    uint64_t        m_waitForBatch = 0;        // what the open graphics piece waits for; 0 = nothing
    VkCommandBuffer m_asyncCmd = VK_NULL_HANDLE;      // the open batch
    VkCommandBuffer m_graphicsCmd = VK_NULL_HANDLE;   // m_cmd's own, while an async pass has it
    bool            m_onAsync = false;
    std::vector<Garbage> m_garbage;

    Table<VTexture> m_textures;
    Table<VBuffer> m_buffers;
    Table<VSetLayout> m_layouts;
    Table<VGroup> m_groups;
    Table<VProgram> m_programs;
    Table<VPipeline> m_pipelines;
    Table<VSampler> m_samplers;
    Table<VQuery> m_queries;
    Table<VReadback> m_readbacks;
    std::unordered_map<uint64_t, VkSampler> m_samplerCache;
    std::unordered_map<std::string, VkDescriptorSetLayout> m_setLayoutCache;
    std::vector<PipelineLayoutEntry> m_pipelineLayoutCache;
    std::vector<VkDescriptorPool> m_groupPools;
    VkDescriptorSetLayout m_constantsLayout = VK_NULL_HANDLE;

    uint32_t m_backColor = 0;
    uint32_t m_dummyColor[5] = {}, m_dummyDepth[5] = {}, m_dummyStorage = 0;
    uint32_t m_dummyUbo = 0, m_dummySsbo = 0, m_dummyVertex = 0;

    // The open pass
    PassKind m_passKind = PassKind::None;
    RenderPassDesc m_pass;
    ComputePassDesc m_compute;
    Formats m_passFormats;
    bool m_rendering = false;
    VkExtent2D m_renderExtent{ 1, 1 };
    uint32_t m_pipe = 0;
    VkPipelineLayout m_boundLayout = VK_NULL_HANDLE;
    BoundSet m_bound[2];
    uint8_t  m_constantData[3][kMaxConstantsSize] = {};
    size_t   m_constantSize[3] = {};
    uint32_t m_constantBuffer[3] = {};
    uint32_t m_constantOffset[3] = {};
    VkDescriptorSet m_constantsSet = VK_NULL_HANDLE;
    bool     m_constantsDirty = true;
    std::vector<uint32_t> m_sampledScratch;
    std::unordered_set<std::string> m_reported;
};

Device* CreateVulkanDevice(const DeviceCreateInfo& info)
{
    auto* dev = new VulkanDevice(info);
    if (!dev->Init()) { delete dev; return nullptr; }
    return dev;
}
}
