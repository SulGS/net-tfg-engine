#pragma once
// OpenGL 4.3 core backend of the RHI. A thin layer: handles are the GL object names, state calls go straight to GL, so
// the renderer behaves exactly as it did when it called GL itself. Needs the window's GL context current on the
// calling thread (the render thread).

#include "RHI/RHI.hpp"

namespace rhi
{
    // Null (reason logged) if GLEW can't load the entry points or the context is older than 4.3.
    Device* CreateGLDevice(const DeviceCreateInfo& info);
}
