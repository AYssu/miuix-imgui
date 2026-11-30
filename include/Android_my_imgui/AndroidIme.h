#pragma once
#include <string>

namespace AndroidIme {
// Starts a non-focusing direct capability probe; Poll drives it asynchronously.
// APK installation remains on demand, after an editor is activated.
void Init();
void Poll();
void EndFrame();
// Rendering-thread descriptor; valid until Poll/EndFrame/Shutdown changes it.
int ActivityFd();
float KeyboardHeight();
std::string ConsumeError();
void Shutdown();
int RunHost();
int RunApkHost();
int Diagnose(bool temporary_apk = false);
} // namespace AndroidIme
