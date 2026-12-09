#include "reflex/latency_stats.h"
#include "test_framework.h"

using namespace lu::reflex;

namespace {

// A frame starting at `offset` (us, after an arbitrary epoch): 1 ms simulation, 2 ms render submission, 0.5 ms present,
// GPU 4 ms starting 1 ms after submission ended; input sampled 0.2 ms after the start.
FrameReport frame(uint64_t id, uint64_t offset) {
	const uint64_t t = 5000000 + offset; // driver timestamps are never 0
	FrameReport r;
	r.present_id = id;
	r.sim_start_us = t;
	r.input_sample_us = t + 200;
	r.sim_end_us = t + 1000;
	r.render_submit_start_us = t + 1000;
	r.render_submit_end_us = t + 3000;
	r.present_start_us = t + 3000;
	r.present_end_us = t + 3500;
	r.driver_start_us = t + 1100;
	r.driver_end_us = t + 3400;
	r.os_render_queue_start_us = t + 3100;
	r.os_render_queue_end_us = t + 8000;
	r.gpu_render_start_us = t + 4000;
	r.gpu_render_end_us = t + 8000;
	return r;
}

} // namespace

TEST(latency_stats_average_complete_frames) {
	// Deliberately out of order: the driver returns its ring buffer as is.
	const std::vector<FrameReport> reports = { frame(3, 20000), frame(1, 0), frame(2, 10000) };
	const LatencyStats s = compute_latency_stats(reports);
	CHECK_EQ(s.frames, 3);
	CHECK_EQ(s.latest_present_id, 3ull);
	CHECK_NEAR(s.sim_start_to_gpu_end_ms, 8.0, 1e-9);
	CHECK_NEAR(s.input_sample_to_gpu_end_ms, 7.8, 1e-9);
	CHECK_NEAR(s.render_submit_start_to_gpu_end_ms, 7.0, 1e-9);
	CHECK_NEAR(s.simulation_ms, 1.0, 1e-9);
	CHECK_NEAR(s.render_submit_ms, 2.0, 1e-9);
	CHECK_NEAR(s.present_ms, 0.5, 1e-9);
	CHECK_NEAR(s.driver_ms, 2.3, 1e-9);
	CHECK_NEAR(s.os_render_queue_ms, 4.9, 1e-9);
	CHECK_NEAR(s.gpu_render_ms, 4.0, 1e-9);
	CHECK_NEAR(s.frame_interval_ms, 10.0, 1e-9);
	CHECK_NEAR(s.gpu_frame_interval_ms, 10.0, 1e-9);
}

TEST(latency_stats_skip_frames_still_in_flight) {
	FrameReport pending = frame(4, 30000);
	pending.gpu_render_end_us = 0; // GPU not done yet
	FrameReport empty; // unused slot of the driver's ring buffer
	const LatencyStats s = compute_latency_stats({ frame(1, 0), pending, empty });
	CHECK_EQ(s.frames, 1);
	CHECK_EQ(s.latest_present_id, 1ull);
	CHECK_NEAR(s.frame_interval_ms, 0.0, 1e-12); // needs two frames
}

TEST(latency_stats_ignore_missing_optional_timestamps) {
	FrameReport no_input = frame(1, 0);
	no_input.input_sample_us = 0;
	const LatencyStats s = compute_latency_stats({ no_input, frame(2, 10000) });
	CHECK_EQ(s.frames, 2);
	CHECK_NEAR(s.input_sample_to_gpu_end_ms, 7.8, 1e-9); // averaged over the one frame that has it
}

TEST(latency_stats_reject_reversed_timestamps) {
	FrameReport reversed = frame(1, 10000);
	reversed.gpu_render_end_us = reversed.sim_start_us - 1; // before the simulation start: corrupt
	const LatencyStats s = compute_latency_stats({ reversed });
	CHECK_EQ(s.frames, 0);
	CHECK_NEAR(s.sim_start_to_gpu_end_ms, 0.0, 1e-12);
}

TEST(latency_stats_empty_input) {
	const LatencyStats s = compute_latency_stats({});
	CHECK_EQ(s.frames, 0);
	CHECK_EQ(s.latest_present_id, 0ull);
}

TEST(latency_stats_intervals_use_only_consecutive_present_ids) {
	// Frame 3 is still in flight: 2 -> 4 spans two frames and must not count as one 20 ms interval.
	FrameReport pending = frame(3, 20000);
	pending.gpu_render_end_us = 0;
	LatencyStats s = compute_latency_stats({ frame(1, 0), frame(2, 10000), pending, frame(4, 30000), frame(5, 40000) });
	CHECK_EQ(s.frames, 4);
	CHECK_EQ(s.frame_interval_pairs, 2); // (1,2) and (4,5)
	CHECK_NEAR(s.frame_interval_ms, 10.0, 1e-9);
	CHECK_NEAR(s.gpu_frame_interval_ms, 10.0, 1e-9);
	// A report missing altogether is the same gap.
	s = compute_latency_stats({ frame(1, 0), frame(3, 20000) });
	CHECK_EQ(s.frames, 2);
	CHECK_EQ(s.frame_interval_pairs, 0);
	CHECK_NEAR(s.frame_interval_ms, 0.0, 1e-12);
	CHECK_NEAR(s.gpu_frame_interval_ms, 0.0, 1e-12);
}

namespace {

// frame() with its GPU end moved so that simulation start -> GPU end is `total_us`.
FrameReport frame_with_total(uint64_t id, uint64_t total_us) {
	FrameReport r = frame(id, id * 100000);
	r.gpu_render_end_us = r.sim_start_us + total_us;
	return r;
}

} // namespace

TEST(latency_stats_median_p95_and_max_of_the_headline_latency) {
	// 20 frames, 1 ms .. 20 ms, shuffled by ID so the order of the reports does not matter.
	std::vector<FrameReport> reports;
	for (uint64_t i = 0; i < 20; ++i) {
		reports.push_back(frame_with_total(i + 1, ((i * 7) % 20 + 1) * 1000));
	}
	LatencyStats s = compute_latency_stats(reports);
	CHECK_EQ(s.frames, 20);
	CHECK_NEAR(s.sim_start_to_gpu_end_ms, 10.5, 1e-9);
	CHECK_NEAR(s.sim_start_to_gpu_end_median_ms, 10.5, 1e-9); // even count: mean of 10 and 11
	CHECK_NEAR(s.sim_start_to_gpu_end_p95_ms, 19.0, 1e-9); // nearest rank: the 19th of 20
	CHECK_NEAR(s.sim_start_to_gpu_end_max_ms, 20.0, 1e-9);
	// Odd count: the middle value; below 20 frames the p95 is the maximum.
	s = compute_latency_stats({ frame_with_total(1, 9000), frame_with_total(2, 2000), frame_with_total(3, 4000) });
	CHECK_NEAR(s.sim_start_to_gpu_end_median_ms, 4.0, 1e-9);
	CHECK_NEAR(s.sim_start_to_gpu_end_p95_ms, 9.0, 1e-9);
	CHECK_NEAR(s.sim_start_to_gpu_end_max_ms, 9.0, 1e-9);
	// One frame: all three are that frame; none: zero.
	s = compute_latency_stats({ frame_with_total(1, 6000) });
	CHECK_NEAR(s.sim_start_to_gpu_end_median_ms, 6.0, 1e-9);
	CHECK_NEAR(s.sim_start_to_gpu_end_p95_ms, 6.0, 1e-9);
	CHECK_NEAR(s.sim_start_to_gpu_end_max_ms, 6.0, 1e-9);
	s = compute_latency_stats({});
	CHECK_NEAR(s.sim_start_to_gpu_end_median_ms, 0.0, 1e-12);
	CHECK_NEAR(s.sim_start_to_gpu_end_p95_ms, 0.0, 1e-12);
	CHECK_NEAR(s.sim_start_to_gpu_end_max_ms, 0.0, 1e-12);
}

TEST(latency_stats_present_end_to_gpu_start) {
	// frame(): present ends at +3.5 ms, the GPU starts at +4 ms.
	FrameReport late = frame(2, 10000);
	late.gpu_render_start_us += 2000; // 2.5 ms for this one
	FrameReport no_gpu_start = frame(3, 20000);
	no_gpu_start.gpu_render_start_us = 0; // timestamp missing: not part of the mean
	FrameReport reversed = frame(4, 30000);
	reversed.gpu_render_start_us = reversed.present_end_us - 100; // GPU started before the present returned
	const LatencyStats s = compute_latency_stats({ frame(1, 0), late, no_gpu_start, reversed });
	CHECK_EQ(s.frames, 4);
	CHECK_NEAR(s.present_end_to_gpu_start_ms, 1.5, 1e-9); // (0.5 + 2.5) / 2
	CHECK_NEAR(compute_latency_stats({}).present_end_to_gpu_start_ms, 0.0, 1e-12);
}
