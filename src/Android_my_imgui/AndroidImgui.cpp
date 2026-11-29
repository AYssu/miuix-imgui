#include <android/native_window.h>
#include "AndroidImgui.h"
#include "imgui.h"
#include "my_imgui_impl_android.h"
#include "stb_image.h"
#include "skui/skui.h"

bool AndroidImgui::Init_Render(ANativeWindow *window, float width, float height,bool create_context,bool capture_protected) {
    if(!window) return false;
    m_Window = window;
    m_Width = width;
    m_Height = height;
    m_CaptureProtected=capture_protected;

    ANativeWindow_acquire(window);
    if(!Create()) {Cleanup();ANativeWindow_release(m_Window);m_Window=nullptr;return false;}

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    if(create_context) ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();

    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = {width, height};
    //io.FontGlobalScale = 1.3f;
    // Setup Dear ImGui style
    //ImGui::StyleColorsDark();
    //ImGui::StyleColorsLight(); //白
    ImGuiStyle &style = ImGui::GetStyle();
    //style.ScaleAllSizes(1.5);
    //style.WindowRounding = 3.f;
    My_ImGui_ImplAndroid_Init(window);

    if(!Setup()) {
        if(io.BackendRendererUserData) PrepareShutdown();
        My_ImGui_ImplAndroid_Shutdown();
        if(create_context) ImGui::DestroyContext();
        Cleanup();ANativeWindow_release(m_Window);m_Window=nullptr;return false;
    }
    skui::SetWindowRenderHandler([](ImGuiID id,ImDrawData *data,void *user) {
        return static_cast<AndroidImgui *>(user)->RenderPlatformWindow(id,data);
    },this);
    return true;
}

void AndroidImgui::NewFrame(bool resize) {
    PrepareFrame(resize);
    My_ImGui_ImplAndroid_NewFrame(resize);
    ImGui::NewFrame();
}

void AndroidImgui::EndFrame() {
    ImGui::Render();
    skui::RenderWindowLayers(ImGui::GetDrawData());
    Render(ImGui::GetDrawData());
}

void AndroidImgui::Shutdown(bool destroy_context) {
    if(!m_Window) return;
    skui::SetWindowRenderHandler(nullptr);
    if(destroy_context) skui::SetHapticHandler(nullptr);
    ClosePlatformWindows();
    for (auto &texture: m_Textures) {
        RemoveTexture(texture);
    }
    m_Textures.clear();
    PrepareShutdown();
    My_ImGui_ImplAndroid_Shutdown();
    if(destroy_context) ImGui::DestroyContext();
    Cleanup();
    ANativeWindow_release(m_Window);
    m_Window=nullptr;
}

TextureInfo AndroidImgui::LoadTextureData(const std::function<unsigned char *(BaseTexData *)> &loadFunc) {
    TextureInfo ret_data{0};
    BaseTexData tex_data{};

    tex_data.Channels = 4;
    unsigned char *image_data = loadFunc(&tex_data);
    if (image_data == nullptr)
        return ret_data;

    auto result = LoadTexture(&tex_data, image_data);

    stbi_image_free(image_data);

    if(!result) return ret_data;
    m_Textures.push_back(result);
    ret_data.DS = (unsigned long long)result->DS;
    ret_data.w = result->Width;
    ret_data.h = result->Height;
    //delete(result);
    return ret_data;
}

TextureInfo AndroidImgui::LoadTextureFromFile(const char *filepath) {
    return LoadTextureData([filepath](BaseTexData *tex_data) {
        return stbi_load(filepath, &tex_data->Width, &tex_data->Height, nullptr, tex_data->Channels);
    });
}

TextureInfo AndroidImgui::LoadTextureFromMemory(void *data, int len) {
    return LoadTextureData([data, len](BaseTexData *tex_data) {
        return stbi_load_from_memory((const stbi_uc *) data, len, &tex_data->Width, &tex_data->Height, nullptr, tex_data->Channels);
    });
}

TextureInfo_gif AndroidImgui::LoadTextureFromMemory_gif(void *data, int len) {
    int w, h, n;
    int *delays = NULL, frames = 0;
    TextureInfo_gif textureInfo_gif{0};

    stbi_uc *gif_alldata = stbi_load_gif_from_memory((const stbi_uc *) data, len, &delays, &w, &h, &frames, &n, 0);
    if (gif_alldata == NULL) {
        return textureInfo_gif;
    }
    textureInfo_gif.DS = (ImTextureID *)malloc(sizeof(ImTextureID) * frames);
    for (int vi = 0; vi < frames; vi++) {
        BaseTexData tex_data{};
        tex_data.Width = w;
        tex_data.Height = h;
        tex_data.Channels = 4;
        stbi_uc *image_data = (stbi_uc *)(gif_alldata + (vi * w * h * n));
        auto result = LoadTexture(&tex_data, image_data);
        if (result != NULL) {
            m_Textures.push_back(result);
        }
        textureInfo_gif.DS[vi] = (unsigned long long)result->DS;   
    }
    stbi_image_free((void *)gif_alldata);        
    textureInfo_gif.w = w;
    textureInfo_gif.h = h;
    textureInfo_gif.frames = frames;
    textureInfo_gif.delays = delays;
    return textureInfo_gif;
}




void AndroidImgui::DeleteTexture(BaseTexData *tex_data) {
    RemoveTexture(tex_data);
    auto it = std::find(m_Textures.begin(), m_Textures.end(), tex_data);
    if (it != m_Textures.end()) {
        m_Textures.erase(it);
    }
}
