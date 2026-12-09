#include "reflex/sl_reflex_device.h"

#include "core/log.h"

#include <chrono>

namespace lu::reflex {

bool to_pcl_marker(Marker marker, sl::PCLMarker &out) {
	switch (marker) {
		case Marker::SimulationStart:
			out = sl::PCLMarker::eSimulationStart;
			return true;
		case Marker::SimulationEnd:
			out = sl::PCLMarker::eSimulationEnd;
			return true;
		case Marker::RenderSubmitStart:
			out = sl::PCLMarker::eRenderSubmitStart;
			return true;
		case Marker::RenderSubmitEnd:
			out = sl::PCLMarker::eRenderSubmitEnd;
			return true;
		case Marker::PresentStart:
			out = sl::PCLMarker::ePresentStart;
			return true;
		case Marker::PresentEnd:
			out = sl::PCLMarker::ePresentEnd;
			return true;
		case Marker::TriggerFlash:
			out = sl::PCLMarker::eTriggerFlash;
			return true;
		case Marker::InputSample:
			return false; // deprecated in PCL: dropped
	}
	return false;
}

sl::ReflexMode to_sl_reflex_mode(ReflexMode mode) {
	switch (mode) {
		case ReflexMode::Off:
			return sl::ReflexMode::eOff;
		case ReflexMode::On:
			return sl::ReflexMode::eLowLatency;
		case ReflexMode::OnBoost:
			return sl::ReflexMode::eLowLatencyWithBoost;
	}
	return sl::ReflexMode::eOff;
}

ReflexMode frame_generation_reflex_mode(ReflexMode requested, bool frame_generation_requested) {
	return frame_generation_requested && requested == ReflexMode::Off ? ReflexMode::On : requested;
}

sl::FrameToken *FrameTokenSource::advance_locked() {
	if (mint_ == nullptr) {
		return current_;
	}
	sl::FrameToken *token = nullptr;
	uint32_t index = next_index_;
	if (mint_(token, &index) == sl::Result::eOk && token != nullptr) {
		current_ = token;
		++next_index_;
	}
	return current_;
}

sl::FrameToken *FrameTokenSource::advance() {
	std::lock_guard<std::mutex> lock(mutex_);
	return advance_locked();
}

sl::FrameToken *FrameTokenSource::current() {
	std::lock_guard<std::mutex> lock(mutex_);
	return current_ != nullptr ? current_ : advance_locked();
}

SlReflexDevice::SlReflexDevice(const SlReflexApi &api, const SleepMode &mode, bool frame_generation_requested) :
		api_(api), mode_(mode), fg_requested_(frame_generation_requested) {
	bool log_raise = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		log_raise = apply_options_locked();
	}
	if (log_raise) {
		log_mode_raised();
	}
}

bool SlReflexDevice::apply_options_locked() {
	// mode_ keeps what the user asked for; what is applied is not Off while Frame Generation is
	// requested (DLSS-G needs Reflex). Logged each time the raise begins.
	const ReflexMode applied = frame_generation_reflex_mode(mode_.mode, fg_requested_);
	const bool raised = applied != mode_.mode;
	const bool log_raise = raised && !mode_raised_;
	mode_raised_ = raised;
	if (api_.set_options == nullptr) {
		options_error_ = "the sl.reflex set-options function is missing";
		options_applied_ = false;
		return log_raise;
	}
	sl::ReflexOptions options{};
	options.mode = to_sl_reflex_mode(applied);
	options.frameLimitUs = mode_.minimum_interval_us; // Reflex's own FPS cap (driver-aware)
	const sl::Result r = api_.set_options(options);
	options_applied_ = r == sl::Result::eOk;
	options_error_ = options_applied_ ? std::string() : std::string("slReflexSetOptions failed");
	return log_raise;
}

void SlReflexDevice::log_mode_raised() {
	log::info("Reflex mode Off is applied as On while Frame Generation is on: DLSS Frame Generation requires Reflex");
}

void SlReflexDevice::set_frame_generation_requested(bool requested) {
	bool log_raise = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (fg_requested_ == requested) {
			return;
		}
		fg_requested_ = requested;
		if (mode_.mode != ReflexMode::Off) {
			return; // On and On + Boost are applied as they are either way: nothing to send
		}
		log_raise = apply_options_locked();
	}
	if (log_raise) {
		log_mode_raised();
	}
}

void SlReflexDevice::set_sleep_mode(const SleepMode &mode) {
	bool log_raise = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		mode_ = mode;
		log_raise = apply_options_locked();
	}
	if (log_raise) {
		log_mode_raised();
	}
}

bool SlReflexDevice::sleep() {
	PFun_slReflexSleep *sleep_fn = nullptr;
	sl::FrameToken *token = nullptr;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		sleep_fn = api_.sleep;
		// The sleep is the start of a new frame: mint that frame's one token here. Every other call of
		// the frame (the markers below, the Super Resolution evaluate, the Frame Generation present)
		// then uses current() — the same token — so Streamline's constants and present agree.
		token = api_.token_source != nullptr ? api_.token_source->advance() : nullptr;
		if (sleep_fn == nullptr || token == nullptr) {
			counters_.sleeps_skipped++;
			return false;
		}
	}
	// Outside the lock: slReflexSleep can block for a frame and must not stall the render thread's
	// marker calls (slReflexSleep and slPCLSetMarker are both thread-safe in Streamline).
	const auto start = std::chrono::steady_clock::now();
	const sl::Result r = sleep_fn(*token);
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	std::lock_guard<std::mutex> lock(mutex_);
	counters_.sleeps++;
	counters_.last_sleep_ms = ms;
	counters_.average_sleep_ms = counters_.sleeps == 1 ? ms : counters_.average_sleep_ms * 0.95 + ms * 0.05;
	return r == sl::Result::eOk;
}

void SlReflexDevice::emit_marker(uint64_t frame_id, Marker marker) {
	(void)frame_id; // the sequencer still orders the markers; the token is the frame's shared one
	sl::PCLMarker pcl;
	if (!to_pcl_marker(marker, pcl)) {
		return; // INPUT_SAMPLE: no PCL equivalent
	}
	std::lock_guard<std::mutex> lock(mutex_);
	if (api_.set_marker == nullptr || api_.token_source == nullptr) {
		return;
	}
	sl::FrameToken *token = api_.token_source->current();
	if (token == nullptr) {
		return;
	}
	api_.set_marker(pcl, *token);
	counters_.markers[static_cast<size_t>(marker)]++;
}

std::vector<FrameReport> SlReflexDevice::latency_reports() {
	std::lock_guard<std::mutex> lock(mutex_);
	std::vector<FrameReport> out;
	if (api_.get_state == nullptr) {
		return out;
	}
	sl::ReflexState rs{};
	if (api_.get_state(rs) != sl::Result::eOk) {
		return out;
	}
	out.reserve(sl::kReflexFrameReportCount);
	for (int i = 0; i < sl::kReflexFrameReportCount; ++i) {
		const sl::ReflexReport &r = rs.frameReport[i];
		if (r.frameID == 0 && r.simStartTime == 0 && r.gpuRenderEndTime == 0) {
			continue; // empty slot
		}
		FrameReport f;
		f.present_id = r.frameID;
		f.input_sample_us = r.inputSampleTime;
		f.sim_start_us = r.simStartTime;
		f.sim_end_us = r.simEndTime;
		f.render_submit_start_us = r.renderSubmitStartTime;
		f.render_submit_end_us = r.renderSubmitEndTime;
		f.present_start_us = r.presentStartTime;
		f.present_end_us = r.presentEndTime;
		f.driver_start_us = r.driverStartTime;
		f.driver_end_us = r.driverEndTime;
		f.os_render_queue_start_us = r.osRenderQueueStartTime;
		f.os_render_queue_end_us = r.osRenderQueueEndTime;
		f.gpu_render_start_us = r.gpuRenderStartTime;
		f.gpu_render_end_us = r.gpuRenderEndTime;
		out.push_back(f);
	}
	return out;
}

DeviceState SlReflexDevice::state() {
	std::lock_guard<std::mutex> lock(mutex_);
	DeviceState s;
	s.has_swapchain = true; // Streamline drives the present path when Frame Generation is on
	// "This device is driving Reflex", as Ll2Device reports it: independent of the mode (Off is applied
	// as low latency here, and the LL2 backend keeps sleeping and sending markers in mode Off too).
	s.latency_mode_enabled = api_.complete();
	s.requested_mode = mode_.mode;
	s.mode_raised_for_frame_generation = mode_raised_;
	s.sleep_enabled = true;
	s.sleep_mode_error = options_error_;
	s.counters = counters_;
	return s;
}

// ---------------------------------------------------------------------------------------------
// SlPresentHooks
// ---------------------------------------------------------------------------------------------

VkResult SlPresentHooks::create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
		const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain, PFN_vkCreateSwapchainKHR next) {
	return next(device, info, allocator, swapchain);
}

void SlPresentHooks::destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator,
		PFN_vkDestroySwapchainKHR next) {
	next(device, swapchain, allocator);
}

void SlPresentHooks::destroy_surface(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator,
		PFN_vkDestroySurfaceKHR next) {
	next(instance, surface, allocator);
}

VkResult SlPresentHooks::queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence,
		PFN_vkQueueSubmit next) {
	return next(queue, count, submits, fence); // no submission tags: Streamline attributes the GPU work
}

VkResult SlPresentHooks::queue_present(VkQueue queue, const VkPresentInfoKHR *info, PFN_vkQueuePresentKHR next) {
	const std::shared_ptr<ReflexDevice> device = provider_ != nullptr ? provider_() : nullptr;
	if (!device || info == nullptr) {
		return next(queue, info);
	}
	FrameSequencer &sequencer = device->sequencer();
	const uint64_t present_id = sequencer.present_begin(); // [RENDERSUBMIT_END] PRESENT_START; 0: no new frame
	const VkResult result = next(queue, info); // the host's present info, unchanged (no present ID)
	sequencer.present_end(present_id); // PRESENT_END (no-op without an ID)
	return result;
}

} // namespace lu::reflex
