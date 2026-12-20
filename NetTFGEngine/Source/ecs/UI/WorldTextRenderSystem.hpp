#ifndef WORLDTEXTRENDERSYSTEM_HPP
#define WORLDTEXTRENDERSYSTEM_HPP

#include "ecs/ecs_common.hpp"
#include "WorldText.hpp"
#include "Utils/FontManager.hpp"
#include "Utils/Utf8.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Render/RenderIncludes.hpp"
#include <algorithm>
#include <string>
#include <vector>

// Draws every WorldText. Runs after RenderSystem, onto the finished frame in the window (post-processed and upscaled),
// so the glyphs are as sharp as the UI's whatever the render resolution, and before UIRenderSystem, so menus and HUD
// cover it. No depth test: the scene's depth is at render resolution in RenderSystem's own targets, not the window's,
// so world text always shows over the geometry (what labels want anyway).
// Glyphs come from UIRenderSystem's FontManager (SetFontManager), so the same fonts serve both.
class WorldTextRenderSystem : public ISystem {
public:
    WorldTextRenderSystem() {
        drawsFrame = true;
        InitGPU();
    }

    ~WorldTextRenderSystem() override {
        rhi::Release(pipeline);
    }

    void SetFontManager(const FontManager* fontManager) { fonts = fontManager; }

    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override {
        if (!fonts || !pipeline) return;

        Camera* camera = nullptr;
        auto camQuery = entityManager.CreateQuery<Camera, Transform>();
        for (auto [entity, cam, camTransform] : camQuery) {
            camera = cam;
            break;   // only one camera supported, like RenderSystem
        }
        if (!camera) return;

        const glm::mat4& view = camera->getViewMatrix();
        const glm::mat4 viewProjection = camera->getProjectionMatrix() * view;
        // Rows of the view rotation: the camera's right and up in world space.
        const glm::vec3 cameraRight(view[0][0], view[1][0], view[2][0]);
        const glm::vec3 cameraUp(view[0][1], view[1][1], view[2][1]);

        auto textQuery = entityManager.CreateQuery<WorldText, Transform>();
        if (textQuery.Count() == 0) return;

        rhi::Device& d = rhi::D();
        bool passOpen = false;
        for (auto [entity, text, transform] : textQuery) {
            if (!text->visible || text->text.empty() || text->height <= 0.0f) continue;
            if (!fonts->HasFont(text->fontName)) continue;

            glm::vec3 right = cameraRight;
            glm::vec3 up = cameraUp;
            if (!text->faceCamera) {
                const glm::mat4& model = transform->getModelMatrix();
                right = glm::normalize(glm::vec3(model[0]));
                up = glm::normalize(glm::vec3(model[1]));
            }

            const glm::vec3 anchor = transform->getPosition() + text->offset
                + right * text->localOffset.x + up * text->localOffset.y;

            const int glyphCount = BuildGlyphs(*text, anchor, right, up);
            if (glyphCount == 0) continue;
            const rhi::BufferSlice vertexSlice = d.AllocTransient(vertices.data(), vertices.size() * sizeof(float));
            if (!passOpen) {
                rhi::RenderPassDesc pass;
                pass.name = "WorldText";
                rhi::ColorTarget target;
                target.texture = d.BackBuffer();
                pass.colors = { target };
                d.BeginRenderPass(pass);
                d.SetPipeline(pipeline);
                passOpen = true;
            }

            if (text->shadowColor.a > 0.0f) {
                const float offset = text->shadowOffset * text->height;
                DrawGlyphs(viewProjection, vertexSlice, glyphCount, text->shadowColor, (right - up) * offset);
            }
            DrawGlyphs(viewProjection, vertexSlice, glyphCount, text->color, glm::vec3(0.0f));
        }
        if (passOpen) d.EndRenderPass();
    }

private:
    static constexpr int FLOATS_PER_VERTEX = 5;   // vec3 position + vec2 uv

    const FontManager* fonts = nullptr;

    // std140, both stages.
    struct TextPass { glm::mat4 viewProjection; glm::vec4 color; glm::vec3 offset; float pad = 0.0f; };
    rhi::Pipeline pipeline;

    // Built by BuildGlyphs for the current text: its vertices and the font's atlas.
    std::vector<float> vertices;
    rhi::Texture atlasTexture;

    // Lays the text out in world space; returns how many glyph quads it produced.
    int BuildGlyphs(const WorldText& text, const glm::vec3& anchor, const glm::vec3& right, const glm::vec3& up) {
        vertices.clear();
        const Font* font = fonts->GetFont(text.fontName);
        if (!font) return 0;
        atlasTexture = font->atlas;

        // Same reference as UIText's fontSize: the loaded size of a capital letter.
        const float scale = text.height / font->capHeight;   // font pixels -> world units

        const std::u32string codepoints = Utf8::Decode(text.text);

        float width = 0.0f;
        for (char32_t c : codepoints) {
            if (const Character* ch = font->Get(c))
                width += (ch->advance >> 6) * scale;
        }

        float cursorX = -text.pivot.x * width;
        const float baselineY = -text.pivot.y * text.height;

        size_t glyphCount = 0;
        for (char32_t c : codepoints) {
            const Character* ch = font->Get(c);
            if (!ch) continue;

            const float x0 = cursorX + ch->bearing.x * scale;
            const float x1 = x0 + ch->size.x * scale;
            const float y1 = baselineY + ch->bearing.y * scale;          // glyph top (bearing.y is up from the baseline)
            const float y0 = y1 - ch->size.y * scale;                    // glyph bottom
            cursorX += (ch->advance >> 6) * scale;

            if (ch->size.x == 0 || ch->size.y == 0) continue;            // spaces: advance only

            // Its rectangle in the atlas, whose rows go top first: uv.y (v0) is the glyph's top.
            const glm::vec3 bl = anchor + right * x0 + up * y0;
            const glm::vec3 br = anchor + right * x1 + up * y0;
            const glm::vec3 tl = anchor + right * x0 + up * y1;
            const glm::vec3 tr = anchor + right * x1 + up * y1;
            const glm::vec4& uv = ch->uv;
            PushVertex(bl, uv.x, uv.w);
            PushVertex(tr, uv.z, uv.y);
            PushVertex(tl, uv.x, uv.y);
            PushVertex(bl, uv.x, uv.w);
            PushVertex(br, uv.z, uv.w);
            PushVertex(tr, uv.z, uv.y);
            ++glyphCount;
        }

        return static_cast<int>(glyphCount);
    }

    void PushVertex(const glm::vec3& p, float u, float v) {
        vertices.insert(vertices.end(), { p.x, p.y, p.z, u, v });
    }

    // The whole text in one draw: every glyph of the font is in its atlas.
    void DrawGlyphs(const glm::mat4& viewProjection, const rhi::BufferSlice& vertexSlice, int glyphCount, const glm::vec4& color,
        const glm::vec3& worldOffset) {
        rhi::Device& d = rhi::D();
        d.SetConstants(rhi::ConstantSlot::Draw, TextPass{ viewProjection, color, worldOffset });
        d.SetResources(rhi::kSetResources, { rhi::BindEntry::Tex(0, atlasTexture) });
        d.SetVertexBuffer(0, vertexSlice);
        d.Draw(0, glyphCount * 6);
    }

    void InitGPU() {
        const char* vs = R"(
#version 450
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec2 aTexCoord;

layout(set = 2, binding = 0, std140) uniform Pass {
    mat4 uViewProjection;
    vec4 uColor;
    vec3 uOffset;   // world-space shift of the whole text (drop shadow)
};

layout(location = 0) out vec2 TexCoord;

void main() {
    gl_Position = uViewProjection * vec4(aPos + uOffset, 1.0);
    TexCoord = aTexCoord;
}
)";
        const char* fs = R"(
#version 450
layout(location = 0) in vec2 TexCoord;
layout(location = 0) out vec4 FragColor;

layout(set = 1, binding = 0) uniform sampler2D uGlyph;   // single channel coverage (FontManager)
layout(set = 2, binding = 0, std140) uniform Pass {
    mat4 uViewProjection;
    vec4 uColor;
    vec3 uOffset;   // world-space shift of the whole text (drop shadow)
};

void main() {
    FragColor = vec4(uColor.rgb, uColor.a * texture(uGlyph, TexCoord).r);
}
)";
        rhi::GraphicsPipelineDesc p;
        p.program = rhi::D().CreateProgram({ { rhi::ShaderStage::Vertex, vs }, { rhi::ShaderStage::Fragment, fs } }, {}, "WorldText");
        p.ownsProgram = true;
        p.vertices = { { { 0, 0, rhi::VertexFormat::Float3, 0 }, { 1, 0, rhi::VertexFormat::Float2, 3 * sizeof(float) } },
                       { { 0, FLOATS_PER_VERTEX * sizeof(float), false } } };
        p.state.blend = true;                  // SrcAlpha, OneMinusSrcAlpha
        p.state.cull = rhi::CullMode::None;    // a non-billboard text may be seen from behind
        p.targets = rhi::TargetFormats::Color(rhi::Format::RGBA8);
        p.debugName = "WorldText";
        pipeline = rhi::D().CreateGraphicsPipeline(p);
    }
};

#endif // WORLDTEXTRENDERSYSTEM_HPP
