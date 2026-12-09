// Aggregates VK_NV_low_latency2 frame reports (vkGetLatencyTimingsNV) into averages.
//
// Pure C++, unit-tested.
#pragma once

#include <cstdint>
#include <vector>

namespace lu::reflex {

// One VkLatencyTimingsFrameReportNV. All times are driver timestamps in microseconds.
struct FrameReport {
	uint64_t present_id = 0;
	uint64_t input_sample_us = 0;
	uint64_t sim_start_us = 0;
	uint64_t sim_end_us = 0;
	uint64_t render_submit_start_us = 0;
	uint64_t render_submit_end_us = 0;
	uint64_t present_start_us = 0;
	uint64_t present_end_us = 0;
	uint64_t driver_start_us = 0;
	uint64_t driver_end_us = 0;
	uint64_t os_render_queue_start_us = 0;
	uint64_t os_render_queue_end_us = 0;
	uint64_t gpu_render_start_us = 0;
	uint64_t gpu_render_end_us = 0;
};

// Averages over the complete reports. A report counts only when its simulation start and GPU
// render end are both present and ordered; frames still in flight report zeros.
struct LatencyStats {
	int frames = 0; // complete reports used
	uint64_t latest_present_id = 0;
	// Headline number: simulation start to GPU render end. This is the part of the PC latency
	// that Reflex reduces (it excludes the OS input path before and the display after).
	double sim_start_to_gpu_end_ms = 0.0;
	double input_sample_to_gpu_end_ms = 0.0; // only frames with an INPUT_SAMPLE timestamp
	double render_submit_start_to_gpu_end_ms = 0.0;
	double simulation_ms = 0.0; // SIMULATION_START..END
	double render_submit_ms = 0.0; // RENDERSUBMIT_START..END
	double present_ms = 0.0; // PRESENT_START..END
	double driver_ms = 0.0;
	double os_render_queue_ms = 0.0;
	double gpu_render_ms = 0.0; // GPU busy time of the frame
	// Mean over the pairs of complete reports whose present IDs are consecutive (N, N + 1): an
	// incomplete or missing report in between leaves a gap instead of counting a double interval.
	// 0 when no such pair exists.
	double frame_interval_ms = 0.0; // between consecutive simulation starts
	double gpu_frame_interval_ms = 0.0; // between consecutive GPU render ends
	int frame_interval_pairs = 0; // consecutive-ID pairs frame_interval_ms is averaged over
	// Distribution of the headline number (simulation start to GPU render end) over the same
	// `frames` reports as its mean above, in milliseconds. Median: the middle value (the mean of the
	// two middle values for an even count). p95: nearest rank, the smallest value that at least 95 %
	// of the frames do not exceed (equal to the maximum below 20 frames).
	double sim_start_to_gpu_end_median_ms = 0.0;
	double sim_start_to_gpu_end_p95_ms = 0.0;
	double sim_start_to_gpu_end_max_ms = 0.0;
	// Mean of PRESENT_END to GPU render start, in milliseconds: the interval between the present call
	// returning and the GPU starting that frame (docs/ISSUES.md #1), over the frames that have both
	// timestamps in that order.
	double present_end_to_gpu_start_ms = 0.0;
};

LatencyStats compute_latency_stats(const std::vector<FrameReport> &reports);

} // namespace lu::reflex
