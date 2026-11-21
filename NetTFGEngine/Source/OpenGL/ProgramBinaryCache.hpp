#pragma once
// PROGRAM BINARY CACHE. Every launch (and every render re-init) used to compile and link all ~40 programs from source on
// the render thread: hundreds of ms, seconds on integrated GPUs ("Compilando shaders"). Linked programs are now saved
// with glGetProgramBinary under the user data folder and loaded back with glProgramBinary the next time.
//
// Key: a hash of the driver (GL_VENDOR, GL_RENDERER, GL_VERSION: a driver update changes the version string) and of every
// stage's type and full source (defines and includes already expanded), so any change to either just misses. A binary
// the driver refuses (it may, after an update) is deleted and the program is built from source again.
//
// Uniform values are not part of a binary (they reset on load): everything here sets its uniforms after creation.
// Render thread only.

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
#include <filesystem>
#include "OpenGL/OpenGLIncludes.hpp"
#include "Utils/UserDataPath.hpp"
#include "Utils/Debug/Debug.hpp"

namespace ProgramBinaryCache
{
    struct Stage { GLenum type; const std::string* source; };

    inline uint64_t Fnv(uint64_t h, const void* data, size_t n)
    {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
        return h;
    }

    inline const std::string& DriverId()
    {
        static std::string id;
        if (id.empty()) {
            auto str = [](GLenum e) { const GLubyte* s = glGetString(e); return s ? std::string(reinterpret_cast<const char*>(s)) : std::string(); };
            id = str(GL_VENDOR) + "|" + str(GL_RENDERER) + "|" + str(GL_VERSION);
        }
        return id;
    }

    inline bool Supported()
    {
        static int formats = -1;
        if (formats < 0) {
            GLint n = 0;
            glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
            formats = n;
        }
        return formats > 0;
    }

    // Lets the driver compile on its own threads (KHR/ARB_parallel_shader_compile), once per context.
    inline void EnableParallelCompile()
    {
        static bool done = false;
        if (done) return;
        done = true;
        if (GLEW_KHR_parallel_shader_compile && glMaxShaderCompilerThreadsKHR)
            glMaxShaderCompilerThreadsKHR(0xFFFFFFFFu);
        else if (GLEW_ARB_parallel_shader_compile && glMaxShaderCompilerThreadsARB)
            glMaxShaderCompilerThreadsARB(0xFFFFFFFFu);
    }

    inline uint64_t Key(const std::vector<Stage>& stages)
    {
        uint64_t h = 14695981039346656037ull;
        const std::string& d = DriverId();
        h = Fnv(h, d.data(), d.size());
        for (const Stage& s : stages) {
            h = Fnv(h, &s.type, sizeof(s.type));
            const uint64_t len = s.source->size();
            h = Fnv(h, &len, sizeof(len));
            h = Fnv(h, s.source->data(), s.source->size());
        }
        return h;
    }

    inline std::filesystem::path FileFor(uint64_t key)
    {
        const std::filesystem::path dir = UserDataPath::Directory();
        if (dir.empty()) return {};
        char name[32];
        std::snprintf(name, sizeof(name), "%016llx.bin", static_cast<unsigned long long>(key));
        return dir / "shader_cache" / name;
    }

    constexpr uint32_t kMagic = 0x4250544Eu;   // "NTPB"

    // The cached program for `key`, or 0 (no file, or the driver refused it: the file is then removed).
    inline GLuint TryLoad(uint64_t key)
    {
        if (!Supported()) return 0;
        const std::filesystem::path path = FileFor(key);
        if (path.empty()) return 0;
        std::ifstream f(path, std::ios::binary);
        if (!f) return 0;

        uint32_t magic = 0, format = 0, length = 0;
        f.read(reinterpret_cast<char*>(&magic), 4);
        f.read(reinterpret_cast<char*>(&format), 4);
        f.read(reinterpret_cast<char*>(&length), 4);
        std::vector<char> data(length);
        if (magic != kMagic || length == 0 || !f.read(data.data(), length)) {
            f.close();
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return 0;
        }
        f.close();

        GLuint program = glCreateProgram();
        glProgramBinary(program, format, data.data(), static_cast<GLsizei>(length));
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(program);
            std::error_code ec;
            std::filesystem::remove(path, ec);
            Debug::Info("ProgramBinaryCache") << "Cached binary refused by the driver, rebuilding: " << path.filename().string() << "\n";
            return 0;
        }
        return program;
    }

    // Call before glLinkProgram so the driver keeps the binary around.
    inline void MarkRetrievable(GLuint program)
    {
        if (Supported()) glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }

    // Saves a successfully linked program under `key`.
    inline void Store(GLuint program, uint64_t key)
    {
        if (!Supported()) return;
        const std::filesystem::path path = FileFor(key);
        if (path.empty()) return;

        GLint length = 0;
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) return;
        std::vector<char> data(static_cast<size_t>(length));
        GLenum format = 0;
        GLsizei written = 0;
        glGetProgramBinary(program, length, &written, &format, data.data());
        if (written <= 0) return;

        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        // Written next to it and renamed, so a crash mid-write never leaves a truncated binary under the real name.
        const std::filesystem::path tmp = path.string() + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) return;
            const uint32_t magic = kMagic, fmt = format, len = static_cast<uint32_t>(written);
            f.write(reinterpret_cast<const char*>(&magic), 4);
            f.write(reinterpret_cast<const char*>(&fmt), 4);
            f.write(reinterpret_cast<const char*>(&len), 4);
            f.write(data.data(), written);
            if (!f) return;
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) std::filesystem::remove(tmp, ec);
    }
}
