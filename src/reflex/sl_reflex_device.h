// NVIDIA Reflex through Streamline's sl.reflex / sl.pcl plugins, the sibling of Ll2Device used when
// DLSS Frame Generation is on (Phase 3). Frame Generation requires Reflex to run through Streamline
// (so its frame scheduler and Reflex agree on pacing), so the VK_NV_low_latency2 path is kept out of
// the device and this drives Reflex instead.
//
// It implements the same ReflexDevice contract and reuses reflex::FrameSequencer for the marker
// ordering (the sequencer is marker-API-agnostic): each marker becomes an slPCLSetMarker, the
// per-frame sleep an slReflexSleep, the options an slReflexSetOptions, and the statistics come from
// slReflexGetState. The coupling is the Streamline frame token: one token per frame index threads
// through that frame's sleep and markers (a mismatch makes Streamline report "common constants
// cannot be found for frame N").
//
// The Streamline functions are injected as a struct of pointers (SlReflexApi), resolved from the
// loaded plugins by dlss::Streamline. Unit-tested with a fake SlReflexApi (no NVIDIA runtime).
#pragma once

#include "reflex/reflex_device.h"
#include "vk/queue_hooks.h"

#include <sl.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace lu::reflex {

// One Streamline frame token per frame, shared by every subsystem that touches a frame: the
// sl.reflex markers / slReflexSleep, the Super Resolution slSetConstants / slEvaluateFeature, and
// the Frame Generation present. Streamline's commonInterface keys a frame's constants on this token,
// so if different subsystems minted their own, the FG present would look the constants up under the
// wrong id ("Unable to find 'common' constants for frame N") and disable per-frame. advance() at
// frame start mints the next monotonic token; current() returns it for the rest of that frame.
//
// dlss::Streamline owns one instance (when the Frame Generation plugins are loaded) and threads it
// into evaluate() and into SlReflexDevice via SlReflexApi. Thread-safe; targets Godot's default
// thread model (render on the main thread), where a frame's calls are sequential.
class FrameTokenSource {
public:
	explicit FrameTokenSource(PFun_slGetNewFrameToken *mint) :
			mint_(mint) {}

	sl::FrameToken *advance(); // frame start: mint the next frame's token and make it current
	sl::FrameToken *current(); // this frame's token (mints the first lazily)

private:
	sl::FrameToken *advance_locked(); // mutex_ held
	std::mutex mutex_;
	PFun_slGetNewFrameToken *mint_ = nullptr;
	uint32_t next_index_ = 0;
	sl::FrameToken *current_ = nullptr;
};

// The Streamline functions SlReflexDevice needs: the shared per-frame token source plus the
// sl.reflex and sl.pcl plugin functions. dlss::Streamline fills these once the plugins are resolved
// on the device; unit tests pass fakes.
struct SlReflexApi {
	FrameTokenSource *token_source = nullptr; // the one token per frame (shared with SR + FG)
	PFun_slReflexSetOptions *set_options = nullptr;
	PFun_slReflexSleep *sleep = nullptr;
	PFun_slReflexGetState *get_state = nullptr;
	PFun_slPCLSetMarker *set_marker = nullptr;

	bool complete() const { return token_source && set_options && sleep && get_state && set_marker; }
};

// Maps a reflex::Marker to Streamline's PCLMarker. Returns false for markers PCL has no equivalent
// for (INPUT_SAMPLE is deprecated in PCL and is dropped).
bool to_pcl_marker(Marker marker, sl::PCLMarker &out);
// Maps the Reflex mode to Streamline's ReflexMode.
sl::ReflexMode to_sl_reflex_mode(ReflexMode mode);
// The mode SlReflexDevice applies for a requested one. NVIDIA requires Reflex to be on with DLSS-G,
// so while Frame Generation is requested (`frame_generation_requested`: the addon asks the backend to
// generate frames right now) Off becomes On (low latency). Without that request Off is Off: the
// device also exists in a run where Frame Generation was merely permitted at startup and the player
// has it switched off, and there the player's choice counts. On and On + Boost are always kept.
ReflexMode frame_generation_reflex_mode(ReflexMode requested, bool frame_generation_requested);

class SlReflexDevice final : public MarkerSink, public ReflexDevice {
public:
	// `mode` is applied immediately (slReflexSetOptions; Off as low latency while Frame Generation is
	// requested, see frame_generation_reflex_mode). The requested mode stays readable in
	// state().requested_mode.
	SlReflexDevice(const SlReflexApi &api, const SleepMode &mode, bool frame_generation_requested = false);

	// The Frame Generation request changed (main thread, from where the request is pushed to the
	// backend): the options are applied again when that changes what mode Off stands for.
	void set_frame_generation_requested(bool requested);

	// --- ReflexDevice ---
	FrameSequencer &sequencer() override { return sequencer_; }
	bool sleep() override; // slReflexSleep for the upcoming frame's token
	void set_sleep_mode(const SleepMode &mode) override;
	std::vector<FrameReport> latency_reports() override; // from slReflexGetState's 64-frame report
	DeviceState state() override;

	// --- MarkerSink ---
	void emit_marker(uint64_t frame_id, Marker marker) override; // slPCLSetMarker with the frame's shared token

private:
	// mutex_ held. Returns true when the caller should log (after unlocking: the log sink may call
	// back into the addon) that Off was raised to low latency; once per device.
	bool apply_options_locked();
	static void log_mode_raised();

	SlReflexApi api_;
	std::mutex mutex_;
	SleepMode mode_;
	bool options_applied_ = false;
	bool fg_requested_ = false; // Frame Generation is requested right now
	bool mode_raised_ = false; // Off requested, low latency applied (only while fg_requested_)
	std::string options_error_;
	Counters counters_;
	FrameSequencer sequencer_{ *this };
};

// The queue hooks of Frame Generation mode: PRESENT_START before and PRESENT_END after the host's
// vkQueuePresentKHR, through the Streamline Reflex device's sequencer (which also sends the frame's
// RENDERSUBMIT_END first if nothing did, and gives no markers to a present without a new frame), so
// sl.pcl sees the present. Unlike the LL2 hooks nothing is patched: the present info and every
// submission reach `next` (Streamline's interposer) exactly as the host passed them, and the
// swapchain / surface calls pass straight through. While the provider returns no device (Streamline
// has not handed over sl.reflex, or released it) the present is a pure pass-through too.
class SlPresentHooks final : public vk::QueueHooks {
public:
	// Returns the device whose sequencer gets the present events, or null. Called on every present.
	using DeviceProvider = std::shared_ptr<ReflexDevice> (*)();
	explicit SlPresentHooks(DeviceProvider provider) :
			provider_(provider) {}

	VkResult create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *allocator,
			VkSwapchainKHR *swapchain, PFN_vkCreateSwapchainKHR next) override;
	void destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator,
			PFN_vkDestroySwapchainKHR next) override;
	void destroy_surface(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator,
			PFN_vkDestroySurfaceKHR next) override;
	VkResult queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence, PFN_vkQueueSubmit next) override;
	VkResult queue_present(VkQueue queue, const VkPresentInfoKHR *info, PFN_vkQueuePresentKHR next) override;

private:
	DeviceProvider provider_ = nullptr;
};

} // namespace lu::reflex
