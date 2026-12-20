#include "RHI.hpp"
#include "RHI/OpenGL/GLDevice.hpp"
#include "RHI/Vulkan/VulkanDevice.hpp"
#include "Utils/Debug/Debug.hpp"

namespace rhi
{
namespace
{
    Device* g_device = nullptr;
}

const char* BackendName(Backend b)
{
    return b == Backend::Vulkan ? "Vulkan" : "OpenGL";
}

bool IsDepthFormat(Format f)
{
    return f == Format::D32F || f == Format::D24S8 || f == Format::D32FS8;
}

bool HasStencil(Format f)
{
    return f == Format::D24S8 || f == Format::D32FS8;
}

bool IsCompressedFormat(Format f)
{
    switch (f) {
    case Format::BC1: case Format::BC1_SRGB: case Format::BC3: case Format::BC3_SRGB:
    case Format::BC7: case Format::BC7_SRGB:
        return true;
    default:
        return false;
    }
}

bool IsSRGBFormat(Format f)
{
    return f == Format::SRGB8 || f == Format::SRGB8_A8 || f == Format::BC1_SRGB || f == Format::BC3_SRGB
        || f == Format::BC7_SRGB;
}

size_t FormatImageSize(Format f, int w, int h)
{
    const size_t blocks = static_cast<size_t>((w + 3) / 4) * static_cast<size_t>((h + 3) / 4);
    const size_t px = static_cast<size_t>(w) * static_cast<size_t>(h);
    switch (f) {
    case Format::BC1: case Format::BC1_SRGB:  return blocks * 8;
    case Format::BC3: case Format::BC3_SRGB:
    case Format::BC7: case Format::BC7_SRGB:  return blocks * 16;
    case Format::R8:                          return px;
    case Format::RG8: case Format::R16F:      return px * 2;
    case Format::RGB8: case Format::SRGB8:    return px * 3;
    case Format::RGBA8: case Format::SRGB8_A8: case Format::RG16F: case Format::R32F: case Format::R32UI:
    case Format::D32F: case Format::D24S8:    return px * 4;
    case Format::RGBA16F: case Format::RG32F: case Format::D32FS8: return px * 8;
    case Format::RGBA32F:                     return px * 16;
    default:                                  return px * 4;
    }
}

size_t PixelSize(PixelFormat p)
{
    switch (p) {
    case PixelFormat::R8:       return 1;
    case PixelFormat::RG8:      return 2;
    case PixelFormat::RGB8:     return 3;
    case PixelFormat::RGBA8:    return 4;
    case PixelFormat::R16F:     return 2;
    case PixelFormat::RG16F:    return 4;
    case PixelFormat::RGBA16F:  return 8;
    case PixelFormat::R32F:     return 4;
    case PixelFormat::RG32F:    return 8;
    case PixelFormat::RGB32F:   return 12;
    case PixelFormat::RGBA32F:  return 16;
    case PixelFormat::Depth32F: return 4;
    case PixelFormat::R32UI:    return 4;
    default:                    return 4;
    }
}

Device* Get()
{
    return g_device;
}

Device* CreateDevice(Backend backend, const DeviceCreateInfo& info)
{
    DestroyDevice();
    Device* dev = nullptr;
    switch (backend) {
    case Backend::Vulkan: dev = CreateVulkanDevice(info); break;
    default:              dev = CreateGLDevice(info); break;
    }
    if (dev) {
        Debug::Info("RHI") << "Renderer: " << BackendName(backend) << " | " << dev->Info().renderer << "\n";
        g_device = dev;
    }
    return dev;
}

void DestroyDevice()
{
    delete g_device;
    g_device = nullptr;
}

Texture CreateTexture2D(Format format, int width, int height, int mips, const SamplerDesc& sampler,
                        PixelFormat dataFormat, const void* data, const char* debugName)
{
    TextureDesc d;
    d.type = TextureType::Tex2D;
    d.format = format;
    d.width = width;
    d.height = height;
    d.mips = mips;
    d.sampler = sampler;
    d.debugName = debugName;
    Texture t = D().CreateTexture(d);
    if (t && data) D().UploadTexture(t, 0, 0, 0, 0, width, height, dataFormat, data);
    return t;
}
}
