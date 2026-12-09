// DLSS Frame Generation (Phase 3) capability + status holder.
//
// Frame Generation (and Multi Frame Generation on GeForce RTX 50) needs a GeForce RTX 40 series
// (Ada) GPU or newer, a recent NVIDIA driver and Windows 10 20H1+ with hardware-accelerated GPU
// scheduling. FgCaps holds the REAL GPU the plugin sees at start-up (vendor, architecture and driver
// from the gpu_precheck adapter probe, dlss::check_adapters / dlss::nvidia_driver_version, reused).
// The OS / HAGS requirement is not probed (Streamline's own verdict covers it when the runtime
// loads), so os_known is false and a capable GPU is not refused on OS grounds here. Whether a
// capable run really prepares Frame Generation at startup is fg_startup_block_reason(); whether it
// is driven in a frame is fg_availability().
//
// check_frame_generation() is the real capability logic. It is unit-tested with injected fake caps
// (dlss::FgCaps); bootstrap.cpp builds the real caps. The status wording mirrors dlss::DlssFeature /
// get_dlss_status(): a bare reason here, "unavailable: " / "off: " prefixed by the public API.
//
// Pure C++: no Godot types, so the rules and the architecture classifier are unit-tested.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace lu::dlss {

// The NVIDIA GPU architecture, as far as Frame Generation cares. Frame Generation needs Ada or
// newer; Multi Frame Generation (3x / 4x) needs Blackwell. "Unknown" is the value for an adapter
// that was not probed or whose name the classifier cannot place; it counts as unsupported.
enum class NvArchitecture : int { Unknown = 0, PreAda = 1, Ada = 2, Blackwell = 3 };

// Frame Generation's minimum NVIDIA driver (README requirements: 520, 527.64+ for native Vulkan
// optical flow; the stricter number is used so the Vulkan path is covered).
inline constexpr uint32_t FG_MIN_DRIVER_MAJOR = 527;
inline constexpr uint32_t FG_MIN_DRIVER_MINOR = 64;

// What Frame Generation's decision needs. Milestone H2 fills the GPU fields from the adapter the
// plugin probes at start-up; the OS / HAGS gate is deferred (os_known false), so it does not refuse
// a capable GPU yet.
struct FgCaps {
	bool probed = false; // the GPU capability was really queried (false: not probed, e.g. the editor)
	bool vulkan_device = false; // a Vulkan device exists (headless / non-Vulkan: nothing to generate)
	uint32_t vendor_id = 0; // 0x10DE for NVIDIA
	uint32_t device_id = 0; // PCI device ID (a secondary signal for the architecture classifier)
	std::string gpu_name;
	uint32_t driver_major = 0;
	uint32_t driver_minor = 0;
	NvArchitecture architecture = NvArchitecture::Unknown;
	bool os_known = false; // the OS / HAGS requirement was determined (false in milestone H2)
	bool os_supported = false; // Windows 10 20H1+ with HAGS on (only consulted when os_known)
};

// The NVIDIA GPU architecture from the adapter's vendor, name and device ID (pure, unit-tested).
// Non-NVIDIA -> Unknown. GeForce RTX 50xx -> Blackwell, RTX 40xx (or an "Ada" name) -> Ada, RTX
// 30xx / 20xx, every GTX and every Quadro (the "Quadro RTX 4000 / 5000 / 6000 / 8000" are Turing,
// whatever their number suggests) -> PreAda; an NVIDIA name it cannot place -> Unknown (conservative).
NvArchitecture classify_nvidia_architecture(uint32_t vendor_id, const std::string &name, uint32_t device_id);

// "unknown", "pre-Ada", "Ada" or "Blackwell" (for the status).
const char *nv_architecture_name(NvArchitecture architecture);

// The highest frame-generation multiplier an architecture offers: 1 = no Frame Generation, 2 = Ada
// Frame Generation, 4 = Blackwell Multi Frame Generation. A conservative guess used until the
// runtime reports the real ceiling.
int max_multiplier_for(NvArchitecture architecture);

// The frame multiplier for a Streamline numFramesToGenerateMax (sl_dlss_g.h DLSSGState): one real
// frame plus that many generated, so the multiplier is numFramesToGenerateMax + 1 (5 -> 6x). 0 (no
// generated frames) maps to 1 (no Frame Generation).
int fg_multiplier_from_frames_to_generate(uint32_t num_frames_to_generate_max);

// numFramesToGenerate for slDLSSGSetOptions from the MFG multiplier setting (0 Auto, 2, 3, 4) and the
// runtime's ceiling (DLSSGState::numFramesToGenerateMax). 2x->1, 3x->2, 4x->3 (multiplier - 1); Auto
// -> the ceiling; the result is capped to the ceiling and never below 1 (Frame Generation generates
// at least one frame when on). num_frames_to_generate_max 0 (unknown) leaves Auto at 1.
uint32_t fg_num_frames_to_generate(int mfg_multiplier, uint32_t num_frames_to_generate_max);

// Whether and why Frame Generation runs, given the capability and the live state. Pure, unit-tested;
// the public API maps it to the status string (and drives Frame Generation only for Driving).
enum class FgAvailability {
	Unavailable, // the hardware / driver / OS cannot run Frame Generation (non-RTX, etc.), or this run did not load it
	Off, // available, but frame_generation is Off
	NeedsDefaultThreadModel, // on, but Godot renders on a separate thread (see below)
	NeedsUpscaler, // on, but no DLSS Super Resolution / DLAA upscaler is active (Frame Generation rides on it)
	NeedsVSyncOff, // on and upscaling, but VSync is on (Frame Generation needs VSync off on Vulkan)
	Driving, // on, upscaling, VSync off: Frame Generation is driven
};
// `available`: FgStatus::available (the hardware can run it and this run loaded it). `sr_active`: a
// DLSS frame was really upscaled just now (not merely "DLSS is enabled"), so a menu without a 3D
// camera lowers the request. `separate_render_thread`: Godot's "Separate" thread model; the one
// Streamline frame token per frame is advanced on the main thread at the Reflex sleep and read by the
// render thread, which is only one frame when both are the same thread.
FgAvailability fg_availability(bool available, bool fg_mode_on, bool sr_active, bool vsync_on, bool separate_render_thread);

// Whether slDLSSGSetOptions(eOff) has to be sent now, outside an evaluation. Frame Generation's
// options are only sent from inside the Super Resolution evaluation, so when the request is lowered
// and no evaluation follows (a menu without a 3D camera, DLSS disabled at run time, Auto below
// 1080p) DLSS-G would keep interpolating stale frames. `last_sent_on`: the mode last sent to
// Streamline was eOn. Nothing is sent when Frame Generation was never switched on.
bool fg_off_needed(bool last_sent_on, bool request_on);

// Why DLSS-G is not generating, from DLSSGState::status (a bit mask, sl_dlss_g.h DLSSGStatus) and
// DLSSGState::minWidthOrHeight. "" for eOk; several set bits are joined with "; "; bits this addon
// does not know are reported with their value.
std::string fg_runtime_status_text(uint32_t status_bits, uint32_t min_width_or_height);

// What decides, at startup, whether a hardware-capable run prepares Frame Generation.
struct FgStartup {
	bool fg_enabled = false; // latency_upscaling/fg/enabled
	bool fg_mode_on = false; // latency_upscaling/fg/mode is not Off
	bool dlss_enabled = false; // latency_upscaling/dlss/enabled (the NVIDIA runtime is only loaded then)
	bool forward_plus = false; // the Forward+ renderer on Vulkan with a window (DLSS's upscaler slot)
	std::string runtime_dir; // where the NVIDIA runtime is looked for (UTF-8)
	std::vector<std::string> missing_files; // its Super Resolution and Frame Generation files not found there
};
// "" when Frame Generation may be prepared (the FG plugins requested from Streamline, Reflex routed
// through sl.reflex), else why not, worded for get_frame_generation_status() ("unavailable: <this>").
// Pure, unit-tested. The checks that need no runtime come first, so the reason names what the
// developer has to change.
std::string fg_startup_block_reason(const FgStartup &startup);

// DLSS Frame Generation HUD-less recomposition (milestone H6). By default Frame Generation
// interpolates the composited backbuffer (3D + UI), so the UI ghosts on generated frames. When the
// game provides both a HUD-less colour (the 3D scene without UI) and a UI layer (colour + alpha),
// Frame Generation can interpolate the HUD-less colour and recompose the UI cleanly onto real AND
// generated frames instead. These are the resources to tag and whether to enable that path.
struct FgUiRecomposition {
	bool enabled = false; // DLSSGOptions.enableUserInterfaceRecomposition
	bool tag_hud_less = false; // tag kBufferTypeHUDLessColor from the HUD-less source
	bool tag_ui = false; // tag kBufferTypeUIColorAndAlpha from the UI layer
};

// Whether to drive HUD-less recomposition this frame (pure, unit-tested). It needs all three: Frame
// Generation actually driving, a HUD-less colour to interpolate and a UI layer to recompose. Anything
// less keeps the present-only path (no HUD-less / UI tags, recomposition off), so a game that provides
// neither — or only one — is never regressed. `fg_driving`: Frame Generation is set to On this frame.
// `hud_less_valid` / `ui_valid`: the game supplied the image and it resolved to a Vulkan image.
FgUiRecomposition fg_ui_recomposition(bool fg_driving, bool hud_less_valid, bool ui_valid);

// When to look a game-provided HUD-less / UI texture up again after it did not resolve to a Vulkan
// image. A SubViewport's texture can lack its RenderingDevice backing for a frame (zero size, not
// allocated yet), so one failure must not switch UI recomposition off for good; a freed RID never
// resolves and makes the engine report an error per lookup, so it must not be tried every frame
// either. A failed RID (identified by the serial of its set call) is tried again after FIRST_WAIT
// frames, then after twice as many each time up to MAX_WAIT, and at once when the game sets it
// anew or Frame Generation is requested again (reset()). Render thread only; pure, unit-tested.
struct LayerResolveRetry {
	static constexpr uint32_t FIRST_WAIT = 30;
	static constexpr uint32_t MAX_WAIT = 960;

	// Once per frame in which the layer would be resolved: whether to look it up this frame.
	bool should_try(uint64_t serial) {
		if (serial != failed_serial_) {
			return true;
		}
		if (frames_left_ > 1) {
			--frames_left_;
			return false;
		}
		return true;
	}
	void failed(uint64_t serial) {
		wait_ = serial != failed_serial_ ? FIRST_WAIT : (wait_ * 2 > MAX_WAIT ? MAX_WAIT : wait_ * 2);
		failed_serial_ = serial;
		frames_left_ = wait_;
	}
	void resolved() { reset(); }
	void reset() {
		failed_serial_ = 0; // serials start at 1
		frames_left_ = 0;
		wait_ = FIRST_WAIT;
	}

private:
	uint64_t failed_serial_ = 0;
	uint32_t frames_left_ = 0;
	uint32_t wait_ = FIRST_WAIT;
};

// "" when Frame Generation could run on these caps, otherwise a player-actionable reason (without a
// leading "unavailable: "; the public API adds that, mirroring get_dlss_status()).
std::string check_frame_generation(const FgCaps &caps);

struct FgStatus {
	bool supported = false; // the hardware / driver / OS could run Frame Generation
	// ... and this run prepared it at startup (fg_startup_block_reason() was empty). Only then can
	// frame_generation = On do anything.
	bool available = false;
	bool active = false; // always false here: the live state comes from the DLSS backend
	std::string reason; // why it is not available ("" when it is)
	int max_multiplier = 1; // the highest multiplier the hardware offers (1 = none)
};

// Process-wide holder, configured once at CORE start-up (bootstrap.cpp) with the caps of the first
// adapter and, where the hardware could run Frame Generation, the reason this run does not prepare it.
class FgFeature {
public:
	static FgFeature &get();

	// CORE initialisation. `caps`: the capability for this run (not probed in the editor and without
	// the hook: Frame Generation then reports "unavailable" regardless of the GPU).
	void configure(const FgCaps &caps);

	// The runtime's real multiplier ceiling, from slDLSSGGetState().numFramesToGenerateMax once Frame
	// Generation is loaded (RTX only). 0 clears it (fall back to the architecture guess). It overrides
	// the guess only while Frame Generation is supported.
	void set_runtime_max_multiplier(int multiplier);

	// CORE initialisation, after configure(): why this run does not prepare Frame Generation although
	// the hardware could run it (fg_startup_block_reason()); "" when it does.
	void set_startup_block(const std::string &reason);

	FgStatus status() const;
	FgCaps caps() const; // what configure() was given (for the status)

private:
	mutable std::mutex mutex_;
	FgCaps caps_;
	std::string startup_block_;
	int runtime_max_multiplier_ = 0; // 0 = not reported yet; use the architecture guess
};

} // namespace lu::dlss
