#include "FontManager.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Utils/Utf8.hpp"
#include <algorithm>
#include <vector>

FontManager::FontManager() {
    if (FT_Init_FreeType(&ft)) {
        Debug::Error("FontManager") << "ERROR: Could not init FreeType Library" << "\n";
    }
}

FontManager::~FontManager() {
    for (auto& [fontName, font] : fonts) {
        if (font.atlas) glDeleteTextures(1, &font.atlas);
    }

    FT_Done_FreeType(ft);
}

bool FontManager::LoadFont(const std::string& fontName, const std::string& fontPath, unsigned int fontSize, bool quiet) {

	if (fonts.find(fontName) != fonts.end()) {
		Debug::Warning("FontManager") << "Font already loaded: " << fontName << "\n";
		return true;
	}

    FT_Face face;
    if (FT_New_Face(ft, fontPath.c_str(), 0, &face)) {
        if (quiet)
            Debug::Info("FontManager") << "Font not usable, trying the next one: " << fontPath << "\n";
        else
            Debug::Error("FontManager") << "ERROR: Failed to load font: " << fontPath << "\n";
        return false;
    }

    FT_Set_Pixel_Sizes(face, 0, fontSize);

    // ASCII plus Latin-1 (U+00A0-U+00FF: accented vowels, n with tilde, inverted marks), which covers Spanish text.
    // Rendered into CPU bitmaps first, then packed in rows (shelves) into one atlas.
    struct Bitmap { char32_t c; int w, h; std::vector<unsigned char> pixels; };
    std::vector<Bitmap> bitmaps;
    Font font;
    auto render = [&](char32_t c) {
        if (FT_Load_Char(face, c, FT_LOAD_RENDER)) {
            Debug::Error("FontManager") << "ERROR: Failed to load Glyph for character U+" << std::hex
                << static_cast<uint32_t>(c) << std::dec << "\n";
            return;
        }
        const FT_Bitmap& bm = face->glyph->bitmap;
        Bitmap b{ c, static_cast<int>(bm.width), static_cast<int>(bm.rows), {} };
        b.pixels.resize(static_cast<size_t>(b.w) * b.h);
        for (int y = 0; y < b.h; ++y)
            std::copy_n(bm.buffer + static_cast<ptrdiff_t>(y) * bm.pitch, b.w, b.pixels.begin() + static_cast<ptrdiff_t>(y) * b.w);
        Character& ch = font.glyphs[c];
        ch.size = glm::ivec2(b.w, b.h);
        ch.bearing = glm::ivec2(face->glyph->bitmap_left, face->glyph->bitmap_top);
        ch.advance = static_cast<GLuint>(face->glyph->advance.x);
        font.present[c] = true;
        bitmaps.push_back(std::move(b));
    };
    for (char32_t c = 0; c < 128; c++) render(c);
    for (char32_t c = 0xA0; c <= 0xFF; c++) render(c);
    FT_Done_Face(face);

    // Shelf packing, tallest first. 2 px of empty border around each glyph: linear filtering at a scaled-down size
    // must not pull in the neighbour's coverage.
    constexpr int kPad = 2;
    const int atlasW = 1024;
    std::vector<size_t> order(bitmaps.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return bitmaps[a].h > bitmaps[b].h; });
    std::vector<glm::ivec2> place(bitmaps.size());
    int x = kPad, y = kPad, shelfH = 0;
    for (size_t i : order) {
        const Bitmap& b = bitmaps[i];
        if (x + b.w + kPad > atlasW) { x = kPad; y += shelfH + kPad; shelfH = 0; }
        place[i] = glm::ivec2(x, y);
        x += b.w + kPad;
        shelfH = std::max(shelfH, b.h);
    }
    int atlasH = 1;
    while (atlasH < y + shelfH + kPad) atlasH <<= 1;

    std::vector<unsigned char> atlas(static_cast<size_t>(atlasW) * atlasH, 0);
    for (size_t i = 0; i < bitmaps.size(); ++i) {
        const Bitmap& b = bitmaps[i];
        for (int row = 0; row < b.h; ++row)
            std::copy_n(b.pixels.begin() + static_cast<ptrdiff_t>(row) * b.w, b.w,
                atlas.begin() + static_cast<ptrdiff_t>(place[i].y + row) * atlasW + place[i].x);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glGenTextures(1, &font.atlas);
    glBindTexture(GL_TEXTURE_2D, font.atlas);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, atlasW, atlasH, 0, GL_RED, GL_UNSIGNED_BYTE, atlas.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    font.atlasWidth = atlasW;
    font.atlasHeight = atlasH;
    for (size_t i = 0; i < bitmaps.size(); ++i) {
        Character& ch = font.glyphs[bitmaps[i].c];
        ch.textureID = font.atlas;
        ch.uv = glm::vec4(
            static_cast<float>(place[i].x) / atlasW, static_cast<float>(place[i].y) / atlasH,
            static_cast<float>(place[i].x + bitmaps[i].w) / atlasW, static_cast<float>(place[i].y + bitmaps[i].h) / atlasH);
    }
    const Character* ref = font.present[U'H'] ? &font.glyphs[U'H'] : (font.present[U'A'] ? &font.glyphs[U'A'] : nullptr);
    font.capHeight = (ref && ref->size.y > 0) ? static_cast<float>(ref->size.y) : 48.0f;

    fonts[fontName] = font;

    Debug::Info("FontManager") << "Loaded font: " << fontName << " from " << fontPath << " (atlas " << atlasW << "x"
        << atlasH << ", " << bitmaps.size() << " glyphs)\n";
    return true;
}

const Font* FontManager::GetFont(const std::string& fontName) const {
    auto it = fonts.find(fontName);
    return it == fonts.end() ? nullptr : &it->second;
}

const Character* FontManager::GetCharacter(const std::string& fontName, char32_t c) const {
    const Font* font = GetFont(fontName);
    return font ? font->Get(c) : nullptr;
}

bool FontManager::HasFont(const std::string& fontName) const {
    return fonts.find(fontName) != fonts.end();
}

glm::vec2 FontManager::MeasureText(const std::string& fontName, const std::string& text, float scale) const {
    const Font* font = GetFont(fontName);
    if (!font) return glm::vec2(0.0f);

    float width = 0.0f;
    float maxHeight = 0.0f;
    for (size_t i = 0; i < text.size();) {
        if (const Character* ch = font->Get(Utf8::Next(text, i))) {
            width += (ch->advance >> 6) * scale;
            maxHeight = std::max(maxHeight, static_cast<float>(ch->size.y) * scale);
        }
    }

    return glm::vec2(width, maxHeight);
}
