// The frame-rate limit when the Reflex sleep did not happen.
//
// reflex_fps_limit is normally enforced by the driver inside the Reflex sleep (minimumIntervalUs).
// When that sleep is skipped (a minimised window presents nothing, the sleep is suspended or
// disabled, the swapchain has no latency mode) nothing paces the main loop, although the addon
// asks users to set reflex_fps_limit instead of Engine.max_fps. The singleton then waits itself,
// until the previous frame's start plus the interval.
//
// Pure C++ (header only), unit-tested.
#pragma once

#include <cstdint>

namespace lu::reflex {

struct FallbackLimit {
	uint64_t wait_us = 0; // how long the main thread should wait now (0: not at all)
	uint64_t frame_start_us = 0; // the start of the frame that begins after that wait
};

// `reflex_slept`: the Reflex sleep really ran this frame (it paces the frame itself, so nothing is
// ever added to it). `interval_us`: the limit as a frame interval, 0 = no limit. `last_frame_start_us`
// and `now_us` come from one steady clock; 0 for the first frame.
inline FallbackLimit fallback_frame_limit(bool reflex_slept, uint32_t interval_us, uint64_t last_frame_start_us, uint64_t now_us) {
	FallbackLimit out;
	out.frame_start_us = now_us;
	if (reflex_slept || interval_us == 0 || last_frame_start_us == 0) {
		return out;
	}
	// The previous frame's start is its scheduled one (see below), which lies a little in the future
	// when the previous wait returned early (Windows' Sleep does, by up to a timer tick). More than one
	// interval in the future is no schedule but an unusable clock: then nothing is waited.
	if (last_frame_start_us > now_us + interval_us) {
		return out;
	}
	const uint64_t due = last_frame_start_us + interval_us;
	if (now_us >= due) {
		return out; // the frame already took longer than the interval
	}
	out.wait_us = due - now_us; // less than two intervals
	out.frame_start_us = due; // the schedule, not "now after the wait": early and late wake-ups must not accumulate
	return out;
}

} // namespace lu::reflex
