#pragma once
// Vulkan 1.2 backend of the RHI (needs VK_KHR_dynamic_rendering and VK_KHR_synchronization2, core in 1.3). It emulates
// the GL model the RHI exposes: render passes opened and closed around draws, barriers and layout transitions inserted
// from tracked resource state, per-program loose-uniform blocks, texture-unit tables resolved into descriptor sets at
// draw time, mid-frame buffer updates renamed. Offscreen images keep GL's orientation; Present flips into the swapchain.

#include "RHI/RHI.hpp"

namespace rhi
{
    // Null (reason logged) when there is no Vulkan loader/driver, no suitable GPU or a missing feature: the caller
    // falls back to OpenGL.
    Device* CreateVulkanDevice(const DeviceCreateInfo& info);
}
