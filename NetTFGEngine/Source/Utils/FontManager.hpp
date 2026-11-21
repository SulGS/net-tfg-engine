#ifndef FONTMANAGER_HPP
#define FONTMANAGER_HPP

#ifdef NETTFG_HEADLESS
#error "Utils/FontManager.hpp is client-only (OpenGL/GLFW/OpenAL/FreeType/SOIL): headless targets (NetTFGEngineCore, GameServer) must not include it"
#endif

#include <GL/glew.h>
#include <glm/glm.hpp>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <array>
#include <map>
#include <string>

struct Character {
    GLuint textureID;   // The font's atlas (the same texture for every glyph of a font)
    glm::ivec2 size;    // Size of glyph
    glm::ivec2 bearing; // Offset from baseline to left/top of glyph
    GLuint advance;     // Horizontal offset to advance to next glyph
    glm::vec4 uv;       // Its rectangle in the atlas: u0, v0 (glyph top-left), u1, v1 (bottom-right)
};

// One loaded font: every glyph in ONE texture (the atlas), so a whole string, or a whole UI, draws in one call instead
// of one draw and one texture bind per glyph. Glyphs are U+0000-U+00FF (ASCII + Latin-1), indexed directly.
struct Font {
    GLuint atlas = 0;
    int atlasWidth = 0;
    int atlasHeight = 0;
    float capHeight = 48.0f;   // loaded height of 'H' (or 'A'): what UIText::fontSize and WorldText::height scale to
    std::array<Character, 256> glyphs{};
    std::array<bool, 256> present{};

    // Glyph for a codepoint; '?' when the font doesn't have it; null if not even that.
    const Character* Get(char32_t c) const {
        if (c < 256 && present[c]) return &glyphs[c];
        return present[U'?'] ? &glyphs[U'?'] : nullptr;
    }
};

class FontManager {
public:
    FontManager();
    ~FontManager();

    // quiet: a font that fails to open is not logged as an error (the caller has more candidates to try).
    bool LoadFont(const std::string& fontName, const std::string& fontPath, unsigned int fontSize, bool quiet = false);
    // The font, looked up once per string by callers that lay out text (null if not loaded).
    const Font* GetFont(const std::string& fontName) const;
    // Glyph for a Unicode codepoint; '?' when the font doesn't have it loaded. Text is UTF-8:
    // walk it with Utf8::Next / Utf8::Decode, never byte by byte.
    const Character* GetCharacter(const std::string& fontName, char32_t c) const;
    // A plain char would sign-extend UTF-8 bytes into bogus codepoints; use U'x' literals.
    const Character* GetCharacter(const std::string& fontName, char c) const = delete;
    bool HasFont(const std::string& fontName) const;
    glm::vec2 MeasureText(const std::string& fontName, const std::string& text, float scale = 1.0f) const;

private:
    FT_Library ft;
    std::map<std::string, Font> fonts;
};

#endif // FONTMANAGER_HPP
