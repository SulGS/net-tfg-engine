#include "UIRenderSystem.hpp"
#include <iostream>
#include <algorithm>
#include <cmath>
#include "Utils/Debug/Debug.hpp"
#include "Utils/AssetManager.hpp"
#include "Utils/Utf8.hpp"

// The whole UI is drawn through ONE program from one dynamic vertex buffer: solid quads, images and text glyphs are
// all quads with a colour and a mode, appended in painter's order and drawn together until the texture or the clip
// rectangle changes (UIRenderSystem::Flush). It used to be a draw (and a glBufferSubData and several
// glGetUniformLocation) per glyph and per quad: hundreds to thousands of draws in the settings menu.
const char* uiBatchVertexShader = R"(
#version 330 core
layout (location = 0) in vec2 aPos;
layout (location = 1) in vec2 aTexCoord;
layout (location = 2) in vec4 aColor;
layout (location = 3) in float aMode;   // 0 = solid colour, 1 = RGBA image, 2 = glyph (coverage in R)

uniform mat4 uProjection;

out vec2 TexCoord;
out vec4 Color;
flat out int Mode;

void main() {
    gl_Position = uProjection * vec4(aPos, 0.0, 1.0);
    TexCoord = aTexCoord;
    Color = aColor;
    Mode = int(aMode + 0.5);
}
)";

const char* uiBatchFragmentShader = R"(
#version 330 core
in vec2 TexCoord;
in vec4 Color;
flat in int Mode;
out vec4 FragColor;

uniform sampler2D uTexture;

void main() {
    if (Mode == 1)      FragColor = texture(uTexture, TexCoord) * Color;
    else if (Mode == 2) FragColor = vec4(Color.rgb, Color.a * texture(uTexture, TexCoord).r);
    else                FragColor = Color;
}
)";

UIRenderSystem::UIRenderSystem(int refWidth, int refHeight)
    : refWidth(refWidth)
    , refHeight(refHeight)
    , screenWidth(refWidth)
    , screenHeight(refHeight)
    , mousePosition(0.0f)
    , mouseDown(false)
    , hoveredButton(0)
    , pressedButton(0)
    , fontManager(std::make_unique<FontManager>())
{
    drawsFrame = true;
    InitializeShaders();
    InitializeBatch();
    UpdateProjection();
}

UIRenderSystem::~UIRenderSystem() {
    glDeleteVertexArrays(1, &batchVAO);
    glDeleteBuffers(1, &batchVBO);
    glDeleteProgram(batchProgram);
}

bool UIRenderSystem::LoadFont(const std::string& fontName, const std::string& fontPath, unsigned int fontSize, bool quiet) {
    return fontManager->LoadFont(fontName, fontPath, fontSize, quiet);
}

void UIRenderSystem::Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) {
    GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
    GLboolean blend = glIsEnabled(GL_BLEND);
    GLint blendSrc, blendDst;
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrc);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDst);

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    batchTexture = 0;
    batchVertices.clear();

    std::vector<std::tuple<Entity, UIElement*, int>> uiElements;

    auto query = entityManager.CreateQuery<UIElement>();
    for (auto [entity, element] : query) {
        if (element->isVisible) {
            uiElements.push_back({ entity, element, element->layer });
        }
    }

    // Sort by layer (lower layers rendered first)
    std::sort(uiElements.begin(), uiElements.end(),
        [](const auto& a, const auto& b) {
            return std::get<2>(a) < std::get<2>(b);
        });

    // Open dropdown popups are deferred to a second pass so they are never
    // covered by elements on higher layers.
    std::vector<std::pair<const UIElement*, const UIDropdown*>> openDropdowns;
    const UIElement* navFocusedElement = nullptr;

    Entity navFocusedEntity = 0;

    for (const auto& [entity, element, layer] : uiElements) {
        // Scroll view children: skipped when scrolled fully out of their viewport, clipped to it otherwise.
        glm::vec4 clip;
        const bool clipped = UIScroll::GetClipRect(entityManager, entity, refWidth, refHeight, clip);
        if (clipped) {
            if (UIScroll::IsFullyClipped(entityManager, entity, refWidth, refHeight)) continue;
            BeginClip(clip);
        }

        if (element->navFocused) { navFocusedElement = element; navFocusedEntity = entity; }

        UIButton* button = entityManager.GetComponent<UIButton>(entity);
        if (button) {
            UpdateButton(entity, element, button);
            RenderUIButton(entity, element, button);
        }

        UIImage* image = entityManager.GetComponent<UIImage>(entity);
        if (image) {
            if (!image->isLoaded) {
                auto reqBuffer = AssetManager::instance().loadAsset<TextureID>(image->texturePath);
                if (!reqBuffer)
                {
                    Debug::Error("UIRenderSystem") << "Failed to load texture: " << image->texturePath << "\n";
                }
                else
                {
                    image->textureID = reqBuffer->value;
                    image->isLoaded = true;
                }
            }

            if (image->isLoaded) {
                RenderUIImage(element, image);
            }
        }

        UIText* text = entityManager.GetComponent<UIText>(entity);
        if (text) {
            RenderUIText(element, text);
        }

        UITextField* textField = entityManager.GetComponent<UITextField>(entity);
        if (textField) {
            RenderUITextField(element, textField);
        }

        UISlider* slider = entityManager.GetComponent<UISlider>(entity);
        if (slider) {
            RenderUISlider(element, slider);
        }

        // Header now; popup list is rendered in the second pass below.
        UIDropdown* dropdown = entityManager.GetComponent<UIDropdown>(entity);
        if (dropdown) {
            RenderUIDropdown(element, dropdown);
            if (dropdown->isOpen && !dropdown->options.empty()) {
                openDropdowns.push_back({ element, dropdown });
            }
        }

        if (clipped) EndClip();

        // The bar of a scroll view, at the view's own layer (keep it above its children's).
        UIScrollView* scrollView = entityManager.GetComponent<UIScrollView>(entity);
        if (scrollView) {
            RenderScrollBar(element, scrollView);
        }
    }

    // Keyboard/gamepad focus (UIUpdateSystem): a ring just outside the element, over the rest of the UI.
    if (navFocusedElement) {
        glm::vec4 clip;
        const bool clipped = UIScroll::GetClipRect(entityManager, navFocusedEntity, refWidth, refHeight, clip);
        if (clipped) BeginClip(clip);
        const float gap = 4.0f;
        const glm::vec2 pos = navFocusedElement->GetScreenPosition(refWidth, refHeight) - glm::vec2(gap);
        RenderBorder(pos, navFocusedElement->size + glm::vec2(2.0f * gap),
            glm::vec4(1.0f, 0.78f, 0.2f, navFocusedElement->opacity), 3.0f);
        if (clipped) EndClip();
    }

    // Second pass: open dropdown lists on top of everything else
    for (const auto& [element, dropdown] : openDropdowns) {
        RenderUIDropdownList(element, dropdown);
    }

    Flush();
    glUseProgram(0);

    if (depthTest) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);

    if (!blend) glDisable(GL_BLEND);
    glBlendFunc(blendSrc, blendDst);
}

void UIRenderSystem::UpdateScreenSize(int width, int height) {
    screenWidth = width;
    screenHeight = height;
    UpdateProjection();
}

void UIRenderSystem::OnMouseMove(float x, float y) {
    mousePosition = glm::vec2(x, y);
}

void UIRenderSystem::OnMouseDown(float x, float y) {
    mousePosition = glm::vec2(x, y);
    mouseDown = true;
}

void UIRenderSystem::OnMouseUp(float x, float y) {
    mousePosition = glm::vec2(x, y);
    mouseDown = false;
}

void UIRenderSystem::InitializeShaders() {
    batchProgram = CreateShaderProgram();
    locBatchProjection = glGetUniformLocation(batchProgram, "uProjection");
    locBatchTexture = glGetUniformLocation(batchProgram, "uTexture");
}

void UIRenderSystem::InitializeBatch() {
    glGenVertexArrays(1, &batchVAO);
    glGenBuffers(1, &batchVBO);

    glBindVertexArray(batchVAO);
    glBindBuffer(GL_ARRAY_BUFFER, batchVBO);
    batchCapacityVertices = 6 * 1024;
    glBufferData(GL_ARRAY_BUFFER, batchCapacityVertices * kFloatsPerVertex * sizeof(float), nullptr, GL_DYNAMIC_DRAW);

    const GLsizei stride = kFloatsPerVertex * sizeof(float);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, (void*)(4 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, (void*)(8 * sizeof(float)));

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void UIRenderSystem::PushQuad(const glm::vec2& p0, const glm::vec2& p1, const glm::vec2& uv0, const glm::vec2& uv1,
    const glm::vec4& color, GLuint texture, float mode) {
    // A different texture can't share the draw: send what is queued first. Solid quads fit any batch.
    if (texture && batchTexture && texture != batchTexture) Flush();
    if (texture) batchTexture = texture;

    // Two triangles, (p0, uv0) = top-left corner, (p1, uv1) = bottom-right.
    const float v[6][4] = {
        { p0.x, p1.y, uv0.x, uv1.y }, { p1.x, p0.y, uv1.x, uv0.y }, { p0.x, p0.y, uv0.x, uv0.y },
        { p0.x, p1.y, uv0.x, uv1.y }, { p1.x, p1.y, uv1.x, uv1.y }, { p1.x, p0.y, uv1.x, uv0.y },
    };
    for (const auto& c : v)
        batchVertices.insert(batchVertices.end(), { c[0], c[1], c[2], c[3], color.r, color.g, color.b, color.a, mode });
}

void UIRenderSystem::Flush() {
    if (batchVertices.empty()) return;
    const size_t count = batchVertices.size() / kFloatsPerVertex;

    glUseProgram(batchProgram);
    glUniformMatrix4fv(locBatchProjection, 1, GL_FALSE, glm::value_ptr(projection));
    glUniform1i(locBatchTexture, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, batchTexture);

    glBindVertexArray(batchVAO);
    glBindBuffer(GL_ARRAY_BUFFER, batchVBO);
    if (count > batchCapacityVertices) batchCapacityVertices = std::max(count, batchCapacityVertices * 2);
    // Orphaned every time: the previous batch may still be in flight.
    glBufferData(GL_ARRAY_BUFFER, batchCapacityVertices * kFloatsPerVertex * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0, batchVertices.size() * sizeof(float), batchVertices.data());
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(count));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);

    batchVertices.clear();
    batchTexture = 0;
}

UIRenderSystem::TextLine UIRenderSystem::LayoutText(const Font& font, const std::string& text, float scale) const {
    TextLine line;
    line.glyphs.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const Character* ch = font.Get(Utf8::Next(text, i));
        if (!ch) continue;
        line.glyphs.push_back(ch);
        line.width += (ch->advance >> 6) * scale;
        line.maxBearingY = std::max(line.maxBearingY, static_cast<float>(ch->bearing.y));
        line.top = std::max(line.top, ch->bearing.y * scale);
        line.bottom = std::min(line.bottom, (ch->bearing.y - ch->size.y) * scale);
    }
    return line;
}

float UIRenderSystem::PushTextLine(const TextLine& line, float cursorX, float baselineY, float scale, const glm::vec4& color) {
    for (const Character* ch : line.glyphs) {
        if (ch->size.x > 0 && ch->size.y > 0) {
            // FreeType baseline: bearing.y is the distance from the baseline UP to the glyph top.
            const float xpos = cursorX + ch->bearing.x * scale;
            const float ypos = baselineY - ch->bearing.y * scale;
            PushQuad(glm::vec2(xpos, ypos), glm::vec2(xpos + ch->size.x * scale, ypos + ch->size.y * scale),
                glm::vec2(ch->uv.x, ch->uv.y), glm::vec2(ch->uv.z, ch->uv.w), color, ch->textureID, 2.0f);
        }
        // Advance is in 1/64th of pixels.
        cursorX += (ch->advance >> 6) * scale;
    }
    return cursorX;
}

void UIRenderSystem::UpdateProjection() {
    // Ortho over reference dimensions. The GPU viewport stretches reference-space
    // geometry to fill the actual screen automatically.
    projection = glm::ortho(0.0f, (float)refWidth, (float)refHeight, 0.0f, -1.0f, 1.0f);
}

void UIRenderSystem::RenderUIImage(const UIElement* element, const UIImage* image) {
    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);
    glm::vec4 color = image->color * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);

    RenderQuad(pos, element->size, color, image->textureID, image->uvRect);
}

void UIRenderSystem::RenderUIText(const UIElement* element, const UIText* text) {
    if (text->text.empty()) return;

    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);

    const Font* font = fontManager ? fontManager->GetFont(text->fontName) : nullptr;
    if (!font) {
        // Fallback: draw placeholder
        glm::vec4 color = text->color * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);
        RenderQuad(pos, element->size, color);
        return;
    }

    // Fonts are loaded at one size (e.g. 48 px): fontSize is the wanted height of a capital letter.
    const float scale = text->fontSize / font->capHeight;
    const TextLine line = LayoutText(*font, text->text, scale);
    const glm::vec4 textColor = text->color * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);

    // Horizontal alignment inside the element's rectangle (LEFT starts at its left edge), the same as RenderTextInRect.
    float cursorX = pos.x;
    if (text->align != UITextAlign::LEFT) {
        const float spare = element->size.x - line.width;
        cursorX += (text->align == UITextAlign::CENTER) ? spare * 0.5f : spare;
    }

    // Consistent baseline from the tallest glyph; with a height, the text is centred vertically in it.
    float baselineY = pos.y + line.maxBearingY * scale;
    if (element->size.y > 0.0f) {
        const float totalTextHeight = line.top - line.bottom;
        baselineY = pos.y + (element->size.y - totalTextHeight) * 0.5f + line.top;
    }

    PushTextLine(line, cursorX, baselineY, scale, textColor);
}

void UIRenderSystem::RenderUIButton(Entity entity, const UIElement* element, const UIButton* button) {
    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);

    glm::vec4 bgColor = button->GetCurrentColor() * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);
    RenderQuad(pos, element->size, bgColor);

    // Render border (as a slightly larger quad behind)
    glm::vec4 borderColor = button->GetCurrentBorderColor() * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);
    float borderWidth = 2.0f;

    // Top border
    RenderQuad(glm::vec2(pos.x, pos.y - borderWidth),
        glm::vec2(element->size.x, borderWidth), borderColor);
    // Bottom border
    RenderQuad(glm::vec2(pos.x, pos.y + element->size.y),
        glm::vec2(element->size.x, borderWidth), borderColor);
    // Left border
    RenderQuad(glm::vec2(pos.x - borderWidth, pos.y),
        glm::vec2(borderWidth, element->size.y), borderColor);
    // Right border
    RenderQuad(glm::vec2(pos.x + element->size.x, pos.y),
        glm::vec2(borderWidth, element->size.y), borderColor);

    glm::vec2 textPos = pos + glm::vec2(button->padding, button->padding);
    glm::vec2 textAreaSize = element->size - glm::vec2(button->padding * 2.0f);

    std::string displayText = button->text;

    if (displayText.empty()) {
        return;
    }

    const Font* font = fontManager ? fontManager->GetFont(button->fontName) : nullptr;
    if (!font) {
        return;
    }

    const float scale = button->fontSize / font->capHeight;
    const TextLine line = LayoutText(*font, displayText, scale);
    const glm::vec4 renderColor = button->textColor * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);

    // Center text horizontally and vertically in the text area
    const float baselineY = textPos.y + (textAreaSize.y + line.maxBearingY * scale) * 0.5f;
    const float cursorX = textPos.x + (textAreaSize.x - line.width) * 0.5f;
    PushTextLine(line, cursorX, baselineY, scale, renderColor);
}

void UIRenderSystem::RenderQuad(const glm::vec2& position, const glm::vec2& size,
    const glm::vec4& color, GLuint textureID,
    const glm::vec4& uvRect) {
    // uvRect: xy = offset, zw = size of the texture's part shown (UIImage::uvRect); the quad's top edge shows v = y + w
    // (images are uploaded bottom row first).
    const glm::vec2 uv0(uvRect.x, uvRect.y + uvRect.w);
    const glm::vec2 uv1(uvRect.x + uvRect.z, uvRect.y);
    PushQuad(position, position + size, uv0, uv1, color, textureID, textureID ? 1.0f : 0.0f);
}

void UIRenderSystem::RenderUITextField(const UIElement* element, const UITextField* textField) {
    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);

    glm::vec4 bgColor = textField->GetCurrentBackgroundColor() * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);
    RenderQuad(pos, element->size, bgColor);

    // Render border (as a slightly larger quad behind)
    glm::vec4 borderColor = textField->GetCurrentBorderColor() * glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);
    float borderWidth = 2.0f;

    // Top border
    RenderQuad(glm::vec2(pos.x, pos.y - borderWidth),
        glm::vec2(element->size.x, borderWidth), borderColor);
    // Bottom border
    RenderQuad(glm::vec2(pos.x, pos.y + element->size.y),
        glm::vec2(element->size.x, borderWidth), borderColor);
    // Left border
    RenderQuad(glm::vec2(pos.x - borderWidth, pos.y),
        glm::vec2(borderWidth, element->size.y), borderColor);
    // Right border
    RenderQuad(glm::vec2(pos.x + element->size.x, pos.y),
        glm::vec2(borderWidth, element->size.y), borderColor);

    glm::vec2 textPos = pos + glm::vec2(textField->padding, textField->padding);
    glm::vec2 textAreaSize = element->size - glm::vec2(textField->padding * 2.0f);

    std::string displayText = textField->GetDisplayText();
    bool showPlaceholder = displayText.empty() && textField->state != TextFieldState::FOCUSED;

    if (showPlaceholder) {
        displayText = textField->placeholderText;
    }

    if (displayText.empty()) {
        return;
    }

    const Font* font = fontManager ? fontManager->GetFont(textField->fontName) : nullptr;
    if (!font) {
        return;
    }

    const float scale = textField->fontSize / font->capHeight;

    glm::vec4 renderColor = showPlaceholder ?
        textField->placeholderColor : textField->textColor;
    renderColor *= glm::vec4(1.0f, 1.0f, 1.0f, element->opacity);

    float maxBearingY = 0.0f;
    for (size_t i = 0; i < displayText.length();) {
        const Character* ch = font->Get(Utf8::Next(displayText, i));
        if (ch && ch->bearing.y > maxBearingY) maxBearingY = static_cast<float>(ch->bearing.y);
    }

    // Center text vertically in the text area
    float baselineY = textPos.y + (textAreaSize.y + maxBearingY * scale) * 0.5f;
    float cursorX = textPos.x;

    if (!showPlaceholder && textField->HasSelection() && textField->state == TextFieldState::FOCUSED) {
        size_t selStart = textField->GetSelectionMin();
        size_t selEnd = textField->GetSelectionMax();

        float selStartX = textPos.x;
        for (size_t i = 0; i < selStart && i < displayText.length();) {
            const Character* ch = font->Get(Utf8::Next(displayText, i));
            if (ch) selStartX += (ch->advance >> 6) * scale;
        }

        float selWidth = 0.0f;
        for (size_t i = selStart; i < selEnd && i < displayText.length();) {
            const Character* ch = font->Get(Utf8::Next(displayText, i));
            if (ch) selWidth += (ch->advance >> 6) * scale;
        }

        RenderQuad(glm::vec2(selStartX, textPos.y),
            glm::vec2(selWidth, textAreaSize.y),
            textField->selectionColor);
    }

    float cursorRenderX = textPos.x;
    // Walked by bytes, like cursorPosition: i ends up just past the glyph being drawn.
    for (size_t i = 0; i < displayText.length();) {
        const Character* ch = font->Get(Utf8::Next(displayText, i));
        if (!ch) continue;

        if (ch->size.x > 0 && ch->size.y > 0) {
            const float xpos = cursorX + ch->bearing.x * scale;
            const float ypos = baselineY - ch->bearing.y * scale;
            PushQuad(glm::vec2(xpos, ypos), glm::vec2(xpos + ch->size.x * scale, ypos + ch->size.y * scale),
                glm::vec2(ch->uv.x, ch->uv.y), glm::vec2(ch->uv.z, ch->uv.w), renderColor, ch->textureID, 2.0f);
        }

        // Track cursor position for rendering cursor
        if (!showPlaceholder && i == textField->cursorPosition) {
            cursorRenderX = cursorX + (ch->advance >> 6) * scale;
        }

        cursorX += (ch->advance >> 6) * scale;
    }

    if (!showPlaceholder && textField->cursorPosition == 0) {
        cursorRenderX = textPos.x;
    }
    else if (!showPlaceholder && textField->cursorPosition == displayText.length() && !displayText.empty()) {
        cursorRenderX = cursorX;
    }

    if (!showPlaceholder && textField->state == TextFieldState::FOCUSED && textField->cursorVisible) {
        float cursorWidth = 2.0f;
        float cursorHeight = textField->fontSize;
        glm::vec4 cursorColor = textField->textColor;

        RenderQuad(glm::vec2(cursorRenderX, textPos.y + (textAreaSize.y - cursorHeight) * 0.5f),
            glm::vec2(cursorWidth, cursorHeight),
            cursorColor);
    }
}

void UIRenderSystem::UpdateButton(Entity entity, UIElement* element, UIButton* button) {

}

// Shared drawing helpers

void UIRenderSystem::RenderScrollBar(const UIElement* element, const UIScrollView* view) {
    if (!view->CanScroll(element->size.y)) return;

    const glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);
    const glm::vec4 track = view->TrackRect(pos, element->size);
    const glm::vec4 thumb = view->ThumbRect(pos, element->size);
    const glm::vec4 opacity(1.0f, 1.0f, 1.0f, element->opacity);

    const glm::vec4 thumbColor = view->thumbDragging ? view->thumbDragColor
        : view->thumbHovered ? view->thumbHoverColor
        : view->thumbColor;

    RenderQuad(glm::vec2(track.x, track.y), glm::vec2(track.z, track.w), view->trackColor * opacity);
    RenderQuad(glm::vec2(thumb.x, thumb.y), glm::vec2(thumb.z, thumb.w), thumbColor * opacity);
}

void UIRenderSystem::BeginClip(const glm::vec4& refRect) {
    Flush();   // what is queued was meant for the previous clip state
    // Reference space -> the current viewport (the projection stretches reference space over it), GL's y going up.
    GLint vp[4];
    glGetIntegerv(GL_VIEWPORT, vp);
    const float sx = static_cast<float>(vp[2]) / static_cast<float>(refWidth);
    const float sy = static_cast<float>(vp[3]) / static_cast<float>(refHeight);

    const int x0 = vp[0] + static_cast<int>(std::floor(refRect.x * sx));
    const int x1 = vp[0] + static_cast<int>(std::ceil((refRect.x + refRect.z) * sx));
    const int y0 = vp[1] + vp[3] - static_cast<int>(std::ceil((refRect.y + refRect.w) * sy));
    const int y1 = vp[1] + vp[3] - static_cast<int>(std::floor(refRect.y * sy));

    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0));
}

void UIRenderSystem::EndClip() {
    Flush();
    glDisable(GL_SCISSOR_TEST);
}

void UIRenderSystem::RenderBorder(const glm::vec2& position, const glm::vec2& size,
    const glm::vec4& color, float thickness) {
    if (thickness <= 0.0f) return;

    // Top
    RenderQuad(glm::vec2(position.x, position.y - thickness),
        glm::vec2(size.x, thickness), color);
    // Bottom
    RenderQuad(glm::vec2(position.x, position.y + size.y),
        glm::vec2(size.x, thickness), color);
    // Left
    RenderQuad(glm::vec2(position.x - thickness, position.y),
        glm::vec2(thickness, size.y), color);
    // Right
    RenderQuad(glm::vec2(position.x + size.x, position.y),
        glm::vec2(thickness, size.y), color);
}

void UIRenderSystem::RenderTriangle(const glm::vec2& center, float width, float height,
    bool pointDown, const glm::vec4& color) {
    // The UI shader only draws quads, so the triangle is approximated with
    // a few horizontal slices that shrink towards the tip.
    const int steps = 6;
    float sliceHeight = height / static_cast<float>(steps);

    for (int i = 0; i < steps; i++) {
        float t = static_cast<float>(i) / static_cast<float>(steps);
        float sliceWidth = width * (1.0f - t);
        float y = pointDown
            ? (center.y - height * 0.5f + static_cast<float>(i) * sliceHeight)
            : (center.y + height * 0.5f - static_cast<float>(i + 1) * sliceHeight);

        RenderQuad(glm::vec2(center.x - sliceWidth * 0.5f, y),
            glm::vec2(sliceWidth, sliceHeight + 0.5f), color);
    }
}

float UIRenderSystem::GetFontScale(const std::string& fontName, float fontSize) {
    const Font* font = fontManager ? fontManager->GetFont(fontName) : nullptr;
    return fontSize / (font ? font->capHeight : 48.0f);
}

float UIRenderSystem::MeasureTextWidth(const std::string& text, const std::string& fontName,
    float fontSize) {
    const Font* font = fontManager ? fontManager->GetFont(fontName) : nullptr;
    if (!font || text.empty()) return 0.0f;
    return LayoutText(*font, text, fontSize / font->capHeight).width;
}

std::string UIRenderSystem::TruncateTextToWidth(const std::string& text, const std::string& fontName,
    float fontSize, float maxWidth) {
    if (maxWidth <= 0.0f || text.empty()) return text;
    if (MeasureTextWidth(text, fontName, fontSize) <= maxWidth) return text;

    const std::string ellipsis = "...";
    float ellipsisWidth = MeasureTextWidth(ellipsis, fontName, fontSize);
    float scale = GetFontScale(fontName, fontSize);
    float budget = maxWidth - ellipsisWidth;
    if (budget <= 0.0f) return ellipsis;

    const Font* font = fontManager->GetFont(fontName);
    if (!font) return text;
    std::string result;
    float width = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const size_t start = i;
        const Character* ch = font->Get(Utf8::Next(text, i));
        if (!ch) continue;
        float advance = (ch->advance >> 6) * scale;
        if (width + advance > budget) break;
        width += advance;
        result.append(text, start, i - start);
    }
    return result + ellipsis;
}

void UIRenderSystem::RenderTextInRect(const std::string& text, const glm::vec2& rectPos,
    const glm::vec2& rectSize, const std::string& fontName, float fontSize,
    const glm::vec4& color, UITextAlign align) {
    if (text.empty()) return;
    const Font* font = fontManager ? fontManager->GetFont(fontName) : nullptr;
    if (!font) return;

    const float scale = fontSize / font->capHeight;
    const TextLine line = LayoutText(*font, text, scale);

    float cursorX = rectPos.x;
    if (align == UITextAlign::CENTER) {
        cursorX += (rectSize.x - line.width) * 0.5f;
    }
    else if (align == UITextAlign::RIGHT) {
        cursorX += (rectSize.x - line.width);
    }

    // Baseline: use the tallest glyph so every string sits consistently
    const float baselineY = rectPos.y + (rectSize.y + line.maxBearingY * scale) * 0.5f;
    PushTextLine(line, cursorX, baselineY, scale, color);
}

// Slider

void UIRenderSystem::RenderUISlider(const UIElement* element, const UISlider* slider) {
    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);
    glm::vec4 alpha(1.0f, 1.0f, 1.0f, element->opacity);

    // Track
    glm::vec2 trackPos = slider->GetTrackPosition(pos, element->size);
    glm::vec2 trackSize = slider->GetTrackSize(element->size);
    RenderQuad(trackPos, trackSize, slider->GetCurrentTrackColor() * alpha);

    // Filled portion
    glm::vec4 fill = slider->GetFillRect(pos, element->size);
    if (fill.z > 0.0f && fill.w > 0.0f) {
        RenderQuad(glm::vec2(fill.x, fill.y), glm::vec2(fill.z, fill.w),
            slider->GetCurrentFillColor() * alpha);
    }

    // Handle (+ border)
    glm::vec2 handlePos = slider->GetHandlePosition(pos, element->size);
    glm::vec2 handleSize = slider->GetHandleSize();
    RenderQuad(handlePos, handleSize, slider->GetCurrentHandleColor() * alpha);
    RenderBorder(handlePos, handleSize, slider->handleBorderColor * alpha, slider->borderWidth);

    // Value label
    if (slider->showValue) {
        glm::vec4 labelRect = slider->GetValueLabelRect(pos, element->size);
        UITextAlign align = (slider->orientation == SliderOrientation::HORIZONTAL)
            ? UITextAlign::RIGHT : UITextAlign::CENTER;

        RenderTextInRect(slider->GetValueText(),
            glm::vec2(labelRect.x, labelRect.y),
            glm::vec2(labelRect.z, labelRect.w),
            slider->fontName, slider->fontSize,
            slider->textColor * alpha, align);
    }
}

// Dropdown

void UIRenderSystem::RenderUIDropdown(const UIElement* element, const UIDropdown* dropdown) {
    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);
    glm::vec4 alpha(1.0f, 1.0f, 1.0f, element->opacity);

    // Header background + border
    RenderQuad(pos, element->size, dropdown->GetCurrentBackgroundColor() * alpha);
    RenderBorder(pos, element->size, dropdown->GetCurrentBorderColor() * alpha,
        dropdown->borderWidth);

    // Header text (selected option or placeholder), clipped with an ellipsis
    glm::vec4 textRect = dropdown->GetTextRect(pos, element->size);
    std::string label = TruncateTextToWidth(dropdown->GetDisplayText(), dropdown->fontName,
        dropdown->fontSize, textRect.z);

    RenderTextInRect(label,
        glm::vec2(textRect.x, textRect.y),
        glm::vec2(textRect.z, textRect.w),
        dropdown->fontName, dropdown->fontSize,
        dropdown->GetCurrentTextColor() * alpha, UITextAlign::LEFT);

    // Arrow: points down when closed, up when open
    glm::vec2 arrowCenter = dropdown->GetArrowCenter(pos, element->size);
    RenderTriangle(arrowCenter, dropdown->arrowSize, dropdown->arrowSize * 0.6f,
        !dropdown->isOpen, dropdown->arrowColor * alpha);
}

void UIRenderSystem::RenderUIDropdownList(const UIElement* element, const UIDropdown* dropdown) {
    if (!dropdown->isOpen || dropdown->options.empty()) return;

    glm::vec2 pos = element->GetScreenPosition(refWidth, refHeight);
    glm::vec4 alpha(1.0f, 1.0f, 1.0f, element->opacity);

    glm::vec4 listRect = dropdown->GetListRect(pos, element->size, refHeight);
    glm::vec2 listPos(listRect.x, listRect.y);
    glm::vec2 listSize(listRect.z, listRect.w);

    // Panel background + border
    RenderQuad(listPos, listSize, dropdown->listBackgroundColor * alpha);
    RenderBorder(listPos, listSize, dropdown->listBorderColor * alpha, dropdown->borderWidth);

    int first = dropdown->scrollOffset;
    int last = std::min(first + dropdown->GetVisibleItemCount(), dropdown->GetOptionCount());

    for (int i = first; i < last; i++) {
        glm::vec4 itemRect = dropdown->GetItemRect(i, pos, element->size, refHeight);
        if (itemRect.w <= 0.0f) continue;

        glm::vec2 itemPos(itemRect.x, itemRect.y);
        glm::vec2 itemSize(itemRect.z, itemRect.w);

        // Highlight: hovered row wins over the selected row
        if (i == dropdown->hoveredIndex) {
            RenderQuad(itemPos, itemSize, dropdown->itemHoverColor * alpha);
        }
        else if (i == dropdown->selectedIndex) {
            RenderQuad(itemPos, itemSize, dropdown->itemSelectedColor * alpha);
        }

        float textWidth = itemSize.x - dropdown->padding * 2.0f;
        std::string label = TruncateTextToWidth(dropdown->options[i], dropdown->fontName,
            dropdown->fontSize, textWidth);

        RenderTextInRect(label,
            glm::vec2(itemPos.x + dropdown->padding, itemPos.y),
            glm::vec2(textWidth, itemSize.y),
            dropdown->fontName, dropdown->fontSize,
            dropdown->itemTextColor * alpha, UITextAlign::LEFT);
    }

    // Scrollbar thumb
    glm::vec4 thumb = dropdown->GetScrollbarRect(pos, element->size, refHeight);
    if (thumb.z > 0.0f && thumb.w > 0.0f) {
        RenderQuad(glm::vec2(thumb.x, thumb.y), glm::vec2(thumb.z, thumb.w),
            dropdown->scrollbarColor * alpha);
    }
}

GLuint UIRenderSystem::CompileShader(const char* source, GLenum type) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char infoLog[512];
        glGetShaderInfoLog(shader, 512, nullptr, infoLog);
        Debug::Info("UISystem") << "UI Shader compilation failed: " << infoLog << "\n";
    }

    return shader;
}

GLuint UIRenderSystem::CreateShaderProgram() {
    GLuint vertexShader = CompileShader(uiBatchVertexShader, GL_VERTEX_SHADER);
    GLuint fragmentShader = CompileShader(uiBatchFragmentShader, GL_FRAGMENT_SHADER);

    GLuint program = glCreateProgram();
    glAttachShader(program, vertexShader);
    glAttachShader(program, fragmentShader);
    glLinkProgram(program);

    GLint success;
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (!success) {
        char infoLog[512];
        glGetProgramInfoLog(program, 512, nullptr, infoLog);
        Debug::Info("UISystem") << "UI shader linking failed: " << infoLog << "\n";
    }

    glDeleteShader(vertexShader);
    glDeleteShader(fragmentShader);
    return program;
}