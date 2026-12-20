#ifndef RENDER_INCLUDES_HPP
#define RENDER_INCLUDES_HPP

// What the client-side render code shares: the RHI (no graphics API headers: only RHI/<backend> includes those),
// GLFW for the window and its key codes, glm.
#ifdef NETTFG_HEADLESS
#error "Render/RenderIncludes.hpp is client-only (RHI/GLFW/OpenAL/FreeType): headless targets (NetTFGEngineCore, GameServer) must not include it"
#endif
#include "RHI/RHI.hpp"
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#endif
