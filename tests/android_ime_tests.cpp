// Device integration harness. Uses the real adapter and APK lifecycle; only the
// direct-host rejection and renderer's frame clock are simulated by default.
#include "AndroidIme.h"
#include "skui/skui.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace {
int frame = 0;
skui::TextInputHandler input_handler = nullptr;
void *input_data = nullptr;
}
namespace ImGui { int GetFrameCount() { return frame; } }
namespace skui {
void SetTextInputHandler(TextInputHandler handler, void *data) {
    input_handler = handler;
    input_data = data;
}
}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && std::strcmp(argv[1], "--ime-apk-host") == 0) return AndroidIme::RunApkHost();
    if (argc > 1 && std::strcmp(argv[1], "--ime-host") == 0) {
        if (std::getenv("SKUI_TEST_REAL_DIRECT")) return AndroidIme::RunHost();
        std::puts("SKUI R\nSKUI E 556e6b6e6f776e207069643d74657374207569643d31303030\nSKUI F");
        char command[64];
        while (std::fgets(command, sizeof(command), stdin) && command[0] != 'Q') { }
        return 0;
    }
    std::string mode = argc > 1 ? argv[1] : "input";
    if (mode == "direct" || mode == "direct-warm") setenv("SKUI_TEST_REAL_DIRECT", "1", 1);
    char buffer[256] = "你好😀";
    int selection = static_cast<int>(std::strlen(buffer));
    bool shown = false, done = false, cancelled = false, failed = false;
    bool switched = false;
    int opens = 0;
    bool idle_reported = false;
    ImGuiID field = 42;
    auto began = std::chrono::steady_clock::now();
    auto shown_at = began;
    auto requested_at = began;
    AndroidIme::Init();
    std::printf("[TEST] pid=%d mode=%s\n", getpid(), mode.c_str());
    while (std::chrono::steady_clock::now() - began < std::chrono::seconds(65)) {
        ++frame;
        AndroidIme::Poll();
        auto error = AndroidIme::ConsumeError();
        if (!error.empty()) { std::fprintf(stderr, "[TEST] error=%s\n", error.c_str()); failed = true; break; }
        if ((mode == "warm" || mode == "direct-warm") &&
                std::chrono::steady_clock::now()-began < std::chrono::seconds(1)) {
            AndroidIme::EndFrame();
            requested_at=std::chrono::steady_clock::now();
            usleep(10000);
            continue;
        }
        if (mode == "switch" && shown && !switched &&
                std::chrono::steady_clock::now()-shown_at > std::chrono::milliseconds(300)) {
            switched=true;field=43;
            std::strcpy(buffer,"第二个😀");selection=static_cast<int>(std::strlen(buffer));
            std::puts("[TEST] switched field");
        }
        if (!cancelled) {
            skui::TextInputEvent event{field, buffer, sizeof(buffer), {}, {}, true, frame == 1, selection, selection};
            input_handler(event, input_data);
            selection = event.selection_end;
            if (event.changed) std::printf("[TEST] text=%s selection=%d\n", buffer, selection);
            if (event.finished) { done = true; break; }
        }
        if (!shown && AndroidIme::KeyboardHeight() > 0) {
            shown = true;
            shown_at = std::chrono::steady_clock::now();
            ++opens;
            auto latency=std::chrono::duration<double,std::milli>(shown_at-requested_at).count();
            std::printf("[TEST] keyboard=%g latency_ms=%.0f open=%d\n", AndroidIme::KeyboardHeight(),latency,opens);
        }
        if (shown && mode == "disconnect") {
            std::puts("[TEST] disconnecting renderer without Shutdown");
            _exit(0);
        }
        const bool lifecycle = mode == "reopen" || mode == "reuse" || mode == "expiry" || mode == "hold" || mode == "churn";
        auto cancel_delay = mode == "hold" && opens == 2 ? std::chrono::milliseconds(11000) : std::chrono::milliseconds(300);
        if (shown && (mode == "cancel" || mode == "warm" || mode == "direct-warm" || lifecycle) &&
                std::chrono::steady_clock::now() - shown_at > cancel_delay)
            cancelled = true;
        AndroidIme::EndFrame();
        auto idle_age = std::chrono::steady_clock::now() - shown_at;
        if (cancelled && mode == "expiry" && opens == 1 && !idle_reported && idle_age > std::chrono::seconds(12)) {
            idle_reported = true;
            std::puts("[TEST] grace expired");
        }
        if (cancelled && mode == "churn" && opens == 1 && !switched && idle_age > std::chrono::milliseconds(400)) {
            switched = true; cancelled = false; field = 43;
            std::puts("[TEST] transient activation while closing");
        }
        if (mode == "churn" && opens == 1 && !idle_reported && idle_age > std::chrono::milliseconds(900)) {
            idle_reported = true;
            std::puts("[TEST] resume helper");
        }
        auto reopen_delay = mode == "churn" ? std::chrono::milliseconds(1100) : mode == "expiry" ? std::chrono::milliseconds(13000) :
                mode == "hold" ? std::chrono::milliseconds(8000) :
                mode == "reuse" ? std::chrono::milliseconds(2300) : std::chrono::milliseconds(400);
        if (cancelled && lifecycle && opens == 1 && idle_age > reopen_delay) {
            shown=cancelled=false;field=43;requested_at=std::chrono::steady_clock::now();
            std::puts("[TEST] reopening input");
        }
        if (cancelled && (!lifecycle || opens == 2) &&
                std::chrono::steady_clock::now() - shown_at > cancel_delay + std::chrono::seconds(2)) { done = true; break; }
        usleep(10000);
    }
    AndroidIme::Shutdown();
    std::printf("[TEST] shown=%d done=%d final=%s\n", shown, done, buffer);
    return shown && done && !failed ? 0 : 1;
}
