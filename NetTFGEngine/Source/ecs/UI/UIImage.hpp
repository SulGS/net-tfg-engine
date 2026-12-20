#ifndef UIIMAGE_HPP
#define UIIMAGE_HPP

#include "ecs/ecs_common.hpp"
#include "Render/RenderIncludes.hpp"
#include <string>

#include <Utils/AssetManager.hpp>

class UIImage : public IComponent {
public:
    UIImage()
        : textureID()
        , color(1.0f, 1.0f, 1.0f, 1.0f)
        , uvRect(0.0f, 0.0f, 1.0f, 1.0f)
    {}

	std::string texturePath;
	bool isLoaded = false;

    rhi::Texture textureID;
    glm::vec4 color;            // Tint color (RGBA)
    glm::vec4 uvRect;           // UV coordinates (x, y, width, height)
    
    void SetColor(float r, float g, float b, float a = 1.0f) {
        color = glm::vec4(r, g, b, a);
    }
    
    void SetUVRect(float x, float y, float w, float h) {
        uvRect = glm::vec4(x, y, w, h);
    }

    void Destroy() override {
        if (isLoaded && textureID) {
			AssetManager::instance().unloadAsset<TextureID>(texturePath);
            textureID = {};
        }
	}
};



#endif // UIIMAGE_HPP
