#ifndef SHADER_LOADER_HPP
#define SHADER_LOADER_HPP

#include <string>
#include "Render/RenderIncludes.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Utils/AssetManager.hpp"

class ShaderLoader {
public:
    // Registers shader source that is compiled into the engine (see DefaultShader.hpp), as opposed to the game assets packed in the .bin files. createProgram() looks a key up here before asking the AssetManager, so a Material can name a built-in shader like any other. Keys start with "engine/" to keep them apart from game asset names. Needs no RHI device; call it before the first Material that uses the key is created.
    static void registerBuiltIn(const std::string& key, const char* source);

    // GLSL has no #include: every source createProgram() compiles has its `#include "key"` lines replaced by the
    // built-in registered under that key (nested includes too). Shared GLSL libraries (e.g. the engine's environment
    // lighting, EnvLighting.hpp) are registered this way and included by the engine and game shaders alike.
    // Returns false (and logs) when a key isn't registered.
    static bool expandIncludes(std::string& code, const std::string& sourceName);

    // Cached path: looks up or compiles a program keyed on asset paths, incrementing its ref count. This is what Material should call.
    static rhi::Program createProgram(const std::string& vertexAssetKey,
        const std::string& fragmentAssetKey);

    // Releases one reference. The program stays cached at zero references for the rest of the session: every laser
    // bolt creates and destroys a Material, and deleting the program with the last bolt on screen made the next shot
    // compile it again, the cause of most in-match hitches on integrated GPUs (alpha test 2026-11-11). Programs are
    // small, and a key names one shader file of the single asset root, so a cached one never goes stale.
    static void destroyProgram(const std::string& vertexAssetKey,
        const std::string& fragmentAssetKey);

    // Same program with `preamble` injected after the fragment shader's #version line (the preamble #defines `define`).
    // Cached separately from the plain program. Returns 0 WITHOUT logging an error when the fragment source never
    // mentions `define`: that shader simply doesn't implement the variant. See GBufferVariant.hpp.
    // `preamble` goes after the #version line of the fragment shader, or of the VERTEX shader with vertexStage set;
    // that stage must mention `define`, or there is no such variant (returns 0, not an error).
    static rhi::Program createVariantProgram(const std::string& vertexAssetKey,
        const std::string& fragmentAssetKey,
        const std::string& define,
        const std::string& preamble,
        bool vertexStage = false);

    static void destroyVariantProgram(const std::string& vertexAssetKey,
        const std::string& fragmentAssetKey,
        const std::string& define);

private:
    ShaderLoader() = default; // non-instantiable

    using CacheKey = std::pair<std::string, std::string>;

    struct CacheEntry {
        rhi::Program program;
        uint32_t refCount = 0;
    };

    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const {
            size_t h1 = std::hash<std::string>{}(k.first);
            size_t h2 = std::hash<std::string>{}(k.second);
            return h1 ^ (h2 << 32) ^ (h2 >> 32);
        }
    };

    static std::unordered_map<CacheKey, CacheEntry, CacheKeyHash>& cache()
    {
        static std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> instance;
        return instance;
    }

    // Variant keys whose fragment shader turned out not to implement the define: answered with 0 at once instead of
    // decompressing and scanning both sources again for every Material (each laser bolt).
    static std::unordered_map<CacheKey, bool, CacheKeyHash>& missingVariants()
    {
        static std::unordered_map<CacheKey, bool, CacheKeyHash> instance;
        return instance;
    }

    static std::unordered_map<std::string, std::string>& builtIns()
    {
        static std::unordered_map<std::string, std::string> instance;
        return instance;
    }

    // Source for `key`: a built-in if one is registered, otherwise the game asset of that name (fromAsset = true, so the caller must unloadAsset it afterwards).
    static bool fetchSource(const std::string& key, std::string& code, bool& fromAsset);

    // Shared body of createProgram/createVariantProgram; an empty `define` means the plain program.
    static rhi::Program acquireProgram(const std::string& vertexAssetKey,
        const std::string& fragmentAssetKey,
        const std::string& define,
        const std::string& preamble,
        bool vertexStage);

    static void releaseProgram(const CacheKey& key);

    // Variants share the cache with plain programs under "<fragment>#<define>".
    static std::string variantKey(const std::string& fragmentAssetKey, const std::string& define)
    {
        return define.empty() ? fragmentAssetKey : fragmentAssetKey + "#" + define;
    }

    // Raw compilation — no caching, no asset manager involvement. `name` labels errors in the log.
    static rhi::Program compileAndLink(const std::string& vertexSource,
        const std::string& fragmentSource, const std::string& name);
};

#endif // SHADER_LOADER_HPP