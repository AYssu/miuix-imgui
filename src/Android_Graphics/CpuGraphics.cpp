#include "CpuGraphics.h"
#include "native_surface/ANativeWindowCreator.h"
#include <android/native_window.h>
#include <cstdio>

CpuGraphics::CpuGraphics() {std::snprintf(RenderName,sizeof(RenderName),"CPU");}
bool CpuGraphics::Create() {
    return ANativeWindow_setBuffersGeometry(m_Window,0,0,WINDOW_FORMAT_RGBA_8888)==0;
}
bool CpuGraphics::Setup() {renderer.Init();return true;}
bool CpuGraphics::Present(ANativeWindow *window,ImDrawData *data,ImU64 &previous) {
    renderer.UpdateTextures(data);
    int width=ANativeWindow_getWidth(window),height=ANativeWindow_getHeight(window);
    auto next=renderer.Fingerprint(data,width,height);
    if(next && next==previous) return true;
    ANativeWindow_Buffer buffer{};
    if(ANativeWindow_lock(window,&buffer,nullptr)!=0) return false;
    bool valid=buffer.bits && buffer.format==WINDOW_FORMAT_RGBA_8888 && buffer.width>0 &&
        buffer.height>0 && buffer.stride>=buffer.width;
    if(valid) renderer.Render(data,static_cast<ImU32 *>(buffer.bits),buffer.width,buffer.height,buffer.stride);
    bool posted=ANativeWindow_unlockAndPost(window)==0;
    // A failed lock/post must retry, even when the next frame is identical.
    if(valid && posted) previous=next;
    return valid && posted;
}
void CpuGraphics::Render(ImDrawData *data) {Present(m_Window,data,last_fingerprint);}
void CpuGraphics::PrepareShutdown() {renderer.Shutdown();last_fingerprint=0;}
bool CpuGraphics::RenderPlatformWindow(unsigned int id,ImDrawData *data) {
    if(!data) {
        for(auto it=layers.begin();it!=layers.end();) {
            if(it->second.frame==ImGui::GetFrameCount()) {++it;continue;}
            android::ANativeWindowCreator::Destroy(it->second.window);it=layers.erase(it);
        }
        return true;
    }
    auto &layer=layers[id];
    if(!layer.window) {
        char name[48];std::snprintf(name,sizeof(name),"skui-window-%08x",id);
        layer.window=android::ANativeWindowCreator::Create(name,ANativeWindow_getWidth(m_Window),
            ANativeWindow_getHeight(m_Window),m_CaptureProtected);
        if(!layer.window || ANativeWindow_setBuffersGeometry(layer.window,0,0,WINDOW_FORMAT_RGBA_8888)!=0) {
            android::ANativeWindowCreator::Destroy(layer.window);layers.erase(id);return false;
        }
    }
    bool ok=Present(layer.window,data,layer.fingerprint);
    if(ok) layer.frame=ImGui::GetFrameCount();
    return ok;
}
void CpuGraphics::ClosePlatformWindows() {
    for(auto &layer:layers) android::ANativeWindowCreator::Destroy(layer.second.window);
    layers.clear();
}
BaseTexData *CpuGraphics::LoadTexture(BaseTexData *info,void *pixels) {
    auto id=renderer.AddTexture(static_cast<unsigned char *>(pixels),info->Width,info->Height);
    if(id==ImTextureID_Invalid) return nullptr;
    auto *texture=new BaseTexData(*info);texture->DS=reinterpret_cast<void *>(uintptr_t(id));return texture;
}
void CpuGraphics::RemoveTexture(BaseTexData *texture) {
    renderer.RemoveTexture(ImTextureID(reinterpret_cast<uintptr_t>(texture->DS)));delete texture;
}
