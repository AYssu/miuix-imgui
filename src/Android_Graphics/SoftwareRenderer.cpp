// By Emil Ernerfeldt 2018
// LICENSE:
//   This software is dual-licensed to the public domain and under the following
//   license: you are granted a perpetual, irrevocable license to copy, modify,
//   publish, and distribute this file as you see fit.
// Adapted from the user-provided cpu渲染示例_20261125.zip (imgui_sw.cpp).
// Local changes: ImGui 1.93 managed textures, stride, viewport transforms,
// index/vertex offsets, bilinear sampling and owned worker shutdown.
// Original license above applies to the adapted rasterization routines.
#include "SoftwareRenderer.h"
#include <cstring>
#include <memory>
#include <system_error>

#include <algorithm>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <utility>
#include <cassert>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <new>
#include <sys/resource.h>

#include "imgui.h"

namespace imgui_sw {
namespace {

// 项目改动: CPU软渲染多线程分带 —— 帧缓冲按水平带切给工作线程并行绘制。
// 带间行范围不相交, 画家算法在带内顺序不变, 故结果与单线程逐像素一致。
// tl_带y0/tl_带y1 为当前线程的绘制行范围 [y0,y1), 单线程时保持 [0,INT_MAX) 无影响。
static thread_local int tl_带y0 = 0;
static thread_local int tl_带y1 = 0x7fffffff;

struct Stats
{
	int    uniform_triangle_pixels            = 0;
	int    textured_triangle_pixels           = 0;
	int    gradient_triangle_pixels           = 0;
	int    font_pixels                        = 0;
	double uniform_rectangle_pixels           = 0;
	double textured_rectangle_pixels          = 0;
	double gradient_rectangle_pixels          = 0;
	double gradient_textured_rectangle_pixels = 0;
};

struct Texture
{
	const uint8_t*  pixels;   // 8-bit alpha(字体图集)
	const uint32_t* pixels32; // RGBA图片(项目扩展, 与pixels二选一)
	int             width;
	int             height;
};

using TextureMap = std::unordered_map<ImTextureID, Texture>;
struct SwOptions { bool optimize_text=true, optimize_rectangles=true; };

struct PaintTarget
{
	uint32_t* pixels;
	int       width;
	int       height;
	int       stride;
	ImVec2    origin;
	ImVec2    white_uv;
	const TextureMap* textures;
	ImVec2    scale; // Multiply ImGui (point) coordinates with this to get pixel coordinates.
};

// ----------------------------------------------------------------------------

struct ColorInt
{
	uint32_t a, b, g, r;

	ColorInt() = default;

	explicit ColorInt(uint32_t x)
	{
		a = (x >> IM_COL32_A_SHIFT) & 0xFFu;
		b = (x >> IM_COL32_B_SHIFT) & 0xFFu;
		g = (x >> IM_COL32_G_SHIFT) & 0xFFu;
		r = (x >> IM_COL32_R_SHIFT) & 0xFFu;
	}

	uint32_t toUint32() const
	{
		return (a << 24u) | (b << 16u) | (g << 8u) | r;
	}
};

ColorInt blend(ColorInt target, ColorInt source)
{
	ColorInt result;
	// 项目改动: alpha也按over合成(target.rgb视为已预乘), 使输出保持"预乘alpha"不变式
	result.a = source.a + target.a * (255 - source.a) / 255;
	result.b = (source.b * source.a + target.b * (255 - source.a)) / 255;
	result.g = (source.g * source.a + target.g * (255 - source.a)) / 255;
	result.r = (source.r * source.a + target.r * (255 - source.a)) / 255;
	return result;
}

// ----------------------------------------------------------------------------
// Used for interpolating vertex attributes (color and texture coordinates) in a triangle.

struct Barycentric
{
	double w0, w1, w2;
};

Barycentric operator*(const double f, const Barycentric& va)
{
	return { f * va.w0, f * va.w1, f * va.w2 };
}

void operator+=(Barycentric& a, const Barycentric& b)
{
	a.w0 += b.w0;
	a.w1 += b.w1;
	a.w2 += b.w2;
}

Barycentric operator+(const Barycentric& a, const Barycentric& b)
{
	return Barycentric{ a.w0 + b.w0, a.w1 + b.w1, a.w2 + b.w2 };
}

// ----------------------------------------------------------------------------
// Useful operators on ImGui vectors:

ImVec2 operator*(const float f, const ImVec2& v)
{
	return ImVec2{f * v.x, f * v.y};
}

ImVec2 operator+(const ImVec2& a, const ImVec2& b)
{
	return ImVec2{a.x + b.x, a.y + b.y};
}

ImVec2 operator-(const ImVec2& a, const ImVec2& b)
{
	return ImVec2{a.x - b.x, a.y - b.y};
}

bool operator!=(const ImVec2& a, const ImVec2& b)
{
	return a.x != b.x || a.y != b.y;
}

ImVec4 operator*(const float f, const ImVec4& v)
{
	return ImVec4{f * v.x, f * v.y, f * v.z, f * v.w};
}

ImVec4 operator+(const ImVec4& a, const ImVec4& b)
{
	return ImVec4{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
}

// ----------------------------------------------------------------------------
// Copies of functions in ImGui, inlined for speed:

ImVec4 color_convert_u32_to_float4(ImU32 in)
{
	const float s = 1.0f / 255.0f;
	return ImVec4(
		((in >> IM_COL32_R_SHIFT) & 0xFF) * s,
		((in >> IM_COL32_G_SHIFT) & 0xFF) * s,
		((in >> IM_COL32_B_SHIFT) & 0xFF) * s,
		((in >> IM_COL32_A_SHIFT) & 0xFF) * s);
}

ImU32 color_convert_float4_to_u32(const ImVec4& in)
{
	ImU32 out;
	out  = uint32_t(std::clamp(in.x,0.f,1.f) * 255.0f + 0.5f) << IM_COL32_R_SHIFT;
	out |= uint32_t(std::clamp(in.y,0.f,1.f) * 255.0f + 0.5f) << IM_COL32_G_SHIFT;
	out |= uint32_t(std::clamp(in.z,0.f,1.f) * 255.0f + 0.5f) << IM_COL32_B_SHIFT;
	out |= uint32_t(std::clamp(in.w,0.f,1.f) * 255.0f + 0.5f) << IM_COL32_A_SHIFT;
	return out;
}

// ----------------------------------------------------------------------------
// For fast and subpixel-perfect triangle rendering we used fixed point arithmetic.
// To keep the code simple we use 64 bits to avoid overflows.

using Int = int64_t;
const Int kFixedBias = 256;

struct Point
{
	Int x, y;
};

Int orient2d(const Point& a, const Point& b, const Point& c)
{
	return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

Int as_int(float v)
{
	return static_cast<Int>(std::floor(v * kFixedBias));
}

Point as_point(ImVec2 v)
{
	return Point{as_int(v.x), as_int(v.y)};
}

// ----------------------------------------------------------------------------

float min3(float a, float b, float c)
{
	if (a < b && a < c) { return a; }
	return b < c ? b : c;
}

float max3(float a, float b, float c)
{
	if (a > b && a > c) { return a; }
	return b > c ? b : c;
}

double barycentric(const ImVec2& a, const ImVec2& b, const ImVec2& point)
{
	return (double(b.x)-a.x)*(double(point.y)-a.y) - (double(b.y)-a.y)*(double(point.x)-a.x);
}

inline uint32_t sample_texture32(const Texture& texture, const ImVec2& uv)
{
    float x=std::clamp(uv.x*texture.width-.5f,0.f,float(texture.width-1));
    float y=std::clamp(uv.y*texture.height-.5f,0.f,float(texture.height-1));
    int x0=int(x),y0=int(y),x1=std::min(x0+1,texture.width-1),y1=std::min(y0+1,texture.height-1);
    auto at=[&](int px,int py) {return texture.pixels32 ? texture.pixels32[py*texture.width+px]
        : IM_COL32(255,255,255,texture.pixels[py*texture.width+px]);};
    uint32_t p00=at(x0,y0),p10=at(x1,y0),p01=at(x0,y1),p11=at(x1,y1),result=0;
    float fx=x-x0,fy=y-y0;
    for(int shift=0;shift<32;shift+=8) {
        auto c=[&](uint32_t p){return float((p>>shift)&255);};
        float top=c(p00)+(c(p10)-c(p00))*fx, bottom=c(p01)+(c(p11)-c(p01))*fx;
        result|=uint32_t(top+(bottom-top)*fy+.5f)<<shift;
    }
    return result;
}
inline uint8_t sample_texture(const Texture& texture,const ImVec2& uv)
{
    return uint8_t(sample_texture32(texture,uv)>>IM_COL32_A_SHIFT);
}

void paint_uniform_rectangle(
	const PaintTarget& target,
	const ImVec2&      min_f,
	const ImVec2&      max_f,
	const ColorInt&    color,
	Stats*             stats)
{
	// Integer bounding box [min, max):
	int min_x_i = static_cast<int>(target.scale.x * (min_f.x - target.origin.x) + 0.5f);
	int min_y_i = static_cast<int>(target.scale.y * (min_f.y - target.origin.y) + 0.5f);
	int max_x_i = static_cast<int>(target.scale.x * (max_f.x - target.origin.x) + 0.5f);
	int max_y_i = static_cast<int>(target.scale.y * (max_f.y - target.origin.y) + 0.5f);

	// Clamp to render target:
	min_x_i = std::max(min_x_i, 0);
	min_y_i = std::max(min_y_i, 0);
	max_x_i = std::min(max_x_i, target.width);
	max_y_i = std::min(max_y_i, target.height);

	// 项目改动: 多线程分带行裁剪
	min_y_i = std::max(min_y_i, tl_带y0);
	max_y_i = std::min(max_y_i, tl_带y1);

	// 项目改动: 完全裁剪时直接返回, 防止下方"缓存首像素"预读越界
	if (min_x_i >= max_x_i || min_y_i >= max_y_i) { return; }

	stats->uniform_rectangle_pixels += (max_x_i - min_x_i) * (max_y_i - min_y_i);

	// We often blend the same colors over and over again, so optimize for this (saves 25% total cpu):
	uint32_t last_target_pixel = target.pixels[min_y_i * target.stride + min_x_i];
	uint32_t last_output = blend(ColorInt(last_target_pixel), color).toUint32();

	for (int y = min_y_i; y < max_y_i; ++y) {
		for (int x = min_x_i; x < max_x_i; ++x) {
			uint32_t& target_pixel = target.pixels[y * target.stride + x];
			if (target_pixel == last_target_pixel) {
				target_pixel = last_output;
				continue;
			}
			last_target_pixel = target_pixel;
			target_pixel = blend(ColorInt(target_pixel), color).toUint32();
			last_output = target_pixel;
		}
	}
}

void paint_uniform_textured_rectangle(
	const PaintTarget& target,
	const Texture&     texture,
	const ImVec4&      clip_rect,
	const ImDrawVert&  min_v,
	const ImDrawVert&  max_v,
	Stats*             stats)
{
	const ImVec2 min_p = ImVec2(target.scale.x * (min_v.pos.x - target.origin.x), target.scale.y * (min_v.pos.y - target.origin.y));
	const ImVec2 max_p = ImVec2(target.scale.x * (max_v.pos.x - target.origin.x), target.scale.y * (max_v.pos.y - target.origin.y));

	// Find bounding box:
	float min_x_f = min_p.x;
	float min_y_f = min_p.y;
	float max_x_f = max_p.x;
	float max_y_f = max_p.y;

	// Clip against clip_rect:
	min_x_f = std::max(min_x_f, target.scale.x * (clip_rect.x - target.origin.x));
	min_y_f = std::max(min_y_f, target.scale.y * (clip_rect.y - target.origin.y));
	max_x_f = std::min(max_x_f, target.scale.x * (clip_rect.z - target.origin.x) - 0.5f);
	max_y_f = std::min(max_y_f, target.scale.y * (clip_rect.w - target.origin.y) - 0.5f);

	// Integer bounding box [min, max):
	int min_x_i = static_cast<int>(min_x_f);
	int min_y_i = static_cast<int>(min_y_f);
	int max_x_i = static_cast<int>(max_x_f + 1.0f);
	int max_y_i = static_cast<int>(max_y_f + 1.0f);

	// Clip against render target:
	min_x_i = std::max(min_x_i, 0);
	min_y_i = std::max(min_y_i, 0);
	max_x_i = std::min(max_x_i, target.width);
	max_y_i = std::min(max_y_i, target.height);

	// 项目改动: 多线程分带行裁剪
	min_y_i = std::max(min_y_i, tl_带y0);
	max_y_i = std::min(max_y_i, tl_带y1);

	if (min_x_i >= max_x_i || min_y_i >= max_y_i) { return; }

	stats->font_pixels += (max_x_i - min_x_i) * (max_y_i - min_y_i);

	const auto topleft = ImVec2(min_x_i + 0.5f,
	                            min_y_i + 0.5f);

	const ImVec2 delta_uv_per_pixel = {
		(max_v.uv.x - min_v.uv.x) / (max_p.x - min_p.x),
		(max_v.uv.y - min_v.uv.y) / (max_p.y - min_p.y),
	};
	const ImVec2 uv_topleft = {
		min_v.uv.x + (topleft.x - min_p.x) * delta_uv_per_pixel.x,
		min_v.uv.y + (topleft.y - min_p.y) * delta_uv_per_pixel.y,
	};
	ImVec2 current_uv = uv_topleft;

	for (int y = min_y_i; y < max_y_i; ++y) {
        current_uv.y=min_v.uv.y+(y+.5f-min_p.y)*delta_uv_per_pixel.y;
		current_uv.x = uv_topleft.x;
		for (int x = min_x_i; x < max_x_i; ++x, current_uv.x += delta_uv_per_pixel.x) {
			uint32_t& target_pixel = target.pixels[y * target.stride + x];

			// 项目扩展: RGBA图片纹理(ESP头像/图标等), 按顶点色调制后混合
			if (texture.pixels32 != nullptr) {
				ColorInt source_color = ColorInt(sample_texture32(texture, current_uv));
				const ColorInt vc = ColorInt(min_v.col);
				source_color.r = source_color.r * vc.r / 255;
				source_color.g = source_color.g * vc.g / 255;
				source_color.b = source_color.b * vc.b / 255;
				source_color.a = source_color.a * vc.a / 255;
				if (source_color.a == 0) { continue; }
				if (source_color.a == 255) {
					target_pixel = source_color.toUint32();
					continue;
				}
				target_pixel = blend(ColorInt(target_pixel), source_color).toUint32();
				continue;
			}

			const uint8_t texel = sample_texture(texture, current_uv);

			// The font texture is all black or all white, so optimize for this:
			if (texel == 0) { continue; }
			if (texel == 255) {
				// 项目改动: 半透明顶点色(淡入动画)仍需混合, 不能直接覆盖
				if (((min_v.col >> IM_COL32_A_SHIFT) & 0xFFu) == 0xFFu) {
					target_pixel = min_v.col;
					continue;
				}
				target_pixel = blend(ColorInt(target_pixel), ColorInt(min_v.col)).toUint32();
				continue;
			}

			// Other textured rectangles
			ColorInt source_color = ColorInt(min_v.col);
			source_color.a = source_color.a * texel / 255;
			target_pixel = blend(ColorInt(target_pixel), source_color).toUint32();
		}
	}
}

// 项目改动: 无纹理纯色三角形扫描线快路径。
// 圆角卡片/圆/线等大图元占CPU绘制大头, 原版逐像素3×orient2d+重心插值太慢;
// 这里每行只算两次边交点然后Span填充+blend缓存, 像素中心规则与原光栅器一致。
void paint_triangle_solid(
	const PaintTarget& target,
	const ImVec4&      clip_rect,
	ImVec2             pa,
	ImVec2             pb,
	ImVec2             pc,
	uint32_t           col,
	Stats*             stats)
{
	// 按y排序: pa.y <= pb.y <= pc.y
	if (pb.y < pa.y) std::swap(pa, pb);
	if (pc.y < pa.y) std::swap(pa, pc);
	if (pc.y < pb.y) std::swap(pb, pc);

	// y向包围盒裁剪(与paint_triangle同规则) + 分带行裁剪
	const float min_y_f = std::max(pa.y, target.scale.y * (clip_rect.y - target.origin.y));
	const float max_y_f = std::min(pc.y, target.scale.y * (clip_rect.w - target.origin.y) - 0.5f);
	int min_y_i = std::max(static_cast<int>(min_y_f), 0);
	int max_y_i = std::min(static_cast<int>(max_y_f + 1.0f), target.height);
	min_y_i = std::max(min_y_i, tl_带y0);
	max_y_i = std::min(max_y_i, tl_带y1);
	if (min_y_i >= max_y_i) { return; }

	// x向裁剪范围(每行Span再夹一次)
	const int clip_x0 = std::max(static_cast<int>(target.scale.x * (clip_rect.x - target.origin.x)), 0);
	const int clip_x1 = std::min(static_cast<int>(target.scale.x * (clip_rect.z - target.origin.x) - 0.5f + 1.0f), target.width);

	const float dy02 = pc.y - pa.y;
	if (dy02 <= 0.0f) { return; }
	const float k02 = (pc.x - pa.x) / dy02;                 // 长边 pa→pc 斜率
	const float dy01 = pb.y - pa.y;
	const float k01 = dy01 > 0.0f ? (pb.x - pa.x) / dy01 : 0.0f;  // 上半短边
	const float dy12 = pc.y - pb.y;
	const float k12 = dy12 > 0.0f ? (pc.x - pb.x) / dy12 : 0.0f;  // 下半短边

	const ColorInt 源色(col);
	uint32_t last_target_pixel = 0;
	uint32_t last_output = blend(ColorInt(0u), 源色).toUint32();

	for (int y = min_y_i; y < max_y_i; ++y) {
		const float yc = y + 0.5f;                 // 像素中心
		if (yc < pa.y || yc >= pc.y) { continue; }
		float xl = pa.x + (yc - pa.y) * k02;       // 长边交点
		float xr;
		if (dy01 > 0.0f && yc < pb.y) { xr = pa.x + (yc - pa.y) * k01; }  // 上半: 短边pa→pb
		else if (dy12 > 0.0f)         { xr = pb.x + (yc - pb.y) * k12; }  // 下半: 短边pb→pc
		else                          { xr = pb.x; }                      // 平顶退化
		if (xl > xr) std::swap(xl, xr);

		int x0 = std::max(static_cast<int>(xl + 0.5f), clip_x0);
		int x1 = std::min(static_cast<int>(xr + 0.5f), clip_x1);
		if (x0 >= x1) { continue; }

		stats->uniform_triangle_pixels += x1 - x0;
		uint32_t* row = target.pixels + y * target.stride;
		for (int x = x0; x < x1; ++x) {
			uint32_t& px = row[x];
			if (px == last_target_pixel) { px = last_output; continue; }
			last_target_pixel = px;
			px = blend(ColorInt(px), 源色).toUint32();
			last_output = px;
		}
	}
}

// When two triangles share an edge, we want to draw the pixels on that edge exactly once.
// The edge will be the same, but the direction will be the opposite
// (assuming the two triangles have the same winding order).
// Which edge wins? This functions decides.
bool is_dominant_edge(ImVec2 edge)
{
	// return edge.x < 0 || (edge.x == 0 && edge.y > 0);
	return edge.y > 0 || (edge.y == 0 && edge.x < 0);
}

// Handles triangles in any winding order (CW/CCW)
void paint_triangle(
	const PaintTarget& target,
	const Texture*     texture,
	const ImVec4&      clip_rect,
	const ImDrawVert&  v0,
	const ImDrawVert&  v1,
	const ImDrawVert&  v2,
	Stats*             stats)
{
	const ImVec2 p0 = ImVec2(target.scale.x * (v0.pos.x - target.origin.x), target.scale.y * (v0.pos.y - target.origin.y));
	const ImVec2 p1 = ImVec2(target.scale.x * (v1.pos.x - target.origin.x), target.scale.y * (v1.pos.y - target.origin.y));
	const ImVec2 p2 = ImVec2(target.scale.x * (v2.pos.x - target.origin.x), target.scale.y * (v2.pos.y - target.origin.y));

	const auto rect_area = barycentric(p0, p1, p2); // Can be positive or negative depending on winding order
	if (rect_area == 0.0f) { return; }
	// if (rect_area < 0.0f) { return paint_triangle(target, texture, clip_rect, v0, v2, v1, stats); }

	// 项目改动: 无纹理纯色三角形走扫描线快路径(全透明直接跳过)
	if (texture == nullptr && v0.col == v1.col && v1.col == v2.col) {
		if (((v0.col >> IM_COL32_A_SHIFT) & 0xFFu) != 0) {
			paint_triangle_solid(target, clip_rect, p0, p1, p2, v0.col, stats);
		}
		return;
	}

	// Find bounding box:
	float min_x_f = min3(p0.x, p1.x, p2.x);
	float min_y_f = min3(p0.y, p1.y, p2.y);
	float max_x_f = max3(p0.x, p1.x, p2.x);
	float max_y_f = max3(p0.y, p1.y, p2.y);

	// Clip against clip_rect:
	min_x_f = std::max(min_x_f, target.scale.x * (clip_rect.x - target.origin.x));
	min_y_f = std::max(min_y_f, target.scale.y * (clip_rect.y - target.origin.y));
	max_x_f = std::min(max_x_f, target.scale.x * (clip_rect.z - target.origin.x) - 0.5f);
	max_y_f = std::min(max_y_f, target.scale.y * (clip_rect.w - target.origin.y) - 0.5f);

	// Integer bounding box [min, max):
	int min_x_i = static_cast<int>(min_x_f);
	int min_y_i = static_cast<int>(min_y_f);
	int max_x_i = static_cast<int>(max_x_f + 1.0f);
	int max_y_i = static_cast<int>(max_y_f + 1.0f);

	// Clip against render target:
	min_x_i = std::max(min_x_i, 0);
	min_y_i = std::max(min_y_i, 0);
	max_x_i = std::min(max_x_i, target.width);
	max_y_i = std::min(max_y_i, target.height);

	// 项目改动: 多线程分带行裁剪 + 空包围盒早退(省掉下方整套重心坐标初始化)
	min_y_i = std::max(min_y_i, tl_带y0);
	max_y_i = std::min(max_y_i, tl_带y1);
	if (min_x_i >= max_x_i || min_y_i >= max_y_i) { return; }

	// ------------------------------------------------------------------------
	// Set up interpolation of barycentric coordinates:

    // Analytic derivatives avoid subtracting large float determinants for
    // skinny rounded-image triangles far down the screen (visible UV streaks).
    const Barycentric bary_dx{(double(p1.y)-p2.y)/rect_area,
        (double(p2.y)-p0.y)/rect_area,(double(p0.y)-p1.y)/rect_area};

	// ------------------------------------------------------------------------
	// For pixel-perfect inside/outside testing:

	const int sign = rect_area > 0 ? 1 : -1; // winding order?

	const int bias0i = is_dominant_edge(p2 - p1) ? 0 : -1;
	const int bias1i = is_dominant_edge(p0 - p2) ? 0 : -1;
	const int bias2i = is_dominant_edge(p1 - p0) ? 0 : -1;

	const auto p0i = as_point(p0);
	const auto p1i = as_point(p1);
	const auto p2i = as_point(p2);

	// ------------------------------------------------------------------------

	const bool has_uniform_color = (v0.col == v1.col && v1.col == v2.col);

	const ImVec4 c0 = color_convert_u32_to_float4(v0.col);
	const ImVec4 c1 = color_convert_u32_to_float4(v1.col);
	const ImVec4 c2 = color_convert_u32_to_float4(v2.col);

	// We often blend the same colors over and over again, so optimize for this (saves 10% total cpu):
	uint32_t last_target_pixel = 0;
	uint32_t last_output = blend(ColorInt(last_target_pixel), ColorInt(v0.col)).toUint32();

	for (int y = min_y_i; y < max_y_i; ++y) {
		const ImVec2 point{min_x_i+.5f,y+.5f};
        Barycentric bary{barycentric(p1,p2,point)/rect_area,
            barycentric(p2,p0,point)/rect_area,barycentric(p0,p1,point)/rect_area};

		bool has_been_inside_this_row = false;

		for (int x = min_x_i; x < max_x_i; ++x) {
			const auto w0 = bary.w0;
			const auto w1 = bary.w1;
			const auto w2 = bary.w2;
			bary += bary_dx;

			{
				// Inside/outside test:
				const auto p = Point{kFixedBias * x + kFixedBias / 2, kFixedBias * y + kFixedBias / 2};
				const auto w0i = sign * orient2d(p1i, p2i, p) + bias0i;
				const auto w1i = sign * orient2d(p2i, p0i, p) + bias1i;
				const auto w2i = sign * orient2d(p0i, p1i, p) + bias2i;
				if (w0i < 0 || w1i < 0 || w2i < 0) {
					if (has_been_inside_this_row) {
						break; // Gives a nice 10% speedup
					} else {
						continue;
					}
				}
			}
			has_been_inside_this_row = true;

			uint32_t& target_pixel = target.pixels[y * target.stride + x];

			if (has_uniform_color && !texture) {
				stats->uniform_triangle_pixels += 1;
				if (target_pixel == last_target_pixel) {
					target_pixel = last_output;
					continue;
				}
				last_target_pixel = target_pixel;
				target_pixel = blend(ColorInt(target_pixel), ColorInt(v0.col)).toUint32();
				last_output = target_pixel;
				continue;
			}

			ImVec4 src_color;

			if (has_uniform_color) {
				src_color = c0;
			} else {
				stats->gradient_triangle_pixels += 1;
				src_color = w0 * c0 + w1 * c1 + w2 * c2;
			}

			if (texture) {
				stats->textured_triangle_pixels += 1;
				const ImVec2 uv = w0 * v0.uv + w1 * v1.uv + w2 * v2.uv;
				if (texture->pixels32 != nullptr) {
					// 项目扩展: RGBA图片纹理, 按顶点色调制
					const ImVec4 tc = color_convert_u32_to_float4(sample_texture32(*texture, uv));
					src_color.x *= tc.x;
					src_color.y *= tc.y;
					src_color.z *= tc.z;
					src_color.w *= tc.w;
				} else {
					src_color.w *= sample_texture(*texture, uv) / 255.0f;
				}
			}

			if (src_color.w <= 0.0f) { continue; } // Transparent.
			if (src_color.w >= 1.0f) {
				// Opaque, no blending needed:
				target_pixel = color_convert_float4_to_u32(src_color);
				continue;
			}

			ImVec4 target_color = color_convert_u32_to_float4(target_pixel);
			ImVec4 blended_color = src_color.w * src_color + (1.0f - src_color.w) * target_color;
			// 项目改动: alpha按over合成(target视为已预乘), 输出保持"预乘alpha"
			blended_color.w = src_color.w + target_color.w * (1.0f - src_color.w);
			target_pixel = color_convert_float4_to_u32(blended_color);
		}

	}
}

void paint_draw_cmd(
	const PaintTarget& target,
	const ImDrawVert*  vertices,
	const ImDrawIdx*   idx_buffer,
	const ImDrawCmd&   pcmd,
	const SwOptions&   options,
	Stats*             stats)
{
	// 项目改动: 字体图集或已注册RGBA图片之外的一律跳过(原版对未知纹理解引用野指针必崩)
	auto found=target.textures->find(pcmd.GetTexID());
	if(found==target.textures->end()) return;
	const Texture* texture=&found->second;

	// 项目改动: 多线程分带 —— 整条命令的裁剪矩形与本带行范围不相交则直接跳过
	if (target.scale.y * (pcmd.ClipRect.w - target.origin.y) <= tl_带y0 ||
	    target.scale.y * (pcmd.ClipRect.y - target.origin.y) >= tl_带y1) { return; }

	// ImGui uses the first pixel for "white".
	// 项目改动: 1.88的白像素在TexUvWhitePixel处, 不再是图集(0,0)
	const ImVec2 white_uv = target.white_uv;

	for (int i = 0; i + 3 <= pcmd.ElemCount; ) {
		const ImDrawVert& v0 = vertices[idx_buffer[i + 0]];
		const ImDrawVert& v1 = vertices[idx_buffer[i + 1]];
		const ImDrawVert& v2 = vertices[idx_buffer[i + 2]];

		// Text is common, and is made of textured rectangles. So let's optimize for it.
		// This assumes the ImGui way to layout text does not change.
		if (options.optimize_text && i + 6 <= pcmd.ElemCount &&
		    idx_buffer[i + 3] == idx_buffer[i + 0] && idx_buffer[i + 4] == idx_buffer[i + 2]) {
			const ImDrawVert& v3 = vertices[idx_buffer[i + 5]];

			if (v0.pos.x == v3.pos.x &&
			    v1.pos.x == v2.pos.x &&
			    v0.pos.y == v1.pos.y &&
			    v2.pos.y == v3.pos.y &&
			    v0.uv.x == v3.uv.x &&
			    v1.uv.x == v2.uv.x &&
			    v0.uv.y == v1.uv.y &&
			    v2.uv.y == v3.uv.y)
			{
				const bool has_uniform_color =
					v0.col == v1.col &&
					v0.col == v2.col &&
					v0.col == v3.col;

				const bool has_texture =
					v0.uv != white_uv ||
					v1.uv != white_uv ||
					v2.uv != white_uv ||
					v3.uv != white_uv;

				if (has_uniform_color && has_texture)
				{
					paint_uniform_textured_rectangle(target, *texture, pcmd.ClipRect, v0, v2, stats);
					i += 6;
					continue;
				}
			}
		}

		// A lot of the big stuff are uniformly colored rectangles,
		// so we can save a lot of CPU by detecting them:
		if (options.optimize_rectangles && i + 6 <= pcmd.ElemCount) {
			const ImDrawVert& v3 = vertices[idx_buffer[i + 3]];
			const ImDrawVert& v4 = vertices[idx_buffer[i + 4]];
			const ImDrawVert& v5 = vertices[idx_buffer[i + 5]];

			ImVec2 min, max;
			min.x = min3(v0.pos.x, v1.pos.x, v2.pos.x);
			min.y = min3(v0.pos.y, v1.pos.y, v2.pos.y);
			max.x = max3(v0.pos.x, v1.pos.x, v2.pos.x);
			max.y = max3(v0.pos.y, v1.pos.y, v2.pos.y);

			// Not the prettiest way to do this, but it catches all cases
			// of a rectangle split into two triangles.
			// TODO: Stop it from also assuming duplicate triangles is one rectangle.
			if ((v0.pos.x == min.x || v0.pos.x == max.x) &&
				(v0.pos.y == min.y || v0.pos.y == max.y) &&
				(v1.pos.x == min.x || v1.pos.x == max.x) &&
				(v1.pos.y == min.y || v1.pos.y == max.y) &&
				(v2.pos.x == min.x || v2.pos.x == max.x) &&
				(v2.pos.y == min.y || v2.pos.y == max.y) &&
				(v3.pos.x == min.x || v3.pos.x == max.x) &&
				(v3.pos.y == min.y || v3.pos.y == max.y) &&
				(v4.pos.x == min.x || v4.pos.x == max.x) &&
				(v4.pos.y == min.y || v4.pos.y == max.y) &&
				(v5.pos.x == min.x || v5.pos.x == max.x) &&
				(v5.pos.y == min.y || v5.pos.y == max.y))
			{
				const bool has_uniform_color =
					v0.col == v1.col &&
					v0.col == v2.col &&
					v0.col == v3.col &&
					v0.col == v4.col &&
					v0.col == v5.col;

				const bool has_texture =
					v0.uv != white_uv ||
					v1.uv != white_uv ||
					v2.uv != white_uv ||
					v3.uv != white_uv ||
					v4.uv != white_uv ||
					v5.uv != white_uv;

				min.x = std::max(min.x, pcmd.ClipRect.x);
				min.y = std::max(min.y, pcmd.ClipRect.y);
				max.x = std::min(max.x, pcmd.ClipRect.z - 0.5f);
				max.y = std::min(max.y, pcmd.ClipRect.w - 0.5f);

				if (max.x < min.x || max.y < min.y) { i+=6; continue; } // Completely clipped

				const auto num_pixels = (max.x - min.x) * (max.y - min.y) * target.scale.x * target.scale.y;

				if (has_uniform_color) {
					if (has_texture) {
						stats->textured_rectangle_pixels += num_pixels;
					} else {
						paint_uniform_rectangle(target, min, max, ColorInt(v0.col), stats);
						i += 6;
						continue;
					}
				} else {
					if (has_texture) {
						// I have never encountered these.
						stats->gradient_textured_rectangle_pixels += num_pixels;
					} else {
						// Color picker. TODO: Optimize
						stats->gradient_rectangle_pixels += num_pixels;
					}
				}
			}
		}

		const bool has_texture = (v0.uv != white_uv || v1.uv != white_uv || v2.uv != white_uv);
		paint_triangle(target, has_texture ? texture : nullptr, pcmd.ClipRect, v0, v1, v2, stats);
		i += 3;
	}
}

void paint_draw_list(const PaintTarget& target, const ImDrawList* cmd_list, const SwOptions& options, Stats* stats)
{
	const ImDrawIdx* idx_buffer = cmd_list->IdxBuffer.Data;
	const ImDrawVert* vertices = cmd_list->VtxBuffer.Data;

	for (int cmd_i = 0; cmd_i < cmd_list->CmdBuffer.size(); cmd_i++)
	{
		const ImDrawCmd& pcmd = cmd_list->CmdBuffer[cmd_i];
		if (pcmd.UserCallback) {
			// 项目改动: 多线程分带时回调只在主带(带0)执行一次, 防止副作用重复
			if (pcmd.UserCallback != ImDrawCallback_ResetRenderState &&
                pcmd.UserCallback != ImGui::GetPlatformIO().DrawCallback_ResetRenderState)
                pcmd.UserCallback(cmd_list, &pcmd);
		} else {
			paint_draw_cmd(target, vertices + pcmd.VtxOffset, idx_buffer + pcmd.IdxOffset, pcmd, options, stats);
		}
	}
}

// 项目改动: 遍历全部命令列表绘制(抽出来供分带线程池每个带复用)
void paint_all_lists(const PaintTarget& target, const ImDrawData* draw_data, const SwOptions& options, Stats* stats)
{
    for(auto *list:draw_data->CmdLists)
        paint_draw_list(target,list,options,stats);
}

} // namespace

struct Renderer::Impl {
    struct Image {std::vector<ImU32> pixels;int width=0,height=0;};
    TextureMap textures;
    std::unordered_map<ImTextureID,Image> images;
    ImTextureID next_id=1;
    ImU64 revision=1;
    bool initialized=false,pool_failed=false;
    std::mutex mutex;
    std::condition_variable start,done;
    std::vector<std::thread> workers;
    bool stopping=false;
    unsigned generation=0;
    int remaining=0;
    PaintTarget target{};
    const ImDrawData *draw_data=nullptr;
    SwOptions options;

    void StopWorkers() {
        {std::lock_guard<std::mutex> lock(mutex);stopping=true;}
        start.notify_all();
        for(auto &worker:workers) if(worker.joinable()) worker.join();
        workers.clear();
    }
    ~Impl() {StopWorkers();}
    void StartWorkers() {
        if(!workers.empty() || pool_failed) return;
        int count=int(std::min(4u,std::max(1u,std::thread::hardware_concurrency())))-1;
        try {
            for(int i=0;i<count;++i) workers.emplace_back([this,i] {
                unsigned seen=0;
                for(;;) {
                    std::unique_lock<std::mutex> lock(mutex);
                    start.wait(lock,[&]{return stopping || generation!=seen;});
                    if(stopping) return;
                    seen=generation;
                    auto local=target;auto *data=draw_data;
                    int bands=int(workers.size())+1;
                    lock.unlock();
                    tl_带y0=local.height*(i+1)/bands;
                    tl_带y1=local.height*(i+2)/bands;
                    Stats stats;
                    paint_all_lists(local,data,options,&stats);
                    tl_带y0=0;tl_带y1=0x7fffffff;
                    lock.lock();
                    if(--remaining==0) done.notify_one();
                }
            });
        } catch(const std::system_error &) {
            StopWorkers();pool_failed=true;
        }
    }
};

Renderer::Renderer():impl(std::make_unique<Impl>()) {}
Renderer::~Renderer() {if(impl->initialized) Shutdown();}
void Renderer::Init() {
    auto &io=ImGui::GetIO();
    IM_ASSERT(!io.BackendRendererUserData);
    io.BackendRendererUserData=this;
    io.BackendRendererName="skui_cpu";
    io.BackendFlags|=ImGuiBackendFlags_RendererHasTextures|ImGuiBackendFlags_RendererHasVtxOffset;
    ImGui::GetPlatformIO().Renderer_TextureMaxWidth=4096;
    ImGui::GetPlatformIO().Renderer_TextureMaxHeight=4096;
    impl->initialized=true;
}
void Renderer::Shutdown() {
    if(!impl->initialized) return;
    for(auto *texture:ImGui::GetPlatformIO().Textures) {
        if(texture->TexID!=ImTextureID_Invalid && impl->textures.count(texture->TexID)) {
            texture->SetTexID(ImTextureID_Invalid);
            texture->SetStatus(ImTextureStatus_Destroyed);
        }
    }
    impl->StopWorkers();
    impl->stopping=false;
    impl->generation=0;
    impl->images.clear();impl->textures.clear();++impl->revision;
    auto &io=ImGui::GetIO();
    io.BackendRendererUserData=nullptr;io.BackendRendererName=nullptr;
    io.BackendFlags&=~(ImGuiBackendFlags_RendererHasTextures|ImGuiBackendFlags_RendererHasVtxOffset);
    impl->initialized=false;
}
ImTextureID Renderer::AddTexture(const unsigned char *rgba,int width,int height) {
    if(!rgba || width<=0 || height<=0 || width>4096 || height>4096) return ImTextureID_Invalid;
    ImTextureID id=impl->next_id++;
    auto &image=impl->images[id];image.width=width;image.height=height;
    image.pixels.resize(size_t(width)*height);
    std::memcpy(image.pixels.data(),rgba,image.pixels.size()*sizeof(ImU32));
    impl->textures[id]={nullptr,image.pixels.data(),width,height};
    ++impl->revision;
    return id;
}
void Renderer::RemoveTexture(ImTextureID id) {
    impl->textures.erase(id);impl->images.erase(id);++impl->revision;
}
void Renderer::UpdateTextures(ImDrawData *data) {
    if(!data || !data->Textures) return;
    for(auto *texture:*data->Textures) {
        if(texture->Status==ImTextureStatus_WantDestroy) {
            RemoveTexture(texture->TexID);
            texture->SetTexID(ImTextureID_Invalid);
            texture->SetStatus(ImTextureStatus_Destroyed);
        } else if(texture->Status==ImTextureStatus_WantCreate || texture->Status==ImTextureStatus_WantUpdates) {
            // Keep a CPU copy: atlas growth and Glass can replace Pixels later.
            // Reuse the id for updates; GetTexID resolves it after this upload.
            auto id=texture->TexID;
            if(id==ImTextureID_Invalid) id=impl->next_id++;
            auto &image=impl->images[id];image.width=texture->Width;image.height=texture->Height;
            image.pixels.resize(size_t(image.width)*image.height);
            if(texture->Format==ImTextureFormat_RGBA32)
                std::memcpy(image.pixels.data(),texture->Pixels,image.pixels.size()*4);
            else
                for(size_t i=0;i<image.pixels.size();++i) image.pixels[i]=IM_COL32(255,255,255,texture->Pixels[i]);
            impl->textures[id]={nullptr,image.pixels.data(),image.width,image.height};
            texture->SetTexID(id);texture->SetStatus(ImTextureStatus_OK);++impl->revision;
        }
    }
}
void Renderer::Render(ImDrawData *data,ImU32 *pixels,int width,int height,int stride,bool parallel) {
    if(!data || !pixels || width<=0 || height<=0 || stride<width ||
       data->FramebufferScale.x<=0 || data->FramebufferScale.y<=0) return;
    UpdateTextures(data);
    // Clear row padding too, so a recycled Android buffer never exposes stale
    // pixels. FramebufferScale is independent of the larger square surface.
    std::memset(pixels,0,size_t(stride)*height*sizeof(ImU32));
    PaintTarget target{pixels,width,height,stride,data->DisplayPos,
        ImGui::GetIO().Fonts->TexUvWhitePixel,&impl->textures,data->FramebufferScale};
    bool callbacks=false;
    for(auto *list:data->CmdLists) for(const auto &cmd:list->CmdBuffer) if(cmd.UserCallback) callbacks=true;
    // Callbacks may alter shared state, so preserve their exact serial order.
    if(parallel && !callbacks && height>=240) impl->StartWorkers();
    Stats stats;
    if(!parallel || callbacks || impl->workers.empty() || height<240) {
        paint_all_lists(target,data,impl->options,&stats);
        return;
    }
    int bands=int(impl->workers.size())+1;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->target=target;impl->draw_data=data;
        impl->remaining=int(impl->workers.size());++impl->generation;
    }
    impl->start.notify_all();
    tl_带y0=0;tl_带y1=height/bands;
    paint_all_lists(target,data,impl->options,&stats);
    tl_带y0=0;tl_带y1=0x7fffffff;
    std::unique_lock<std::mutex> lock(impl->mutex);
    impl->done.wait(lock,[&]{return impl->remaining==0;});
}
ImU64 Renderer::Fingerprint(const ImDrawData *data,int width,int height) const {
    if(!data) return 0;
    ImU64 hash=14695981039346656037ULL;
    auto bytes=[&](const void *p,size_t size) {
        auto *b=static_cast<const unsigned char *>(p);
        for(size_t i=0;i<size;++i) hash=(hash^b[i])*1099511628211ULL;
    };
    bytes(&impl->revision,sizeof(impl->revision));bytes(&width,sizeof(width));bytes(&height,sizeof(height));
    bytes(&data->DisplayPos,sizeof(data->DisplayPos));bytes(&data->DisplaySize,sizeof(data->DisplaySize));
    bytes(&data->FramebufferScale,sizeof(data->FramebufferScale));
    for(auto *list:data->CmdLists) {
        bytes(list->VtxBuffer.Data,list->VtxBuffer.size_in_bytes());
        bytes(list->IdxBuffer.Data,list->IdxBuffer.size_in_bytes());
        for(const auto &cmd:list->CmdBuffer) {
            if(cmd.UserCallback) return 0;
            auto id=cmd.GetTexID();bytes(&id,sizeof(id));
            bytes(&cmd.ClipRect,sizeof(cmd.ClipRect));bytes(&cmd.ElemCount,sizeof(cmd.ElemCount));
            bytes(&cmd.VtxOffset,sizeof(cmd.VtxOffset));bytes(&cmd.IdxOffset,sizeof(cmd.IdxOffset));
        }
    }
    return hash ? hash : 1;
}
} // namespace imgui_sw
