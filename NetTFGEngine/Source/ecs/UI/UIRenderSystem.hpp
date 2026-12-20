#ifndef UIRENDERSYSTEM_HPP
#define UIRENDERSYSTEM_HPP

#include "ecs/ecs_common.hpp"
#include "UIElement.hpp"
#include "UIText.hpp"
#include "UIImage.hpp"
#include "UIButton.hpp"
#include "UITextField.hpp"
#include "UISlider.hpp"
#include "UIDropdown.hpp"
#include "UIScrollView.hpp"
#include "Utils/FontManager.hpp"
#include "Render/RenderIncludes.hpp"
#include <map>
#include <string>
#include <memory>
#include <vector>
#include <utility>

// UITextAlign (horizontal text alignment) lives in UIText.hpp: UIText carries it, and the generic text helper below takes it too.

class UIRenderSystem : public ISystem {
public:
    UIRenderSystem(int refWidth, int refHeight);
    ~UIRenderSystem();

    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override;
    void UpdateScreenSize(int width, int height);

    bool LoadFont(const std::string& fontName, const std::string& fontPath, unsigned int fontSize = 48, bool quiet = false);
    FontManager* GetFontManager() { return fontManager.get(); }

    // Call from your input system.
    void OnMouseMove(float x, float y);
    void OnMouseDown(float x, float y);
    void OnMouseUp(float x, float y);

private:
    int refWidth;
    int refHeight;
    int screenWidth;
    int screenHeight;
    glm::vec2 mousePosition;
    bool mouseDown;

    std::unique_ptr<FontManager> fontManager;

    // One pipeline for the whole UI (see uiBatchVertexShader in the .cpp). The quads of the frame pile up in
    // batchVertices; `batches` says which texture and clip rectangle each run of them uses. All drawn at the end of
    // Update, in one pass over the window.
    static constexpr int kFloatsPerVertex = 9;   // vec2 pos, vec2 uv, vec4 colour, float mode
    struct Batch { size_t first = 0, count = 0; rhi::Texture texture; bool clipped = false; int clip[4] = {}; };
    rhi::Pipeline pipeline;
    rhi::Texture whiteTexture;          // for batches of solid quads only, which don't sample it
    std::vector<float> batchVertices;   // painter's order
    std::vector<Batch> batches;
    Batch current;                      // the run being filled: its texture (null = none yet) and clip

    // Orthographic.
    glm::mat4 projection;

    void InitializePipeline();
    void UpdateProjection();

    // Queues a quad from p0 (top-left) to p1 with uv0/uv1 at those corners. mode: 0 solid, 1 image, 2 glyph.
    void PushQuad(const glm::vec2& p0, const glm::vec2& p1, const glm::vec2& uv0, const glm::vec2& uv1,
        const glm::vec4& color, rhi::Texture texture, float mode);
    // Closes the current run (on a texture change, a clip change and at the end of the frame).
    void Flush();
    void DrawBatches();

    // A string decoded once: its glyphs and metrics at `scale`.
    struct TextLine {
        std::vector<const Character*> glyphs;
        float width = 0.0f;
        float maxBearingY = 0.0f;   // font pixels (unscaled), tallest glyph above the baseline
        float top = 0.0f;           // scaled, highest glyph top above the baseline
        float bottom = 0.0f;        // scaled, lowest glyph bottom (<= 0)
    };
    TextLine LayoutText(const Font& font, const std::string& text, float scale) const;
    // Queues the line's glyphs from cursorX on the baseline; returns the cursor after the last one.
    float PushTextLine(const TextLine& line, float cursorX, float baselineY, float scale, const glm::vec4& color);

    void RenderUIImage(const UIElement* element, const UIImage* image);
    void RenderUIText(const UIElement* element, const UIText* text);
    void RenderUIButton(Entity entity, const UIElement* element, const UIButton* button);
    void RenderUITextField(const UIElement* element, const UITextField* textField);
    void RenderUISlider(const UIElement* element, const UISlider* slider);
    void RenderUIDropdown(const UIElement* element, const UIDropdown* dropdown);
    // Popup list: drawn in a second pass so it always sits on top of the UI
    void RenderUIDropdownList(const UIElement* element, const UIDropdown* dropdown);
    void RenderScrollBar(const UIElement* element, const UIScrollView* view);
    // Scissor to a reference-space rectangle (x, y, w, h): scroll view children are clipped to their viewport.
    void BeginClip(const glm::vec4& refRect);
    void EndClip();
    void RenderQuad(const glm::vec2& position, const glm::vec2& size,
        const glm::vec4& color, rhi::Texture textureID = {},
        const glm::vec4& uvRect = glm::vec4(0, 0, 1, 1));
    void RenderBorder(const glm::vec2& position, const glm::vec2& size,
        const glm::vec4& color, float thickness);
    // Approximates a triangle with horizontal slices (the UI shader only draws quads)
    void RenderTriangle(const glm::vec2& center, float width, float height,
        bool pointDown, const glm::vec4& color);

    // Generic text helpers (shared by slider and dropdown rendering)
    float GetFontScale(const std::string& fontName, float fontSize);
    float MeasureTextWidth(const std::string& text, const std::string& fontName, float fontSize);
    std::string TruncateTextToWidth(const std::string& text, const std::string& fontName,
        float fontSize, float maxWidth);
    void RenderTextInRect(const std::string& text, const glm::vec2& rectPos, const glm::vec2& rectSize,
        const std::string& fontName, float fontSize, const glm::vec4& color,
        UITextAlign align = UITextAlign::LEFT);

    void UpdateButton(Entity entity, UIElement* element, UIButton* button);
    Entity hoveredButton;
    Entity pressedButton;
};

#endif // UIRENDERSYSTEM_HPP