#ifndef APPWINDOW_HPP
#define APPWINDOW_HPP

#ifdef NETTFG_HEADLESS
#error "Platform/AppWindow.hpp is client-only (GLFW): headless targets (NetTFGEngineCore, GameServer) must not include it"
#endif

#include <GLFW/glfw3.h>
#include "RHI/RHI.hpp"
#include "Render/Render pipeline/RenderSettings.hpp"
#include <string>
#include <vector>
#include <utility>

// The game's single OS window (GLFW), created for one graphics API: an OpenGL 4.3 core context for the OpenGL backend,
// no client API for Vulkan (the RHI device makes the surface). Presenting and VSync go through the RHI device.
//
// The window is never resizable by the user: its size only comes from the settings. Windowed uses the chosen window
// resolution; Borderless and Fullscreen always cover the monitor at its native resolution.
class AppWindow {
public:
    // Null (reason logged) when GLFW or the window can't be created for that API (e.g. no OpenGL 4.3 context).
    static AppWindow* Create(int width, int height, const std::string& title, rhi::Backend api);
    ~AppWindow();

    rhi::Backend api() const { return m_api; }

    void pollEvents();
    bool shouldClose() const;
    // True while iconified (also what Alt+Tab from exclusive fullscreen does);
    // the framebuffer is 0x0 then, so callers should skip rendering.
    bool isMinimized() const;
    void close();

    void       setWindowMode(WindowMode mode);
    WindowMode getWindowMode() const;

    // Size used in Windowed mode (clamped to the monitor). Applied right away, re-centred, when already windowed;
    // otherwise remembered for the next switch back to Windowed.
    void setWindowedSize(int width, int height);

    // Native resolution of the primary monitor: the fixed size of Borderless / Fullscreen.
    static void getMonitorResolution(int& width, int& height);
    // Distinct sizes the primary monitor supports (ascending, tiny legacy modes dropped); the windowed choices.
    static std::vector<std::pair<int, int>> getAvailableResolutions();

    // Debug context / validation layers (every driver then reports errors to the log; slower). Must be called before
    // the window is created; NETTFG_GL_DEBUG=1 (OpenGL) and NETTFG_VK_DEBUG=1 (Vulkan) do the same.
    static void requestDebugContext(bool enabled) { s_debugContextRequested = enabled; }
    static bool debugContextRequested();

    // --renderer on the command line: the API to try first this launch, over the saved setting (-1 = no override).
    static void requestBackend(rhi::Backend api) { s_backendOverride = static_cast<int>(api); }
    static int  backendOverride() { return s_backendOverride; }

    // Swap interval through the RHI device. Reasserted after setWindowMode() too, since glfwSetWindowMonitor can
    // recreate the swap chain (e.g. toggling exclusive fullscreen) and silently reset the driver's interval.
    void setVSync(bool enabled);
    bool getVSync() const { return vsyncEnabled; }

    int getWidth() const;          // framebuffer size (physical pixels): the back buffer's size
    int getHeight() const;
    int getLogicalWidth() const;   // window size (logical pixels): use for UI hit-testing
    int getLogicalHeight() const;
    float getAspectRatio() const;
    GLFWwindow* getWindow() { return window; }

    bool wasResized();  // returns true once, then resets the flag

private:
    AppWindow() = default;
    bool init(int width, int height, const std::string& title, rhi::Backend api);
    void logDisplay();
    void centerWindowedPosition();

    static inline bool s_debugContextRequested = false;
    static inline int  s_backendOverride = -1;

    rhi::Backend m_api = rhi::Backend::OpenGL;
    GLFWwindow* window = nullptr;

    int currentWidth = 0;   // framebuffer size (physical pixels)
    int currentHeight = 0;
    int logicalWidth = 0;   // window size (logical pixels): matches glfwGetCursorPos
    int logicalHeight = 0;
    bool resized = false;

    // Windowed position/size. The size is the window resolution setting; the position is remembered so leaving
    // fullscreen puts the window back where it was (refreshed just before leaving Windowed).
    int windowedX = 0;
    int windowedY = 0;
    int windowedWidth = 0;
    int windowedHeight = 0;

    bool vsyncEnabled = false;
};

#endif // APPWINDOW_HPP
