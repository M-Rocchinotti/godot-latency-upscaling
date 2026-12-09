// SlReflexDevice against a fake Streamline Reflex/PCL API (the way test_reflex_ll2.cpp drives a
// fake LL2 driver): mode mapping, one sleep per frame, the six latency markers in order, the
// per-frame Streamline frame token threaded through a frame's sleep and markers, and the latency
// statistics mapped from slReflexGetState. No NVIDIA runtime is involved.
#include "reflex/reflex_ll2.h" // ReflexFeature, streamline_present_hooks
#include "reflex/sl_reflex_device.h"
#include "test_framework.h"

#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

using namespace lu;
using namespace lu::reflex;

namespace {

// A concrete sl::FrameToken whose frame index the fake encodes as its value, so a test can see which
// token each Streamline call used.
struct FakeFrameToken : sl::FrameToken {
	uint32_t value = 0;
	operator uint32_t() const override { return value; }
};

std::map<uint32_t, FakeFrameToken> g_tokens; // one stable token per frame index
std::vector<std::pair<sl::PCLMarker, uint32_t>> g_markers; // (marker, token value), in call order
std::vector<uint32_t> g_sleeps; // token value per slReflexSleep call
struct OptionsCall {
	sl::ReflexMode mode;
	uint32_t frame_limit_us;
};
std::vector<OptionsCall> g_options;
sl::ReflexState g_state_to_return;
sl::Result g_get_state_result = sl::Result::eOk;

void reset_fake() {
	g_tokens.clear();
	g_markers.clear();
	g_sleeps.clear();
	g_options.clear();
	g_state_to_return = sl::ReflexState{};
	g_get_state_result = sl::Result::eOk;
}

sl::Result fake_get_new_frame_token(sl::FrameToken *&token, const uint32_t *index) {
	const uint32_t i = index != nullptr ? *index : 0;
	FakeFrameToken &t = g_tokens[i];
	t.value = i;
	token = &t;
	return sl::Result::eOk;
}
sl::Result fake_set_options(const sl::ReflexOptions &options) {
	g_options.push_back({ options.mode, options.frameLimitUs });
	return sl::Result::eOk;
}
sl::Result fake_sleep(const sl::FrameToken &frame) {
	g_sleeps.push_back(static_cast<uint32_t>(frame));
	return sl::Result::eOk;
}
sl::Result fake_get_state(sl::ReflexState &state) {
	state = g_state_to_return;
	return g_get_state_result;
}
sl::Result fake_set_marker(sl::PCLMarker marker, const sl::FrameToken &frame) {
	g_markers.push_back({ marker, static_cast<uint32_t>(frame) });
	return sl::Result::eOk;
}

SlReflexApi fake_api(FrameTokenSource &source) {
	SlReflexApi api;
	api.token_source = &source; // the one shared per-frame token
	api.set_options = &fake_set_options;
	api.sleep = &fake_sleep;
	api.get_state = &fake_get_state;
	api.set_marker = &fake_set_marker;
	return api;
}

} // namespace

TEST(fg_frame_token_source_mints_one_token_per_frame) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	// current() mints the first lazily; repeated current() returns the same token (shared within a
	// frame by the markers, the SR evaluate and the FG present).
	sl::FrameToken *first = source.current();
	CHECK(first != nullptr && static_cast<uint32_t>(*first) == 0u);
	CHECK(source.current() == first);
	// advance() moves to the next frame's token.
	sl::FrameToken *second = source.advance();
	CHECK(second != nullptr && static_cast<uint32_t>(*second) == 1u && second != first);
	CHECK(source.current() == second);
}

TEST(sl_reflex_mode_maps_to_streamline_and_carries_the_fps_cap) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::On, 0 }); // ctor applies the options once
	CHECK_EQ(g_options.size(), size_t(1));
	CHECK(g_options[0].mode == sl::ReflexMode::eLowLatency);
	CHECK_EQ(g_options[0].frame_limit_us, 0u);
	device.set_sleep_mode(SleepMode{ ReflexMode::OnBoost, 16667 });
	CHECK_EQ(g_options.size(), size_t(2));
	CHECK(g_options[1].mode == sl::ReflexMode::eLowLatencyWithBoost);
	CHECK_EQ(g_options[1].frame_limit_us, 16667u); // Reflex's own FPS cap
	CHECK(!device.state().mode_raised_for_frame_generation);
	// While Frame Generation is requested Off is not passed on: DLSS-G requires Reflex, so low latency
	// is applied. The requested mode stays readable.
	device.set_frame_generation_requested(true);
	CHECK_EQ(g_options.size(), size_t(2)); // On + Boost is applied as it is either way: nothing sent
	device.set_sleep_mode(SleepMode{ ReflexMode::Off, 8333 });
	CHECK_EQ(g_options.size(), size_t(3));
	CHECK(g_options.back().mode == sl::ReflexMode::eLowLatency);
	CHECK_EQ(g_options.back().frame_limit_us, 8333u);
	DeviceState st = device.state();
	CHECK(st.requested_mode == ReflexMode::Off);
	CHECK(st.mode_raised_for_frame_generation);
	CHECK(st.latency_mode_enabled); // the device still drives Reflex, as the LL2 backend reports in mode Off
	CHECK(st.sleep_mode_error.empty());
	// The player switches Frame Generation off: Off is Off again, and reaches Streamline as eOff.
	device.set_frame_generation_requested(false);
	CHECK_EQ(g_options.size(), size_t(4));
	CHECK(g_options.back().mode == sl::ReflexMode::eOff);
	CHECK_EQ(g_options.back().frame_limit_us, 8333u); // the frame-rate limit stays
	st = device.state();
	CHECK(st.requested_mode == ReflexMode::Off);
	CHECK(!st.mode_raised_for_frame_generation);
	CHECK(st.latency_mode_enabled); // markers and the sleep continue in every mode
	device.set_frame_generation_requested(false); // unchanged: nothing sent
	CHECK_EQ(g_options.size(), size_t(4));
	// ... and on again: raised again.
	device.set_frame_generation_requested(true);
	CHECK_EQ(g_options.size(), size_t(5));
	CHECK(g_options.back().mode == sl::ReflexMode::eLowLatency);
	CHECK(device.state().mode_raised_for_frame_generation);
	// Back to an explicit mode: applied as asked.
	device.set_sleep_mode(SleepMode{ ReflexMode::OnBoost, 0 });
	CHECK(g_options.back().mode == sl::ReflexMode::eLowLatencyWithBoost);
	st = device.state();
	CHECK(st.requested_mode == ReflexMode::OnBoost);
	CHECK(!st.mode_raised_for_frame_generation);
	CHECK(st.latency_mode_enabled);
	CHECK(frame_generation_reflex_mode(ReflexMode::Off, true) == ReflexMode::On);
	CHECK(frame_generation_reflex_mode(ReflexMode::On, true) == ReflexMode::On);
	CHECK(frame_generation_reflex_mode(ReflexMode::OnBoost, true) == ReflexMode::OnBoost);
	CHECK(frame_generation_reflex_mode(ReflexMode::Off, false) == ReflexMode::Off);
	CHECK(frame_generation_reflex_mode(ReflexMode::On, false) == ReflexMode::On);
	CHECK(frame_generation_reflex_mode(ReflexMode::OnBoost, false) == ReflexMode::OnBoost);
	// The free helpers directly.
	CHECK(to_sl_reflex_mode(ReflexMode::Off) == sl::ReflexMode::eOff);
	CHECK(to_sl_reflex_mode(ReflexMode::On) == sl::ReflexMode::eLowLatency);
	CHECK(to_sl_reflex_mode(ReflexMode::OnBoost) == sl::ReflexMode::eLowLatencyWithBoost);
}

TEST(sl_reflex_sleeps_once_per_frame_and_advances_the_shared_token) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	// The sleep mints this frame's token (index 0) and is exactly one slReflexSleep call.
	CHECK(device.sleep());
	CHECK_EQ(g_sleeps.size(), size_t(1));
	CHECK_EQ(g_sleeps[0], 0u);
	CHECK_EQ(static_cast<uint32_t>(*source.current()), 0u); // the SR evaluate / FG would use this same token
	// The next sleep advances to the next frame's token (index 1).
	CHECK(device.sleep());
	CHECK_EQ(g_sleeps.size(), size_t(2)); // exactly one sleep per call
	CHECK_EQ(g_sleeps[1], 1u);
	CHECK_EQ(static_cast<uint32_t>(*source.current()), 1u);
	CHECK_EQ(device.state().counters.sleeps, uint64_t(2));
}

TEST(sl_reflex_emits_the_six_markers_in_order_and_drops_input_sample) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	FrameSequencer &seq = device.sequencer();
	// One full frame through the shared sequencer.
	const uint64_t id = seq.begin_simulation(); // SIMULATION_START, INPUT_SAMPLE
	const uint64_t drew = seq.end_simulation(); // SIMULATION_END
	seq.render_begin(drew); // RENDERSUBMIT_START
	const uint64_t pid = seq.present_begin(); // [RENDERSUBMIT_END] PRESENT_START
	seq.present_end(pid); // PRESENT_END
	CHECK_EQ(id, uint64_t(1));
	// INPUT_SAMPLE has no PCL equivalent and is dropped, so six markers reach Streamline, in order.
	const sl::PCLMarker expected[] = { sl::PCLMarker::eSimulationStart, sl::PCLMarker::eSimulationEnd,
		sl::PCLMarker::eRenderSubmitStart, sl::PCLMarker::eRenderSubmitEnd, sl::PCLMarker::ePresentStart,
		sl::PCLMarker::ePresentEnd };
	CHECK_EQ(g_markers.size(), size_t(6));
	// Every marker carries the one frame token current() returns — the same one the SR evaluate and
	// the FG present use. (No sleep ran, so current() minted the first token, index 0.)
	const uint32_t frame_token = static_cast<uint32_t>(*source.current());
	CHECK_EQ(frame_token, 0u);
	if (g_markers.size() == 6) {
		for (size_t i = 0; i < 6; ++i) {
			CHECK(g_markers[i].first == expected[i]);
			CHECK_EQ(g_markers[i].second, frame_token);
		}
	}
	const DeviceState st = device.state();
	CHECK_EQ(st.counters.markers[static_cast<size_t>(Marker::SimulationStart)], uint64_t(1));
	CHECK_EQ(st.counters.markers[static_cast<size_t>(Marker::PresentEnd)], uint64_t(1));
	CHECK_EQ(st.counters.markers[static_cast<size_t>(Marker::InputSample)], uint64_t(0)); // dropped, not counted
}

TEST(sl_reflex_one_token_per_frame_shared_by_markers_sleep_and_the_rest) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	FrameSequencer &seq = device.sequencer();
	// Two frames: each sleep advances the shared token (frame start); the frame's markers and what the
	// SR evaluate / FG would use (source.current()) all carry that one token.
	for (uint32_t frame = 0; frame <= 1; ++frame) {
		device.sleep(); // advance -> this frame's token (index == frame)
		seq.begin_simulation(); // SIMULATION_START, INPUT_SAMPLE
		seq.end_simulation(); // SIMULATION_END
		CHECK_EQ(g_sleeps.back(), frame); // the sleep used this frame's token
		CHECK_EQ(static_cast<uint32_t>(*source.current()), frame); // the SR evaluate / FG see the same
	}
	CHECK_EQ(g_sleeps.size(), size_t(2));
	// Markers: SIMULATION_START + SIMULATION_END per frame, token 0 for frame 0, token 1 for frame 1.
	CHECK_EQ(g_markers.size(), size_t(4));
	if (g_markers.size() == 4) {
		CHECK_EQ(g_markers[0].second, 0u);
		CHECK_EQ(g_markers[1].second, 0u);
		CHECK_EQ(g_markers[2].second, 1u);
		CHECK_EQ(g_markers[3].second, 1u);
	}
}

TEST(sl_reflex_maps_statistics_from_streamline) {
	reset_fake();
	sl::ReflexReport &r = g_state_to_return.frameReport[0];
	r.frameID = 7;
	r.inputSampleTime = 900;
	r.simStartTime = 1000;
	r.simEndTime = 1100;
	r.renderSubmitStartTime = 1200;
	r.renderSubmitEndTime = 1300;
	r.presentStartTime = 1400;
	r.presentEndTime = 1500;
	r.driverStartTime = 1600;
	r.driverEndTime = 1700;
	r.osRenderQueueStartTime = 1800;
	r.osRenderQueueEndTime = 1900;
	r.gpuRenderStartTime = 2000;
	r.gpuRenderEndTime = 5000;
	// frameReport[1] stays empty (frameID 0) and must be skipped.
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	const std::vector<FrameReport> reports = device.latency_reports();
	CHECK_EQ(reports.size(), size_t(1));
	if (!reports.empty()) {
		const FrameReport &f = reports[0];
		CHECK_EQ(f.present_id, uint64_t(7));
		CHECK_EQ(f.input_sample_us, uint64_t(900));
		CHECK_EQ(f.sim_start_us, uint64_t(1000));
		CHECK_EQ(f.sim_end_us, uint64_t(1100));
		CHECK_EQ(f.render_submit_start_us, uint64_t(1200));
		CHECK_EQ(f.present_end_us, uint64_t(1500));
		CHECK_EQ(f.gpu_render_end_us, uint64_t(5000));
	}
	// The existing aggregator works unchanged on the mapped reports.
	const LatencyStats stats = compute_latency_stats(reports);
	CHECK_EQ(stats.frames, 1);
	CHECK_EQ(stats.latest_present_id, uint64_t(7));
	CHECK_NEAR(stats.sim_start_to_gpu_end_ms, 4.0, 1e-9); // (5000 - 1000) us

	// A failed query yields no reports.
	reset_fake();
	g_get_state_result = sl::Result::eErrorFeatureMissing;
	FrameTokenSource source2(&fake_get_new_frame_token);
	SlReflexDevice device2(fake_api(source2), SleepMode{ ReflexMode::On, 0 });
	CHECK(device2.latency_reports().empty());
}

TEST(sl_reflex_constructed_in_mode_off_applies_low_latency_only_with_frame_generation_requested) {
	reset_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	SlReflexDevice device(fake_api(source), SleepMode{ ReflexMode::Off, 0 }, true);
	CHECK_EQ(g_options.size(), size_t(1));
	CHECK(!g_options.empty() && g_options[0].mode == sl::ReflexMode::eLowLatency);
	const DeviceState st = device.state();
	CHECK(st.requested_mode == ReflexMode::Off);
	CHECK(st.mode_raised_for_frame_generation);
	CHECK(st.latency_mode_enabled);
	// Frame Generation permitted at startup but not requested (the player has it off): Off is Off.
	SlReflexDevice not_requested(fake_api(source), SleepMode{ ReflexMode::Off, 0 });
	CHECK_EQ(g_options.size(), size_t(2));
	CHECK(g_options.back().mode == sl::ReflexMode::eOff);
	CHECK(!not_requested.state().mode_raised_for_frame_generation);
	CHECK(not_requested.state().requested_mode == ReflexMode::Off);
	CHECK(not_requested.state().latency_mode_enabled);
	// A device without the Streamline functions does not claim to drive Reflex.
	SlReflexDevice incomplete(SlReflexApi{}, SleepMode{ ReflexMode::On, 0 });
	CHECK(!incomplete.state().latency_mode_enabled);
	CHECK(!incomplete.state().sleep_mode_error.empty());
}

// --- SlPresentHooks: the present markers of Frame Generation mode -----------------------------------

namespace {

void *g_hook_table = nullptr;
struct FakeQueueObject {
	void **table = &g_hook_table;
} g_hook_queue_object;
VkQueue hook_queue() { return reinterpret_cast<VkQueue>(&g_hook_queue_object); }

std::shared_ptr<SlReflexDevice> g_hook_device; // what the provider hands the hooks
std::shared_ptr<ReflexDevice> hook_device_provider() { return g_hook_device; }

// The "next" vkQueuePresentKHR (Streamline's interposer in production): records what it was given and
// how many markers had been sent when it ran.
const VkPresentInfoKHR *g_presented_info = nullptr;
const void *g_presented_next = nullptr;
size_t g_markers_at_present = 0;
int g_present_calls = 0;
VkResult g_present_result = VK_SUCCESS;
VKAPI_ATTR VkResult VKAPI_CALL hook_next_present(VkQueue, const VkPresentInfoKHR *info) {
	++g_present_calls;
	g_presented_info = info;
	g_presented_next = info != nullptr ? info->pNext : nullptr;
	g_markers_at_present = g_markers.size();
	return g_present_result;
}

int g_submit_calls = 0;
const VkSubmitInfo *g_submitted = nullptr;
VKAPI_ATTR VkResult VKAPI_CALL hook_next_submit(VkQueue, uint32_t, const VkSubmitInfo *submits, VkFence) {
	++g_submit_calls;
	g_submitted = submits;
	return VK_SUCCESS;
}

void reset_hook_fake() {
	reset_fake();
	g_hook_device.reset();
	g_presented_info = nullptr;
	g_presented_next = nullptr;
	g_markers_at_present = 0;
	g_present_calls = 0;
	g_present_result = VK_SUCCESS;
	g_submit_calls = 0;
	g_submitted = nullptr;
}

} // namespace

TEST(sl_present_hooks_put_the_present_markers_around_the_present) {
	reset_hook_fake();
	FrameTokenSource source(&fake_get_new_frame_token);
	g_hook_device = std::make_shared<SlReflexDevice>(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	SlPresentHooks hooks(&hook_device_provider);
	FrameSequencer &seq = g_hook_device->sequencer();
	VkSwapchainKHR swapchain = reinterpret_cast<VkSwapchainKHR>(uintptr_t(0x5C01));
	uint32_t image = 0;
	VkPresentInfoKHR info{};
	info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	info.swapchainCount = 1;
	info.pSwapchains = &swapchain;
	info.pImageIndices = &image;

	// The frame as Godot drives it; the present itself only goes through the hook.
	g_hook_device->sleep();
	seq.begin_simulation(); // SIMULATION_START (INPUT_SAMPLE is dropped)
	seq.render_begin(seq.end_simulation()); // SIMULATION_END, RENDERSUBMIT_START
	// A submission of the frame: forwarded untouched (no tag, no copy).
	VkSubmitInfo submit{};
	submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	CHECK(hooks.queue_submit(hook_queue(), 1, &submit, VK_NULL_HANDLE, &hook_next_submit) == VK_SUCCESS);
	CHECK_EQ(g_submit_calls, 1);
	CHECK(g_submitted == &submit && submit.pNext == nullptr);
	CHECK_EQ(g_markers.size(), size_t(3));

	g_present_result = VK_SUBOPTIMAL_KHR;
	CHECK(hooks.queue_present(hook_queue(), &info, &hook_next_present) == VK_SUBOPTIMAL_KHR); // next's result
	CHECK_EQ(g_present_calls, 1);
	CHECK(g_presented_info == &info); // the host's own structure: no present ID, no copy
	CHECK(g_presented_next == nullptr && info.pNext == nullptr);
	const sl::PCLMarker expected[] = { sl::PCLMarker::eSimulationStart, sl::PCLMarker::eSimulationEnd,
		sl::PCLMarker::eRenderSubmitStart, sl::PCLMarker::eRenderSubmitEnd, sl::PCLMarker::ePresentStart,
		sl::PCLMarker::ePresentEnd };
	CHECK_EQ(g_markers.size(), size_t(6));
	CHECK_EQ(g_markers_at_present, size_t(5)); // RENDERSUBMIT_END and PRESENT_START before the present, PRESENT_END after
	const uint32_t frame_token = static_cast<uint32_t>(*source.current());
	if (g_markers.size() == 6) {
		for (size_t i = 0; i < 6; ++i) {
			CHECK(g_markers[i].first == expected[i]);
			CHECK_EQ(g_markers[i].second, frame_token); // the frame's one shared token
		}
	}

	// A second present of the same frame (another window): forwarded, no second pair of markers.
	g_present_result = VK_SUCCESS;
	CHECK(hooks.queue_present(hook_queue(), &info, &hook_next_present) == VK_SUCCESS);
	CHECK_EQ(g_present_calls, 2);
	CHECK_EQ(g_markers.size(), size_t(6));

	// The next frame gets its own pair, with its own token.
	g_hook_device->sleep();
	seq.begin_simulation();
	seq.render_begin(seq.end_simulation());
	hooks.queue_present(hook_queue(), &info, &hook_next_present);
	CHECK_EQ(g_markers.size(), size_t(12));
	if (g_markers.size() == 12) {
		CHECK(g_markers[10].first == sl::PCLMarker::ePresentStart);
		CHECK(g_markers[11].first == sl::PCLMarker::ePresentEnd);
		CHECK_EQ(g_markers[11].second, frame_token + 1);
	}
	g_hook_device.reset();
}

TEST(sl_present_hooks_pass_through_without_a_device) {
	reset_hook_fake();
	SlPresentHooks hooks(&hook_device_provider); // the provider returns null: sl.reflex not handed over yet
	VkPresentInfoKHR info{};
	info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	g_present_result = VK_ERROR_OUT_OF_DATE_KHR;
	CHECK(hooks.queue_present(hook_queue(), &info, &hook_next_present) == VK_ERROR_OUT_OF_DATE_KHR);
	CHECK_EQ(g_present_calls, 1);
	CHECK(g_presented_info == &info);
	CHECK(g_markers.empty());
	// A null present info is the loader's to reject, with or without a device.
	FrameTokenSource source(&fake_get_new_frame_token);
	g_hook_device = std::make_shared<SlReflexDevice>(fake_api(source), SleepMode{ ReflexMode::On, 0 });
	hooks.queue_present(hook_queue(), nullptr, &hook_next_present);
	CHECK_EQ(g_present_calls, 2);
	CHECK(g_presented_info == nullptr);
	CHECK(g_markers.empty());
	g_hook_device.reset();
	// The hooks ReflexFeature hands out: no Streamline device in this process, so a pass-through.
	lu::vk::QueueHooks &production = streamline_present_hooks();
	CHECK(ReflexFeature::get().streamline_device() == nullptr);
	CHECK(production.queue_present(hook_queue(), &info, &hook_next_present) == VK_ERROR_OUT_OF_DATE_KHR);
	CHECK_EQ(g_present_calls, 3);
	CHECK(g_markers.empty());
}
