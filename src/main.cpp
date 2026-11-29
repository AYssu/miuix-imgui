#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t stop_requested = 0;
void RequestStop(int) { stop_requested = 1; }
} // namespace

#include <android/log.h>

#include "AndroidImgui.h"    //创建绘制套
#include "AndroidIme.h"
#include "AndroidHaptics.h"
#include "GraphicsManager.h" //获取 当前渲染模式
#include "draw.h"            //绘制套
#include "gallery.h"
#include "preferences.h"
#include "FrameWake.h"
#include <algorithm>
#include <chrono>

int main(int argc, char *argv[]) {
    if (argc > 1 && std::strcmp(argv[1], "--ime-host") == 0)
        return AndroidIme::RunHost();
    if (argc > 1 && std::strcmp(argv[1], "--ime-apk-host") == 0)
        return AndroidIme::RunApkHost();
    if (argc > 1 && std::strcmp(argv[1], "--diagnose-ime") == 0)
        return AndroidIme::Diagnose();
    if (argc > 1 && std::strcmp(argv[1], "--diagnose-ime-apk") == 0)
        return AndroidIme::Diagnose(true);
    if (argc > 1 && (0 == std::strcmp(argv[1], "--diagnose") || 0 == std::strcmp(argv[1], "-d"))) {
        return android::ANativeWindowCreator::SelfCheck() ? 0 : 1;
    }
    const char *settings_path=nullptr;
    bool continuous_rendering=false;
    gallery::RenderOptions options;
    bool renderer_override=false,capture_override=false;
    for (int i=1; i<argc; ++i) {
        if (std::strcmp(argv[i],"--settings")==0 && i+1<argc && argv[i+1][0]) settings_path=argv[++i];
        else if(std::strcmp(argv[i],"--continuous")==0) continuous_rendering=true;
        else if(std::strcmp(argv[i],"--renderer")==0 && i+1<argc) {
            const char *value=argv[++i];renderer_override=true;
            if(std::strcmp(value,"vulkan")==0) options.backend=gallery::RenderBackend::Vulkan;
            else if(std::strcmp(value,"opengl")==0) options.backend=gallery::RenderBackend::OpenGL;
            else if(std::strcmp(value,"cpu")==0) options.backend=gallery::RenderBackend::CPU;
            else {std::fprintf(stderr,"Unknown renderer: %s\n",value);return 1;}
        } else if(std::strcmp(argv[i],"--protect-capture")==0) {options.capture_protected=true;capture_override=true;}
        else if(std::strcmp(argv[i],"--allow-capture")==0) {options.capture_protected=false;capture_override=true;}
        else {fprintf(stderr,"Usage: sk-imgui-ui [--settings <path>] [--continuous] [--renderer vulkan|opengl|cpu] [--protect-capture|--allow-capture]\n"); return 1;}
    }

    // The lock is scoped to this executable path and released by the kernel on
    // exit, including crashes. It prevents accidentally launching duplicates.
    char executable[4096]{};
    auto length = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (length <= 0)
        return 5;
    std::string lock_path = std::string(executable) + ".lock";
    int lock_fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "sk-imgui-ui: another instance is running or the lock is unavailable\n");
        if (lock_fd >= 0)
            close(lock_fd);
        return 5;
    }
    std::signal(SIGTERM, RequestStop);
    std::signal(SIGINT, RequestStop);

    gallery::Preferences saved;
    if(settings_path && gallery::LoadPreferences(settings_path,saved)==gallery::LoadResult::Loaded) {
        if(!renderer_override) options.backend=saved.rendering.backend;
        if(!capture_override) options.capture_protected=saved.rendering.capture_protected;
    }

    // 获取屏幕信息
    ::screen_config();

    ::native_window_screen_x =
        (::displayInfo.height > ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::native_window_screen_y =
        (::displayInfo.height > ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::abs_ScreenX = (::displayInfo.height > ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::abs_ScreenY = (::displayInfo.height < ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);

    if (::native_window_screen_x <= 0 || ::native_window_screen_y <= 0) {
        __android_log_print(ANDROID_LOG_ERROR, "Surface",
                            "[-] Cannot read display info (width=%d height=%d); "
                            "run --diagnose for details",
                            ::native_window_screen_x, ::native_window_screen_y);
        return 2;
    }

    auto activate=[&](gallery::RenderOptions next,bool create_context) {
        ::window=android::ANativeWindowCreator::Create("sk-imgui-ui",native_window_screen_x,
            native_window_screen_y,next.capture_protected);
        if(!::window) return false;
        auto api=next.backend==gallery::RenderBackend::CPU ? GraphicsManager::CPU :
            next.backend==gallery::RenderBackend::OpenGL ? GraphicsManager::OPENGL : GraphicsManager::VULKAN;
        ::graphics=GraphicsManager::getGraphicsInterface(api);
        if(::graphics->Init_Render(::window,native_window_screen_x,native_window_screen_y,create_context,next.capture_protected))
            return true;
        graphics.reset();android::ANativeWindowCreator::Destroy(::window);::window=nullptr;
        return false;
    };
    if(!activate(options,true)) {
        std::fprintf(stderr,"sk-imgui-ui: failed to initialize the requested renderer\n");
        return 4;
    }

    FrameWake wake;
    Touch::SetWakeHandler(FrameWake::Notify,&wake);
    gallery::SetWakeHandler(FrameWake::Notify,&wake);
    if (!Touch::Init({(float)::abs_ScreenX, (float)::abs_ScreenY}, false)) { // 最后一个参数改成true 只监听
        __android_log_print(ANDROID_LOG_WARN, "Surface",
                            "[!] Touch input is unavailable; the window is read-only");
    }
    Touch::setOrientation(displayInfo.orientation);

    gallery::ConfigurePreferences(settings_path);
    gallery::ConfigureRendering(options);
    ::init_My_drawdata(); // 初始化绘制数据
    AndroidIme::Init();
    AndroidHaptics::Init();
    static bool flag = true;
    auto &profiler=gallery::Profiler();
    using Clock=std::chrono::steady_clock;
    auto active_until=Clock::now()+std::chrono::milliseconds(250);
    int exit_code=0;
    while (flag && !stop_requested) {
        auto frame_start=Clock::now();
        if(wake.Drain()) active_until=frame_start+std::chrono::milliseconds(250);
        profiler.BeginFrame();
        drawBegin();
        Touch::Poll();
        AndroidIme::Poll();
        AndroidHaptics::Poll();
        graphics->NewFrame();
        profiler.EndInput();

        Layout_tick_UI(&flag);
        AndroidIme::EndFrame();
        profiler.EndBuild();

        graphics->EndFrame();
        profiler.EndFrame();
        auto requested=gallery::RenderingOptions();
        if(flag && !stop_requested && requested!=options) {
            // The old producer (GPU or CPU) owns its BufferQueue connection.
            // Give each new backend a fresh Surface instead of attempting to
            // lock a GPU-owned queue. Keep ImGui, input and application state.
            graphics->Shutdown(false);graphics.reset();
            android::ANativeWindowCreator::Destroy(::window);::window=nullptr;
            if(activate(requested,false)) options=requested;
            else {
                gallery::ConfigureRendering(options);
                if(!activate(options,false)) {exit_code=4;break;}
                gallery::Notify("切换失败，已恢复原渲染设置");
            }
            active_until=Clock::now()+std::chrono::milliseconds(250);
        }
        gallery::FlushPreferences();
        auto request=skui::CurrentFrameRequest();
        bool active=request.continuous || ImGui::GetIO().WantTextInput || ImGui::IsAnyMouseDown() || Clock::now()<active_until;
        if(!continuous_rendering && !active && flag && !stop_requested) {
            double elapsed=std::chrono::duration<double>(Clock::now()-frame_start).count();
            wake.Wait(std::max(0.0,std::min(.1-elapsed,request.wake_after_seconds-elapsed)),AndroidIme::ActivityFd());
        }
    }

    gallery::FlushPreferences(true);
    gallery::Shutdown();
    AndroidIme::Shutdown();
    AndroidHaptics::Shutdown();
    Touch::Close();
    Touch::SetWakeHandler(nullptr);
    if(graphics) graphics->Shutdown();
    else if(ImGui::GetCurrentContext()) ImGui::DestroyContext();
    android::ANativeWindowCreator::Destroy(::window);
    close(lock_fd);
    return exit_code;
}
