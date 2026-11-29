#pragma once
namespace gallery {
enum class RenderBackend {Vulkan,OpenGL,CPU};
struct RenderOptions {
    RenderBackend backend=RenderBackend::Vulkan;
    bool capture_protected=false;
};
inline bool operator==(RenderOptions a,RenderOptions b) {
    return a.backend==b.backend && a.capture_protected==b.capture_protected;
}
inline bool operator!=(RenderOptions a,RenderOptions b) {return !(a==b);}
} // namespace gallery
