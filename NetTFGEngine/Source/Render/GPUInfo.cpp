// GPUInfo (see GPUInfo.hpp). On Windows ask DXGI for the adapter of the RHI device's vendor: neither API's own query is
// reliable there (the Radeon 520's GL driver exposes neither GL_ATI_meminfo nor GL_NVX_gpu_memory_info). Integrated
// GPUs report a small dedicated carve-out and use system memory: half of their shared memory counts too. Elsewhere the
// backend's own figure (Vulkan: device-local heap; OpenGL: NVX, GLX_MESA_query_renderer, ATI_meminfo). Before, Linux
// had no query at all and always assumed 256 MB (alpha test 2026-11-11: 16 shadow lights at 512 on a 6 GB NVIDIA).

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#pragma comment(lib, "dxgi.lib")
#endif

#include <string>
#include "Render/GPUInfo.hpp"
#include "RHI/RHI.hpp"
#include "Utils/Debug/Debug.hpp"

namespace
{
    const rhi::DeviceInfo* Info() { return rhi::Get() ? &rhi::D().Info() : nullptr; }

    bool Contains(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

    // -1 = the name doesn't say, 0 = dedicated, 1 = integrated.
    int IntegratedFromName(const std::string& renderer)
    {
        if (Contains(renderer, "NVIDIA") || Contains(renderer, "GeForce") || Contains(renderer, "Quadro") || Contains(renderer, "RTX"))
            return 0;
        if (Contains(renderer, "Intel"))
            return Contains(renderer, "Arc") ? 0 : 1;
        if (Contains(renderer, "Radeon") || Contains(renderer, "AMD")) {
            // Discrete Radeons carry a series in the name (RX 5500M, Pro W6600, R9 ...); APUs are "Radeon(TM) Graphics",
            // "Radeon Graphics (radeonsi, renoir...)", "Radeon Vega 8", "Radeon 610M/780M".
            if (Contains(renderer, " RX ") || Contains(renderer, "RX ") || Contains(renderer, " Pro ") || Contains(renderer, " R9 ")
                || Contains(renderer, " R7 ") || Contains(renderer, "FirePro"))
                return 0;
            return 1;
        }
        return -1;
    }

#ifdef _WIN32
    struct DxgiInfo { long long bytes = 0; long long dedicated = 0; };

    DxgiInfo QueryDxgi()
    {
        DxgiInfo out;
        UINT wantId = 0;
        if (const rhi::DeviceInfo* info = Info()) wantId = info->vendorId;

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
            return out;

        DxgiInfo best, bestAny;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                DxgiInfo info;
                info.dedicated = static_cast<long long>(desc.DedicatedVideoMemory);
                info.bytes = info.dedicated;
                if (info.dedicated < (512LL << 20))
                    info.bytes += static_cast<long long>(desc.SharedSystemMemory) / 2;
                if (desc.VendorId == wantId && info.bytes > best.bytes) best = info;
                if (info.bytes > bestAny.bytes) bestAny = info;
            }
            adapter->Release();
        }
        factory->Release();
        return best.bytes > 0 ? best : bestAny;
    }

    const DxgiInfo& Dxgi()
    {
        static const DxgiInfo info = QueryDxgi();
        return info;
    }
#endif
}

namespace GPUInfo
{
    std::string RendererName()
    {
        static const std::string name = Info() ? Info()->renderer : std::string();
        return name;
    }

    long long VideoMemoryBytes()
    {
        static long long cached = -1;
        if (cached >= 0) return cached;
        cached = 0;
        const char* source = "unknown";

#ifdef _WIN32
        cached = Dxgi().bytes;
        source = "DXGI";
#endif
        if (cached <= 0 && Info() && Info()->videoMemoryBytes > 0) {
            cached = Info()->videoMemoryBytes;
            source = rhi::BackendName(Info()->backend);
        }
        if (cached < 0) cached = 0;
        Debug::Info("RenderSystem") << "Video memory (" << source << "): " << (cached >> 20) << " MB\n";
        return cached;
    }

    bool IsIntegrated()
    {
        static int cached = -1;
        if (cached >= 0) return cached == 1;

        // The backend first when it knows (Vulkan's device type), then the name: a hybrid laptop has two AMD adapters,
        // and DXGI can't tell which one runs this device.
        int integrated = -1;
        if (Info() && Info()->integratedKnown) integrated = Info()->integrated ? 1 : 0;
        if (integrated < 0) integrated = IntegratedFromName(RendererName());
#ifdef _WIN32
        if (integrated < 0)
            integrated = (Dxgi().dedicated > 0 && Dxgi().dedicated < (512LL << 20)) ? 1 : 0;
#endif
        cached = integrated == 1 ? 1 : 0;
        return cached == 1;
    }
}
