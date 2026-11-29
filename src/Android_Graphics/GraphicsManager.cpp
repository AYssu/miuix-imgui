//
// Created by ITEK on 2024/2/3.
//

#include "GraphicsManager.h"
#include "VulkanGraphics.h"
#include "OpenGLGraphics.h"
#include "CpuGraphics.h"


std::unique_ptr<AndroidImgui> GraphicsManager::getGraphicsInterface(GraphicsAPI api) {
    switch (api) {
        case CPU: return std::make_unique<CpuGraphics>();
        case OPENGL:{
            std::unique_ptr<AndroidImgui> at = std::make_unique<OpenGLGraphics>();
            return at;
        };
        case VULKAN:{
            std::unique_ptr<AndroidImgui> at = std::make_unique<VulkanGraphics>();
            return at;
        };
    }
    return nullptr;
}
