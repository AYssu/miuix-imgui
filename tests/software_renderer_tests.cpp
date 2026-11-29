#include "SoftwareRenderer.h"
#include "imgui_internal.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#define CHECK(c) do {if(!(c)) {std::fprintf(stderr,"FAILED %s:%d: %s\n",__FILE__,__LINE__,#c);std::exit(1);}} while(false)
namespace {
int callbacks=0;
void Callback(const ImDrawList *,const ImDrawCmd *) {++callbacks;}
}
int main() {
    auto *context=ImGui::CreateContext();
    auto &io=ImGui::GetIO();io.IniFilename=io.LogFilename=nullptr;io.DisplaySize={192,256};
    io.Fonts->AddFontDefault();
    imgui_sw::Renderer renderer;renderer.Init();
    constexpr int Width=256,Height=300,Stride=272;
    std::vector<ImU32> pixels(Stride*Height+16,0xabcdef01),serial(pixels.size());
    auto draw=[&](const std::function<void(ImDrawList *)> &build) {
        ImGui::NewFrame();auto *list=ImGui::GetBackgroundDrawList();build(list);ImGui::Render();
        return ImGui::GetDrawData();
    };
    auto paint=[&](ImDrawData *data,bool parallel=true) {
        renderer.Render(data,pixels.data(),Width,Height,Stride,parallel);
        for(size_t i=Stride*Height;i<pixels.size();++i) CHECK(pixels[i]==0xabcdef01);
    };
    auto *data=draw([](ImDrawList *list) {
        list->AddRectFilled({10,10},{30,30},IM_COL32(255,0,0,128));
        list->AddRectFilled({40,10},{60,30},IM_COL32(0,0,255,255));
        list->AddRectFilled({40,10},{60,30},IM_COL32(255,0,0,128));
        list->AddRectFilled({70,10},{110,50},IM_COL32_WHITE,12);
        list->AddText({10,80},IM_COL32_WHITE,"Dynamic fonts 1.93");
        list->PushClipRect({400,400},{420,420});list->AddRectFilled({0,0},{500,500},IM_COL32_WHITE);list->PopClipRect();
        list->AddTriangleFilled({10,150},{80,150},{50,230},IM_COL32(20,100,200,160));
    });
    paint(data,false);serial=pixels;
    CHECK(pixels[20*Stride+20]==IM_COL32(128,0,0,128));
    CHECK(pixels[20*Stride+50]==IM_COL32(128,0,127,255));
    CHECK(pixels[10*Stride+70]==0 && pixels[25*Stride+90]==IM_COL32_WHITE);
    CHECK(pixels[270*Stride+20]==0); // Larger backing surface never stretches UI.
    for(int i=0;i<4;++i) {
        paint(data,true);
        if(pixels!=serial) {
            int count=0;
            for(size_t k=0;k<pixels.size();++k) if(pixels[k]!=serial[k] && count++<6)
                std::fprintf(stderr,"pixel (%zu,%zu): serial=%08x parallel=%08x\n",k%Stride,k/Stride,serial[k],pixels[k]);
        }
        CHECK(pixels==serial);
    }
    // Window* layers are assembled with AddDrawList. In ImGui 1.93 that API
    // does not populate the obsolete CmdListsCount compatibility field.
    ImDrawData layer;
    layer.Valid=true;layer.DisplaySize=data->DisplaySize;layer.DisplayPos=data->DisplayPos;
    layer.FramebufferScale=data->FramebufferScale;layer.Textures=data->Textures;
    for(auto *d:data->CmdLists) layer.AddDrawList(d);
    CHECK(layer.CmdListsCount==0 && layer.CmdLists.Size>0);
    paint(&layer);CHECK(pixels==serial);
    auto first=renderer.Fingerprint(data,Width,Height);
    auto *list=data->CmdLists[0];
    list->VtxBuffer[0].col^=0x01000000;
    CHECK(renderer.Fingerprint(data,Width,Height)!=first);list->VtxBuffer[0].col^=0x01000000;
    // Explicit IdxOffset must be honored even when index storage has a prefix.
    list->IdxBuffer.insert(list->IdxBuffer.Data,0);list->IdxBuffer.insert(list->IdxBuffer.Data,0);list->IdxBuffer.insert(list->IdxBuffer.Data,0);
    for(auto &cmd:list->CmdBuffer) cmd.IdxOffset+=3;
    paint(data);CHECK(pixels==serial);
    // Nonzero viewport origin is subtracted, not scaled to the backing surface.
    for(auto &v:list->VtxBuffer) {v.pos.x+=100;v.pos.y+=80;}
    for(auto &cmd:list->CmdBuffer) {cmd.ClipRect.x+=100;cmd.ClipRect.z+=100;cmd.ClipRect.y+=80;cmd.ClipRect.w+=80;}
    data->DisplayPos={100,80};paint(data);
    // Translating float vertices can change the last quantization bit in an
    // antialias fringe; geometry and every channel must otherwise agree.
    for(size_t i=0;i<pixels.size();++i) for(int shift=0;shift<32;shift+=8)
        CHECK(std::abs(int((pixels[i]>>shift)&255)-int((serial[i]>>shift)&255))<=1);
    std::puts("PASS software: premultiplied transparency, round corners, fonts, clipping, stride, viewport origin, offsets and parallel equivalence");

    auto *texture=IM_NEW(ImTextureData)();texture->Create(ImTextureFormat_RGBA32,2,2);texture->UseColors=true;
    std::fill_n(reinterpret_cast<ImU32 *>(texture->Pixels),4,IM_COL32(0,255,0,128));
    io.Fonts->TexList.push_back(texture);
    data=draw([&](ImDrawList *d){d->AddImage(texture->GetTexRef(),{10,10},{30,30});});
    paint(data);CHECK(pixels[20*Stride+20]==IM_COL32(0,128,0,128));
    first=renderer.Fingerprint(data,Width,Height);
    std::fill_n(reinterpret_cast<ImU32 *>(texture->Pixels),4,IM_COL32(255,0,0,255));
    texture->SetStatus(ImTextureStatus_WantUpdates);
    renderer.UpdateTextures(data);CHECK(renderer.Fingerprint(data,Width,Height)!=first);
    paint(data);CHECK(pixels[20*Stride+20]==IM_COL32(255,0,0,255));
    data=draw([](ImDrawList *d) {
        d->AddImage(ImTextureRef(ImTextureID(0xdeadbeef)),{10,10},{30,30});
        d->AddCallback(ImDrawCallback_ResetRenderState,nullptr);
        d->AddCallback(Callback,nullptr);
    });
    CHECK(renderer.Fingerprint(data,Width,Height)==0);paint(data);
    CHECK(callbacks==1 && pixels[20*Stride+20]==0);
    std::puts("PASS software: dynamic RGBA textures, update invalidation, safe unknown ids and serial callbacks");

    // Glass uses a rounded image fan well below the screen origin. Thin fan
    // triangles must sample the same smooth gradient as an ordinary image;
    // subtracting float determinants previously produced horizontal streaks.
    std::vector<ImU32> gradient(64*64);
    for(int y=0;y<64;++y) for(int x=0;x<64;++x) gradient[y*64+x]=IM_COL32(x*4,y*4,(x+y)*2,255);
    auto image=renderer.AddTexture(reinterpret_cast<unsigned char *>(gradient.data()),64,64);
    io.DisplaySize={384,1200};
    std::vector<ImU32> reference(400*1200),rounded(reference.size());
    data=draw([&](ImDrawList *d){d->AddImage(image,{70.25f,615.4f},{310.7f,1032.9f});});
    renderer.Render(data,reference.data(),384,1200,400);
    data=draw([&](ImDrawList *d){d->AddImageRounded(image,{70.25f,615.4f},{310.7f,1032.9f},{0,0},{1,1},IM_COL32_WHITE,38.5f);});
    renderer.Render(data,rounded.data(),384,1200,400);
    for(int y=670;y<980;++y) for(int x=125;x<255;++x) for(int shift=0;shift<32;shift+=8)
        CHECK(std::abs(int((reference[y*400+x]>>shift)&255)-int((rounded[y*400+x]>>shift)&255))<=2);
    renderer.RemoveTexture(image);io.DisplaySize={192,256};
    std::puts("PASS software: rounded Glass image interpolation without horizontal UV streaks");

    data=draw([](ImDrawList *d) {
        for(int i=0;i<17000;++i) d->AddRectFilled({-10,-10},{-1,-1},IM_COL32_WHITE);
        d->AddRectFilled({10,10},{30,30},IM_COL32(255,0,0,255));
    });
    CHECK(data->TotalVtxCount>65536);
    bool offset=false;for(auto &cmd:data->CmdLists[0]->CmdBuffer) offset|=cmd.VtxOffset>0;
    CHECK(offset);paint(data);CHECK(pixels[20*Stride+20]==IM_COL32(255,0,0,255));
    renderer.Shutdown();
    CHECK(!io.BackendRendererUserData && io.BackendRendererName==nullptr);
    renderer.Init();
    data=draw([&](ImDrawList *d) {d->AddImage(texture->GetTexRef(),{10,10},{30,30});d->AddText({10,80},IM_COL32_WHITE,"Restored");});
    paint(data);CHECK(pixels[20*Stride+20]==IM_COL32(255,0,0,255));
    data->FramebufferScale={2,2};paint(data);CHECK(pixels[40*Stride+40]==IM_COL32(255,0,0,255));
    renderer.Shutdown();ImGui::DestroyContext(context);
    std::puts("PASS software: 64K meshes, framebuffer scale and shutdown/reinit with live managed textures");
}
