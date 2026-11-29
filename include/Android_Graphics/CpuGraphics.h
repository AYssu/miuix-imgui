#pragma once
#include "AndroidImgui.h"
#include "SoftwareRenderer.h"
#include <map>

class CpuGraphics : public AndroidImgui {
    struct Layer {ANativeWindow *window=nullptr;int frame=-1;ImU64 fingerprint=0;};
    imgui_sw::Renderer renderer;
    std::map<unsigned int,Layer> layers;
    ImU64 last_fingerprint=0;
    bool Present(ANativeWindow *window,ImDrawData *data,ImU64 &fingerprint);
public:
    CpuGraphics();
    bool Create() override;
    bool Setup() override;
    void PrepareFrame(bool) override {}
    void Render(ImDrawData *data) override;
    void PrepareShutdown() override;
    void Cleanup() override {}
    bool RenderPlatformWindow(unsigned int id,ImDrawData *data) override;
    void ClosePlatformWindows() override;
    BaseTexData *LoadTexture(BaseTexData *info,void *pixels) override;
    void RemoveTexture(BaseTexData *texture) override;
};
