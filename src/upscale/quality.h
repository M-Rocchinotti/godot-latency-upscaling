// Upscaling quality modes and presets (Phase 2), as NVIDIA defines them for DLSS.
//
// Scaling ratios (output / render, per axis): DLSS Programming Guide, section 3.7.1
// ("Ultra Performance 3.0, Performance 2.0, Balanced 1.724, Quality 1.5, DLAA 1.0"). Once NGX is
// loaded, its optimal-settings query replaces these defaults.
// "Auto": RTX UI Developer Guidelines, DLSS Super Resolution table: output below 1920x1080 ->
// DLSS off; up to 2560x1440 -> Quality; up to 3840x2160 -> Performance; above -> Ultra Performance.
// Presets: DLSS Programming Guide 3.12 (Default, J, K, L, M; E/F deprecated, G/H/I reserved).
// Sharpening is deprecated in DLSS (guide 3.11), so there is no sharpness setting.
//
// Pure C++, unit-tested.
#pragma once

#include <cstdint>

namespace lu::upscale {

enum class Quality : int { Auto = 0, DLAA = 1, Quality = 2, Balanced = 3, Performance = 4, UltraPerformance = 5 };
inline constexpr int QUALITY_COUNT = 6;

enum class Preset : int { Default = 0, J = 1, K = 2, L = 3, M = 4 };
inline constexpr int PRESET_COUNT = 5;

struct Size {
	uint32_t width = 0;
	uint32_t height = 0;
};

// The concrete mode "Auto" stands for at this output size. Returns false when NVIDIA recommends
// DLSS off (output below 1920x1080); `mode` is then left unchanged.
bool resolve_auto(Size output, Quality &mode);

// Output / render ratio per axis of a concrete mode (Auto must be resolved first; it maps to 1.0).
double scaling_ratio(Quality mode);

// The render scale Godot's Viewport.scaling_3d_scale takes for a concrete mode (1 / ratio).
float render_scale(Quality mode);

// Render size for an output size and a concrete mode (rounded, at least 1x1). Godot derives its
// own internal size from render_scale(); this is the value NGX's defaults correspond to.
Size render_size(Size output, Quality mode);

// Render size for an output size and any mode, Auto included: Auto is resolved for that output
// size first, and where it means "DLSS off" (below 1920x1080) the output size itself is returned.
// This is NVIDIA's ratio table; the DLSS runtime may pick a size that differs by a pixel or two.
Size render_size_for(Size output, Quality mode);

// The output size the upscaler decides with (which mode "Auto" stands for, the render scale). The
// render buffers' own target size is the truth, but it is only sampled while a frame is upscaled, so
// it is stale as soon as the window changes: `sampled_target` (0x0: never sampled) counts only
// while the root viewport still has the size it had when the sample was taken (`root_at_sample`);
// otherwise the root viewport's current size decides.
Size decision_target_size(Size root, Size sampled_target, Size root_at_sample);

// Why the upscaler gives the root viewport back, and whether the sampled target size survives it.
// It must survive Auto switching off: with a stretched viewport (stretch mode "viewport", base size
// below 1920x1080) in a window of 1080p or more, the window's size says "upscale" and the render
// buffers' real target size says "off". If the give-back forgot the sample, the next decision would
// use the window's size again, take over again, sample again, give back again: a loop every few
// frames. Kept, the sample holds Auto off until the root viewport's size changes
// (decision_target_size). An explicit disable, a failure and the shutdown end what the sample
// described, so it is dropped there.
enum class GiveBack { AutoOff, Disabled, Failed, Shutdown };
bool keep_target_sample(GiveBack reason);

const char *quality_name(Quality mode); // "Auto", "DLAA", "Quality", ...
const char *preset_name(Preset preset); // "Default", "J", ...

} // namespace lu::upscale
