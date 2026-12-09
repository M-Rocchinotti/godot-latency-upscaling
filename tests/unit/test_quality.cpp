#include "dlss/jitter.h"
#include "test_framework.h"
#include "upscale/quality.h"

#include <cstring>

using namespace lu::upscale;

TEST(quality_auto_follows_nvidias_output_resolution_table) {
	Quality mode = Quality::DLAA;
	CHECK(!resolve_auto(Size{ 1280, 720 }, mode)); // below 1920x1080: DLSS off
	CHECK(mode == Quality::DLAA); // untouched
	CHECK(resolve_auto(Size{ 1920, 1080 }, mode));
	CHECK(mode == Quality::Quality);
	CHECK(resolve_auto(Size{ 2560, 1440 }, mode));
	CHECK(mode == Quality::Quality);
	CHECK(resolve_auto(Size{ 3440, 1440 }, mode));
	CHECK(mode == Quality::Performance);
	CHECK(resolve_auto(Size{ 3840, 2160 }, mode));
	CHECK(mode == Quality::Performance);
	CHECK(resolve_auto(Size{ 5120, 2880 }, mode));
	CHECK(mode == Quality::UltraPerformance);
}

TEST(quality_render_sizes_use_the_dlss_scaling_ratios) {
	const Size uhd{ 3840, 2160 };
	CHECK_EQ(render_size(uhd, Quality::DLAA).width, 3840u);
	CHECK_EQ(render_size(uhd, Quality::Quality).width, 2560u);
	CHECK_EQ(render_size(uhd, Quality::Quality).height, 1440u);
	CHECK_EQ(render_size(uhd, Quality::Balanced).width, 2227u); // 3840 / 1.724
	CHECK_EQ(render_size(uhd, Quality::Performance).width, 1920u);
	CHECK_EQ(render_size(uhd, Quality::UltraPerformance).width, 1280u);
	CHECK_EQ(render_size(uhd, Quality::UltraPerformance).height, 720u);
	CHECK_NEAR(render_scale(Quality::Quality), 2.0 / 3.0, 1e-6);
	CHECK_NEAR(render_scale(Quality::Balanced), 1.0 / 1.724, 1e-6);
	CHECK_EQ(render_size(Size{ 1, 1 }, Quality::UltraPerformance).width, 1u); // never 0
}

TEST(quality_godot_jitter_phases_match_dlss_guidance) {
	// DLSS guide 3.7.1: phases = 8 * ratio^2 (UP 72, P 32, Q 18, DLAA 8; Balanced 23.8 -> guide
	// rounds up to 24, Godot's uint32 truncation gives 23).
	using lu::dlss::jitter_phase_count;
	CHECK_EQ(jitter_phase_count(3840, 1280, true, false), 72u);
	CHECK_EQ(jitter_phase_count(3840, 1920, true, false), 32u);
	CHECK_EQ(jitter_phase_count(3840, 2560, true, false), 18u);
	CHECK_EQ(jitter_phase_count(3840, 3840, true, false), 8u);
	CHECK_EQ(jitter_phase_count(3840, 2227, true, false), 23u);
}

TEST(quality_and_preset_names) {
	CHECK(std::strcmp(quality_name(Quality::Auto), "Auto") == 0);
	CHECK(std::strcmp(quality_name(Quality::UltraPerformance), "Ultra Performance") == 0);
	CHECK(std::strcmp(preset_name(Preset::Default), "Default") == 0);
	CHECK(std::strcmp(preset_name(Preset::M), "M") == 0);
}

TEST(quality_decision_target_follows_the_window_once_the_sample_is_stale) {
	const Size none{};
	const Size hd{ 1920, 1080 };
	const Size small{ 1280, 720 };
	// Never sampled (before the first upscaled frame): the root viewport's size decides.
	CHECK_EQ(decision_target_size(hd, none, none).width, 1920u);
	// Sampled while the root viewport had this size: the render buffers' own target size counts (it
	// differs from the window size with a stretched viewport).
	const Size stretched = decision_target_size(small, hd, small);
	CHECK_EQ(stretched.width, 1920u);
	CHECK_EQ(stretched.height, 1080u);
	// The window shrank: the old sample is stale, Auto must see the new size (and switch DLSS off).
	Size seen = decision_target_size(small, hd, hd);
	CHECK_EQ(seen.width, 1280u);
	CHECK_EQ(seen.height, 720u);
	Quality mode = Quality::Auto;
	CHECK(!resolve_auto(seen, mode));
	// ... and when it grows again, while nothing was upscaled in between (the bug: the stale 1280x720
	// or, without a sample, nothing ever told Auto about the new size).
	seen = decision_target_size(hd, small, small);
	CHECK_EQ(seen.width, 1920u);
	CHECK(resolve_auto(seen, mode));
	CHECK(mode == Quality::Quality);
	seen = decision_target_size(hd, none, small); // the sample was zeroed when the viewport was given back
	CHECK_EQ(seen.width, 1920u);
	// A change of one axis only is a change.
	CHECK_EQ(decision_target_size(Size{ 1920, 1200 }, hd, hd).height, 1200u);
	// Half a sample is no sample.
	CHECK_EQ(decision_target_size(small, Size{ 1920, 0 }, small).width, 1280u);
}

TEST(quality_render_size_for_resolves_auto) {
	// Concrete modes: the ratio table.
	CHECK_EQ(render_size_for(Size{ 1920, 1080 }, Quality::Performance).width, 960u);
	CHECK_EQ(render_size_for(Size{ 1920, 1080 }, Quality::Performance).height, 540u);
	CHECK_EQ(render_size_for(Size{ 2560, 1440 }, Quality::Quality).width, 1707u);
	CHECK_EQ(render_size_for(Size{ 3840, 2160 }, Quality::UltraPerformance).height, 720u);
	CHECK_EQ(render_size_for(Size{ 1920, 1080 }, Quality::DLAA).width, 1920u);
	// Auto: the mode NVIDIA's table picks for the output size ...
	CHECK_EQ(render_size_for(Size{ 1920, 1080 }, Quality::Auto).width, 1280u); // Quality
	CHECK_EQ(render_size_for(Size{ 3840, 2160 }, Quality::Auto).width, 1920u); // Performance
	CHECK_EQ(render_size_for(Size{ 7680, 4320 }, Quality::Auto).width, 2560u); // Ultra Performance
	// ... and below 1920x1080, where Auto means "DLSS off", the output size itself.
	CHECK_EQ(render_size_for(Size{ 1280, 720 }, Quality::Auto).width, 1280u);
	CHECK_EQ(render_size_for(Size{ 1280, 720 }, Quality::Auto).height, 720u);
}

namespace {

// update()'s decision for Auto, iterated as the Upscaler does it: decide with the kept sample, take
// over, sample the render buffers' real target size on the first upscaled frame, give back when Auto
// says off. Returns the number of takeovers in `iterations`.
int auto_takeovers(Size window, Size real_target, bool keep_sample_on_give_back, int iterations) {
	Size sampled{}, root_at_sample{};
	bool applied = false;
	int takeovers = 0;
	for (int i = 0; i < iterations; ++i) {
		if (applied) { // a frame was upscaled since the last decision
			sampled = real_target;
			root_at_sample = window;
		}
		Quality mode = Quality::Auto;
		const bool on = resolve_auto(decision_target_size(window, sampled, root_at_sample), mode);
		if (on && !applied) {
			applied = true;
			++takeovers;
		} else if (!on && applied) {
			applied = false;
			if (!keep_sample_on_give_back) {
				sampled = Size{};
				root_at_sample = Size{};
			}
		}
	}
	return takeovers;
}

} // namespace

TEST(quality_auto_with_a_stretched_viewport_does_not_loop) {
	// Stretch mode "viewport" with Godot's default base size in a 1080p (or larger) window: the
	// window says "upscale", the render target says "off".
	const Size window{ 1920, 1080 };
	const Size base{ 1152, 648 };
	CHECK(keep_target_sample(GiveBack::AutoOff));
	// One takeover finds out; then the kept sample holds Auto off for as long as the window stays.
	CHECK_EQ(auto_takeovers(window, base, keep_target_sample(GiveBack::AutoOff), 300), 1);
	CHECK_EQ(auto_takeovers(Size{ 3840, 2160 }, base, true, 300), 1);
	// What dropping the sample on that give-back did: take over, sample, give back, for ever.
	CHECK(auto_takeovers(window, base, false, 300) >= 100);
	// Root at 1080p or more, sample below, root unchanged after the give-back: stays off.
	Quality mode = Quality::Auto;
	CHECK(!resolve_auto(decision_target_size(window, base, window), mode));
	// The window changes: the sample no longer counts, the new size gets its chance (once).
	CHECK(resolve_auto(decision_target_size(Size{ 2560, 1440 }, base, window), mode));
	// A real 1080p target keeps running: one takeover, no give-back.
	CHECK_EQ(auto_takeovers(window, window, true, 300), 1);
	// An explicit disable, a failure and the shutdown end what the sample described.
	CHECK(!keep_target_sample(GiveBack::Disabled));
	CHECK(!keep_target_sample(GiveBack::Failed));
	CHECK(!keep_target_sample(GiveBack::Shutdown));
}
