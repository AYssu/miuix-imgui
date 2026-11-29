#pragma once
#include "imgui.h"
#include <memory>

namespace imgui_sw {
// ImGui renderer with no Android/GL/Vulkan dependency. One owner per context;
// callers provide RGBA8888 storage, in pixels, including any row padding.
class Renderer {
public:
    Renderer();
    ~Renderer();
    Renderer(const Renderer&)=delete;
    Renderer& operator=(const Renderer&)=delete;
    void Init();
    void Shutdown();
    void UpdateTextures(ImDrawData *data);
    void Render(ImDrawData *data,ImU32 *pixels,int width,int height,int stride,bool parallel=true);
    ImTextureID AddTexture(const unsigned char *rgba,int width,int height);
    void RemoveTexture(ImTextureID id);
    // Full draw-data fingerprint; callbacks force repaint. Texture changes are
    // included so an unchanged image quad still redraws after a pixel update.
    ImU64 Fingerprint(const ImDrawData *data,int width,int height) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace imgui_sw
