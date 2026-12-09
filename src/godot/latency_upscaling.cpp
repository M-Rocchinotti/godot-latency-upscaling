#include "godot/latency_upscaling.h"
#include "godot/upscaler.h"

#include "core/log.h"
#include "core/settings.h"
#include "core/version.h"
#include "dlss/dlss_feature.h"
#include "dlss/fg_feature.h"
#include "godot/bootstrap.h"
#include "reflex/frame_limiter.h"
#include "reflex/latency_stats.h"
#include "reflex/reflex_ll2.h"
#include "vk/dispatch.h"

#include <godot_cpp/classes/class_db_singleton.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/input.hpp>
#include <godot_cpp/classes/main_loop.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/object.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <chrono>

using namespace godot;

namespace lu {
namespace {

constexpr const char *OVERLAY_SCRIPT = "res://addons/latency_upscaling/overlay/latency_overlay.gd";
constexpr const char *OVERLAY_NODE_NAME = "LatencyUpscalingLatencyOverlay";
constexpr const char *EXPORT_CHECK_SCRIPT = "res://addons/latency_upscaling/nvidia_runtime_export_check.gd";
// The Reflex and Frame Generation status texts are compared for the *_changed signals every this
// many frames (building them takes locks and strings); the DLSS status and the render size are
// compared every frame, as integers.
constexpr int SLOW_STATUS_POLL_FRAMES = 15;

uint64_t steady_now_us() {
	return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

PackedStringArray to_packed(const std::vector<std::string> &list) {
	PackedStringArray out;
	for (const std::string &item : list) {
		out.push_back(String::utf8(item.c_str()));
	}
	return out;
}

String vk_version_string(uint32_t v) {
	return vformat("%d.%d.%d", static_cast<int>(VK_API_VERSION_MAJOR(v)), static_cast<int>(VK_API_VERSION_MINOR(v)),
			static_cast<int>(VK_API_VERSION_PATCH(v)));
}

String driver_version_string(uint32_t vendor_id, uint32_t v) {
	if (vendor_id == 0x10DE) { // NVIDIA packs 10.8.8.6 bits
		return vformat("%d.%02d", static_cast<int>((v >> 22) & 0x3ff), static_cast<int>((v >> 14) & 0xff));
	}
	return vformat("0x%08x", static_cast<int64_t>(v));
}

std::shared_ptr<reflex::ReflexDevice> active_reflex_device() {
	return reflex::ReflexFeature::get().active_device();
}

Dictionary report_to_dictionary(const reflex::FrameReport &r) {
	Dictionary d;
	d["present_id"] = static_cast<int64_t>(r.present_id);
	d["input_sample_us"] = static_cast<int64_t>(r.input_sample_us);
	d["sim_start_us"] = static_cast<int64_t>(r.sim_start_us);
	d["sim_end_us"] = static_cast<int64_t>(r.sim_end_us);
	d["render_submit_start_us"] = static_cast<int64_t>(r.render_submit_start_us);
	d["render_submit_end_us"] = static_cast<int64_t>(r.render_submit_end_us);
	d["present_start_us"] = static_cast<int64_t>(r.present_start_us);
	d["present_end_us"] = static_cast<int64_t>(r.present_end_us);
	d["driver_start_us"] = static_cast<int64_t>(r.driver_start_us);
	d["driver_end_us"] = static_cast<int64_t>(r.driver_end_us);
	d["os_render_queue_start_us"] = static_cast<int64_t>(r.os_render_queue_start_us);
	d["os_render_queue_end_us"] = static_cast<int64_t>(r.os_render_queue_end_us);
	d["gpu_render_start_us"] = static_cast<int64_t>(r.gpu_render_start_us);
	d["gpu_render_end_us"] = static_cast<int64_t>(r.gpu_render_end_us);
	return d;
}

} // namespace

LatencyUpscaling *LatencyUpscaling::singleton_ = nullptr;

LatencyUpscaling::LatencyUpscaling() {
	singleton_ = this;
	const Settings &settings = boot_state().resolved.settings;
	mode_ = static_cast<ReflexMode>(settings.reflex_mode);
	fps_limit_ = settings.reflex_fps_limit;
	fps_interval_us_ = fps_limit_to_interval_us(fps_limit_);
	flash_marker_ = settings.reflex_flash_indicator;
	fg_mode_ = static_cast<FrameGenerationMode>(settings.fg_mode);
	mfg_multiplier_ = settings.fg_multiplier;
}

LatencyUpscaling::~LatencyUpscaling() {
	if (singleton_ == this) {
		singleton_ = nullptr;
	}
}

void LatencyUpscaling::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_status"), &LatencyUpscaling::get_status);
	ClassDB::bind_method(D_METHOD("is_reflex_supported"), &LatencyUpscaling::is_reflex_supported);
	ClassDB::bind_method(D_METHOD("is_reflex_active"), &LatencyUpscaling::is_reflex_active);
	ClassDB::bind_method(D_METHOD("get_reflex_status"), &LatencyUpscaling::get_reflex_status);
	ClassDB::bind_method(D_METHOD("set_reflex_mode", "mode"), &LatencyUpscaling::set_reflex_mode);
	ClassDB::bind_method(D_METHOD("get_reflex_mode"), &LatencyUpscaling::get_reflex_mode);
	ClassDB::bind_method(D_METHOD("set_reflex_fps_limit", "fps"), &LatencyUpscaling::set_reflex_fps_limit);
	ClassDB::bind_method(D_METHOD("get_reflex_fps_limit"), &LatencyUpscaling::get_reflex_fps_limit);
	ClassDB::bind_method(D_METHOD("get_latency_stats"), &LatencyUpscaling::get_latency_stats);
	ClassDB::bind_method(D_METHOD("get_latency_reports"), &LatencyUpscaling::get_latency_reports);
	ClassDB::bind_method(D_METHOD("trigger_flash"), &LatencyUpscaling::trigger_flash);
	ClassDB::bind_method(D_METHOD("set_overlay_visible", "visible"), &LatencyUpscaling::set_overlay_visible);
	ClassDB::bind_method(D_METHOD("is_overlay_visible"), &LatencyUpscaling::is_overlay_visible);
	ClassDB::bind_method(D_METHOD("get_version"), &LatencyUpscaling::get_version);
	ClassDB::bind_method(D_METHOD("is_dlss_supported"), &LatencyUpscaling::is_dlss_supported);
	ClassDB::bind_method(D_METHOD("is_dlss_active"), &LatencyUpscaling::is_dlss_active);
	ClassDB::bind_method(D_METHOD("get_dlss_status"), &LatencyUpscaling::get_dlss_status);
	ClassDB::bind_method(D_METHOD("set_dlss_enabled", "enabled"), &LatencyUpscaling::set_dlss_enabled);
	ClassDB::bind_method(D_METHOD("is_dlss_enabled"), &LatencyUpscaling::is_dlss_enabled);
	ClassDB::bind_method(D_METHOD("set_dlss_quality", "quality"), &LatencyUpscaling::set_dlss_quality);
	ClassDB::bind_method(D_METHOD("get_dlss_quality"), &LatencyUpscaling::get_dlss_quality);
	ClassDB::bind_method(D_METHOD("set_dlss_preset", "preset"), &LatencyUpscaling::set_dlss_preset);
	ClassDB::bind_method(D_METHOD("get_dlss_preset"), &LatencyUpscaling::get_dlss_preset);
	ClassDB::bind_method(D_METHOD("reset_dlss_history"), &LatencyUpscaling::reset_dlss_history);
	ClassDB::bind_method(D_METHOD("get_render_size"), &LatencyUpscaling::get_render_size);
	ClassDB::bind_method(D_METHOD("get_target_size"), &LatencyUpscaling::get_target_size);
	ClassDB::bind_method(D_METHOD("get_render_scale"), &LatencyUpscaling::get_render_scale);
	// From NVIDIA's ratio table; the DLSS runtime may pick a size that differs by a pixel or two.
	ClassDB::bind_method(D_METHOD("get_dlss_render_size", "quality", "target_size"), &LatencyUpscaling::get_dlss_render_size);
	ClassDB::bind_method(D_METHOD("is_frame_generation_supported"), &LatencyUpscaling::is_frame_generation_supported);
	ClassDB::bind_method(D_METHOD("is_frame_generation_active"), &LatencyUpscaling::is_frame_generation_active);
	ClassDB::bind_method(D_METHOD("is_frame_generation_recomposing"), &LatencyUpscaling::is_frame_generation_recomposing);
	ClassDB::bind_method(D_METHOD("get_frame_generation_status"), &LatencyUpscaling::get_frame_generation_status);
	ClassDB::bind_method(D_METHOD("set_frame_generation_mode", "mode"), &LatencyUpscaling::set_frame_generation_mode);
	ClassDB::bind_method(D_METHOD("get_frame_generation_mode"), &LatencyUpscaling::get_frame_generation_mode);
	ClassDB::bind_method(D_METHOD("set_mfg_multiplier", "multiplier"), &LatencyUpscaling::set_mfg_multiplier);
	ClassDB::bind_method(D_METHOD("get_mfg_multiplier"), &LatencyUpscaling::get_mfg_multiplier);
	ClassDB::bind_method(D_METHOD("get_max_frame_generation_multiplier"), &LatencyUpscaling::get_max_frame_generation_multiplier);
	ClassDB::bind_method(D_METHOD("set_hudless_source", "texture"), &LatencyUpscaling::set_hudless_source);
	ClassDB::bind_method(D_METHOD("set_ui_layer", "texture"), &LatencyUpscaling::set_ui_layer);
#ifdef DEBUG_ENABLED
	ClassDB::bind_method(D_METHOD("_set_upscaler_test_conventions", "jitter_x", "jitter_y", "motion"),
			&LatencyUpscaling::_set_upscaler_test_conventions);
	ClassDB::bind_method(D_METHOD("_reset_upscaler_history", "phase"), &LatencyUpscaling::_reset_upscaler_history, DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("_request_upscaler_readbacks", "frames"), &LatencyUpscaling::_request_upscaler_readbacks);
	ClassDB::bind_method(D_METHOD("_set_upscaler_test_native_mode", "mode"), &LatencyUpscaling::_set_upscaler_test_native_mode);
	ClassDB::bind_method(D_METHOD("_set_upscaler_test_velocity_fill", "mode"), &LatencyUpscaling::_set_upscaler_test_velocity_fill);
	ClassDB::bind_method(D_METHOD("_set_upscaler_test_cut_thresholds", "angle_degrees", "distance"),
			&LatencyUpscaling::_set_upscaler_test_cut_thresholds);
#endif

	ADD_PROPERTY(PropertyInfo(Variant::INT, "reflex_mode", PROPERTY_HINT_ENUM, "Off,On,On + Boost"), "set_reflex_mode", "get_reflex_mode");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "reflex_fps_limit", PROPERTY_HINT_RANGE, "0,1000,0.1"), "set_reflex_fps_limit", "get_reflex_fps_limit");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "overlay_visible"), "set_overlay_visible", "is_overlay_visible");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "dlss_enabled"), "set_dlss_enabled", "is_dlss_enabled");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "dlss_quality", PROPERTY_HINT_ENUM, "Auto,DLAA,Quality,Balanced,Performance,Ultra Performance"),
			"set_dlss_quality", "get_dlss_quality");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "dlss_preset", PROPERTY_HINT_ENUM, "Default,J,K,L,M"), "set_dlss_preset", "get_dlss_preset");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "frame_generation", PROPERTY_HINT_ENUM, "Off,On"), "set_frame_generation_mode", "get_frame_generation_mode");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "mfg_multiplier", PROPERTY_HINT_ENUM, "Auto:0,2x:2,3x:3,4x:4"), "set_mfg_multiplier", "get_mfg_multiplier");

	BIND_ENUM_CONSTANT(REFLEX_MODE_OFF);
	BIND_ENUM_CONSTANT(REFLEX_MODE_ON);
	BIND_ENUM_CONSTANT(REFLEX_MODE_ON_BOOST);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_AUTO);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_DLAA);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_QUALITY);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_BALANCED);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_PERFORMANCE);
	BIND_ENUM_CONSTANT(DLSS_QUALITY_ULTRA_PERFORMANCE);
	BIND_ENUM_CONSTANT(DLSS_PRESET_DEFAULT);
	BIND_ENUM_CONSTANT(DLSS_PRESET_J);
	BIND_ENUM_CONSTANT(DLSS_PRESET_K);
	BIND_ENUM_CONSTANT(DLSS_PRESET_L);
	BIND_ENUM_CONSTANT(DLSS_PRESET_M);
	BIND_ENUM_CONSTANT(FRAME_GENERATION_OFF);
	BIND_ENUM_CONSTANT(FRAME_GENERATION_ON);

	// Emitted from the main thread (at the end of a main-loop iteration), only when the value changed.
	// The Reflex and Frame Generation ones are checked a few times per second, the others every frame.
	ADD_SIGNAL(MethodInfo("reflex_status_changed", PropertyInfo(Variant::STRING, "status")));
	ADD_SIGNAL(MethodInfo("dlss_status_changed", PropertyInfo(Variant::BOOL, "active"), PropertyInfo(Variant::STRING, "status")));
	ADD_SIGNAL(MethodInfo("frame_generation_status_changed", PropertyInfo(Variant::BOOL, "active"),
			PropertyInfo(Variant::STRING, "status")));
	ADD_SIGNAL(MethodInfo("render_size_changed", PropertyInfo(Variant::VECTOR2I, "render_size"),
			PropertyInfo(Variant::VECTOR2I, "target_size")));
}

// ---------------------------------------------------------------------------------------------
// Frame-loop wiring. One iteration of Godot 4.7's Main::iteration(), and what happens where:
//
//   [OS run loop] DisplayServer::process_events()      input is sampled here
//   Main::iteration()
//     physics steps, SceneTree process_frame ...       simulation
//     RenderingServer::draw()
//       emit frame_pre_draw          -> on_frame_pre_draw(): [TRIGGER_FLASH] SIMULATION_END(N),
//                                       then queue on_render_frame_begin(N) on the render thread
//       (render thread) _draw()      -> on_render_frame_begin(N): RENDERSUBMIT_START(N)
//         ... vkQueueSubmit          -> submissions tagged with present ID N
//         vkQueuePresentKHR          -> RENDERSUBMIT_END(N) PRESENT_START(N), VkPresentIdKHR = N,
//                                       PRESENT_END(N)   (reflex/reflex_ll2.cpp)
//     GDExtension frame callback     -> on_frame(): queue on_render_frame_end(N) behind _draw(N)
//                                       (RENDERSUBMIT_END(N) if no present sent it), then
//                                       vkLatencySleepNV + wait, then SIMULATION_START(N+1),
//                                       INPUT_SAMPLE(N+1)
//     ScriptServer::frame, AudioServer::update, OS::add_frame_delay
//   [OS run loop] DisplayServer::process_events()      input for N+1
//
// The sleep sits at the last point an extension can reach before input sampling, which is
// where NVIDIA's Reflex guide puts it ("sleep, then sample input, then simulate"); the NVIDIA
// Godot fork calls slReflexSleep at the same point (end of Main::iteration, main.cpp:5154).
// Details and the reasoning per marker: docs/ARCHITECTURE.md.
// ---------------------------------------------------------------------------------------------

void LatencyUpscaling::connect_frame_signals() {
	// Engine singletons are only reachable by name once Godot has registered them, which happens
	// after the SCENE initialisation level: hence this runs from the startup callback. Reflex (its
	// markers) and the upscaler (the current camera, before the frame renders) each connect their
	// own frame_pre_draw handler, so neither depends on the other being on.
	if (!Engine::get_singleton()->has_singleton("RenderingServer")) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!signals_connected_ && boot_state().reflex_enabled) {
		rs->connect("frame_pre_draw", callable_mp(this, &LatencyUpscaling::on_frame_pre_draw));
		signals_connected_ = true;
	}
	if (!upscaler_signal_connected_ && Upscaler::get().backend() != UpscaleBackend::None) {
		rs->connect("frame_pre_draw", callable_mp(this, &LatencyUpscaling::on_upscaler_pre_draw));
		upscaler_signal_connected_ = true;
	}
}

void LatencyUpscaling::disconnect_frame_signals() {
	if (!Engine::get_singleton()->has_singleton("RenderingServer")) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (signals_connected_) {
		rs->disconnect("frame_pre_draw", callable_mp(this, &LatencyUpscaling::on_frame_pre_draw));
		signals_connected_ = false;
	}
	if (upscaler_signal_connected_) {
		rs->disconnect("frame_pre_draw", callable_mp(this, &LatencyUpscaling::on_upscaler_pre_draw));
		upscaler_signal_connected_ = false;
	}
	frame_device_.reset();
}

void LatencyUpscaling::on_upscaler_pre_draw() {
	Upscaler::get().pre_draw();
}

// The NVIDIA runtime ships with Windows exports through the editor plugin's export plugin, so an
// export made while the plugin is disabled goes without it. This check runs in every editor session
// (the extension is loaded whether or not the plugin is enabled) and warns at export time. It needs
// no editor bindings: EditorPlugin::add_export_plugin only forwards to the editor's exporter, so a
// short-lived EditorPlugin instance outside the scene tree is enough to reach it. The exporter then
// owns the check and releases it with the editor; it is never removed at the extension's shutdown
// (doing so crashed the editor at exit in about one run in six: tests/run_package.py).
void LatencyUpscaling::register_export_check() {
	if (export_check_registered_ || !Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	const Ref<Resource> script = ResourceLoader::get_singleton()->load(EXPORT_CHECK_SCRIPT);
	const Variant host = ClassDBSingleton::get_singleton()->instantiate("EditorPlugin");
	Object *host_object = host;
	if (script.is_null() || host_object == nullptr) {
		log::warning("could not register the export check (%s)", script.is_null() ? "script missing" : "no EditorPlugin");
		return;
	}
	host_object->call("add_export_plugin", script->call("new"));
	host_object->call("free");
	export_check_registered_ = true;
}

void LatencyUpscaling::on_startup() {
	register_export_check();
	if (Engine::get_singleton()->has_singleton("RenderingServer")) {
		// Asked on the main thread: false means Godot renders on its own thread ("Separate" model).
		separate_render_thread_ = !RenderingServer::get_singleton()->is_on_render_thread();
	}
	takeover_callable_ = callable_mp(this, &LatencyUpscaling::run_upscaler_takeovers);
	configure_upscaler();
	connect_frame_signals();
	// What a script reads now is the baseline of the *_changed signals: nothing is emitted for it.
	signalled_dlss_serial_ = Upscaler::get().status_serial();
	signalled_reflex_status_ = get_reflex_status();
	signalled_fg_state_ = frame_generation_status_text(false);
	signalled_fg_active_ = is_frame_generation_active();
	if (boot_state().resolved.settings.overlay_enabled) {
		set_overlay_visible(true);
	}
	if (is_reflex_active() && Engine::get_singleton()->get_max_fps() > 0) {
		log::warning("Engine.max_fps is %d: Godot's limiter sleeps after the Reflex sleep and adds latency. "
					 "Use LatencyUpscaling.reflex_fps_limit (or latency_upscaling/reflex/fps_limit) instead.",
				Engine::get_singleton()->get_max_fps());
	}
}

void LatencyUpscaling::on_frame() {
	Upscaler &upscaler = Upscaler::get();
	upscaler.update();
	// Phase 3: push the Frame Generation request after the upscaler's state is current for this frame
	// (it only forwards to the backend when the request actually changed). Runs regardless of Reflex.
	update_frame_generation_request();
	if (upscaler.takeover_pending()) {
		// Behind this iteration's _draw(): the buffers Godot configured for it are taken over
		// before the next frame renders (research 2.2; see godot/upscaler.h).
		RenderingServer::get_singleton()->call_on_render_thread(takeover_callable_);
	}
	reflex_frame();
	// After the sleep and SIMULATION_START: what a script does in a handler is part of the next
	// frame's simulation, and never delays the sleep.
	emit_status_changes();
}

void LatencyUpscaling::reflex_frame() {
	// The device of this frame: fetched once here and used until the next iteration's on_frame().
	frame_device_ = active_reflex_device();
	reflex::ReflexDevice *device = frame_device_.get();
	if (device == nullptr) {
		// No Reflex device (not an NVIDIA GPU, a driver without VK_NV_low_latency2, no window
		// swapchain yet): the frame-rate limit still holds, as a plain wait, wherever the addon is
		// allowed to act on this process (not with general/enabled off, not in the editor unless
		// enable_in_editor), so a game can rely on reflex_fps_limit in place of Engine.max_fps.
		if (fps_interval_us_ != 0 && boot_state().reflex_enabled) {
			wait_out_frame_limit(false);
		}
		return;
	}
	reflex::FrameSequencer &sequencer = device->sequencer();
	if (drawn_frame_id_ != 0) {
		if (separate_render_thread_) {
			// Queued behind this iteration's _draw() on the render thread. frame_post_draw cannot be
			// used: with a separate render thread it is deferred and may arrive during the next
			// frame's draw.
			RenderingServer::get_singleton()->call_on_render_thread(
					callable_mp(this, &LatencyUpscaling::on_render_frame_end).bind(drawn_frame_id_));
		} else {
			// The render thread is this thread and the draw (with its present) is over: what
			// call_on_render_thread would call at once, without the Callable.
			sequencer.render_end(static_cast<uint64_t>(drawn_frame_id_));
		}
		drawn_frame_id_ = 0;
	}
	sequencer.close_open_simulation(); // a frame that never drew: close it before sleeping
	const bool slept = device->sleep();
	if (fps_interval_us_ != 0) {
		// The frame-rate limit lives in the Reflex sleep. In a frame where that sleep did not run (a
		// minimised window presents nothing, the sleep is suspended or disabled, the swapchain has no
		// latency mode) the main loop would run uncapped, so the rest of the interval is waited here.
		wait_out_frame_limit(slept);
	}
	sequencer.begin_simulation();
}

// Waits until the previous frame's start plus the limit's interval, unless the Reflex sleep ran
// (nothing is ever added to a sleep that did run: reflex/frame_limiter.h).
void LatencyUpscaling::wait_out_frame_limit(bool reflex_slept) {
	const reflex::FallbackLimit limit = reflex::fallback_frame_limit(reflex_slept, fps_interval_us_, frame_start_us_, steady_now_us());
	if (limit.wait_us > 0) {
		OS::get_singleton()->delay_usec(static_cast<int32_t>(limit.wait_us));
	}
	frame_start_us_ = limit.frame_start_us;
}

void LatencyUpscaling::on_frame_pre_draw() {
	if (!frame_device_) {
		frame_device_ = active_reflex_device(); // before the first on_frame(), or no device yet
	}
	reflex::ReflexDevice *device = frame_device_.get();
	if (device == nullptr) {
		return;
	}
	reflex::FrameSequencer &sequencer = device->sequencer();
	if (flash_marker_) {
		// NVIDIA: send the flash marker for left clicks; the driver decides whether to show the
		// Reflex Flash Indicator. Sampled here, inside the simulation of the frame.
		const bool down = Input::get_singleton()->is_mouse_button_pressed(MOUSE_BUTTON_LEFT);
		if (down && !left_button_was_down_) {
			sequencer.request_flash();
		}
		left_button_was_down_ = down;
	}
	const uint64_t frame_id = sequencer.end_simulation();
	if (frame_id != 0) {
		drawn_frame_id_ = static_cast<int64_t>(frame_id);
		if (separate_render_thread_) {
			// Runs on the render thread right before this frame's _draw(), which was not queued yet.
			RenderingServer::get_singleton()->call_on_render_thread(
					callable_mp(this, &LatencyUpscaling::on_render_frame_begin).bind(drawn_frame_id_));
		} else {
			// The render thread is this thread, and _draw() follows this signal: RENDERSUBMIT_START now.
			sequencer.render_begin(frame_id);
		}
	}
}

// Render thread, separate thread model only (in the default model the callers above call the
// sequencer directly).
void LatencyUpscaling::on_render_frame_begin(int64_t frame_id) {
	std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device();
	if (!device) {
		return;
	}
	device->sequencer().render_begin(static_cast<uint64_t>(frame_id));
}

void LatencyUpscaling::on_render_frame_end(int64_t frame_id) {
	std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device();
	if (!device) {
		return;
	}
	device->sequencer().render_end(static_cast<uint64_t>(frame_id));
}

// The *_changed signals. The DLSS status and the render size are compared every frame (three
// integers); the Reflex and Frame Generation status texts every SLOW_STATUS_POLL_FRAMES frames, or
// in this iteration when a setter zeroed slow_poll_countdown_ (it changed something they depend on).
void LatencyUpscaling::emit_status_changes() {
	const Upscaler &upscaler = Upscaler::get();
	Vector2i render, target;
	upscaler.sizes(render, target);
	const uint64_t serial = upscaler.status_serial();
	const bool sizes_changed = render != signalled_render_size_ || target != signalled_target_size_;
	if (serial != signalled_dlss_serial_ || sizes_changed) {
		signalled_dlss_serial_ = serial;
		signalled_render_size_ = render;
		signalled_target_size_ = target;
		emit_signal("dlss_status_changed", is_dlss_active(), get_dlss_status());
		if (sizes_changed) {
			emit_signal("render_size_changed", render, target);
		}
	}
	if (--slow_poll_countdown_ > 0) {
		return;
	}
	slow_poll_countdown_ = SLOW_STATUS_POLL_FRAMES;
	const String reflex_status = get_reflex_status();
	if (reflex_status != signalled_reflex_status_) {
		signalled_reflex_status_ = reflex_status;
		emit_signal("reflex_status_changed", reflex_status);
	}
	const bool fg_active = is_frame_generation_active();
	const String fg_state = frame_generation_status_text(false);
	if (fg_active != signalled_fg_active_ || fg_state != signalled_fg_state_) {
		signalled_fg_active_ = fg_active;
		signalled_fg_state_ = fg_state;
		emit_signal("frame_generation_status_changed", fg_active, get_frame_generation_status());
	}
}

// ---------------------------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------
// Upscaling (Phase 2)
// ---------------------------------------------------------------------------------------------

void LatencyUpscaling::configure_upscaler() {
	const BootState &boot = boot_state();
	const Settings &s = boot.resolved.settings;
	UpscaleBackend backend = UpscaleBackend::None;
	std::string reason;
	// The upscaler takes over the FSR2 slot of Godot's render buffers, which only the Forward+ renderer
	// has: in the Mobile renderer Godot falls back to bilinear scaling (renderer_viewport.cpp) and
	// nothing would ever be upscaled.
	RenderingServer *rs = RenderingServer::get_singleton();
	const String method = rs != nullptr ? rs->get_current_rendering_method() : String();
	const bool forward_plus = method == "forward_plus";
	if (boot.editor) {
		reason = "not in the editor (games started from it use it)";
	} else if (!boot.hook_installed) {
		reason = boot.hook_reason;
	} else if (method == "mobile") {
		reason = DLSS_NEEDS_FORWARD_PLUS;
	} else {
		// (Headless, Compatibility, D3D12: the DLSS feature's own reason says so.)
		const dlss::DlssDeviceStatus dlss_status = dlss::DlssFeature::get().status();
		if (dlss_status.available && forward_plus) {
			backend = UpscaleBackend::Dlss;
		} else if (dlss_status.available) {
			reason = DLSS_NEEDS_FORWARD_PLUS;
		} else {
			reason = dlss_status.reason.empty() ? std::string("DLSS is not available in this run") : dlss_status.reason;
		}
	}
#ifdef DEBUG_ENABLED
	if ((boot.test_upscaler == "reference" || boot.test_upscaler == "native") && !boot.editor && forward_plus) {
		backend = UpscaleBackend::Reference; // test backend (tests/upscaler_tests.gd)
		reason.clear();
	}
	const bool native = boot.test_upscaler == "native" && !boot.editor;
#else
	const bool native = false;
#endif
	Upscaler::get().configure(backend, reason, s.dlss_quality, s.dlss_preset, s.dlss_enabled, native);
	Upscaler::get().set_cut_thresholds(upscale::CutThresholds{ s.dlss_cut_angle_degrees, s.dlss_cut_distance });
}

void LatencyUpscaling::run_upscaler_takeovers() {
	Upscaler::get().run_takeovers();
}

void LatencyUpscaling::release_upscaler() {
	Upscaler::get().release_gpu_resources();
}

void LatencyUpscaling::on_shutdown() {
	frame_device_.reset();
	Upscaler::get().shutdown();
	if (Engine::get_singleton()->has_singleton("RenderingServer")) {
		RenderingServer *rs = RenderingServer::get_singleton();
		rs->call_on_render_thread(callable_mp(this, &LatencyUpscaling::release_upscaler));
		rs->force_sync();
	}
}

bool LatencyUpscaling::is_dlss_supported() const {
	return Upscaler::get().backend() == UpscaleBackend::Dlss;
}

bool LatencyUpscaling::is_dlss_active() const {
	return is_dlss_supported() && Upscaler::get().is_active();
}

String LatencyUpscaling::get_dlss_status() const {
	const Upscaler &u = Upscaler::get();
	if (u.backend() == UpscaleBackend::None) {
		return String::utf8(("unavailable: " + u.reason()).c_str());
	}
	// "active" only while frames are really being upscaled; otherwise the reason (never empty): no 3D
	// camera in the main viewport, starting, disabled, Auto below 1920x1080, a failure.
	Vector2i render, target;
	if (!u.sizes(render, target)) {
		return String::utf8(("off: " + u.reason()).c_str());
	}
	return vformat("active (%s%s, %dx%d -> %dx%d)", upscale::quality_name(u.resolved_quality()),
			u.backend() == UpscaleBackend::Dlss ? String() : String(", ") + upscale_backend_name(u.backend()) + " backend",
			render.x, render.y, target.x, target.y);
}

Vector2i LatencyUpscaling::get_render_size() const {
	Vector2i render, target;
	Upscaler::get().sizes(render, target);
	return render;
}

Vector2i LatencyUpscaling::get_target_size() const {
	Vector2i render, target;
	Upscaler::get().sizes(render, target);
	return target;
}

double LatencyUpscaling::get_render_scale() const {
	Vector2i render, target;
	if (!Upscaler::get().sizes(render, target) || target.x <= 0) {
		return 1.0;
	}
	return static_cast<double>(render.x) / static_cast<double>(target.x);
}

Vector2i LatencyUpscaling::get_dlss_render_size(DlssQuality quality, const Vector2i &target_size) const {
	ERR_FAIL_COND_V_MSG(quality < DLSS_QUALITY_AUTO || quality > DLSS_QUALITY_ULTRA_PERFORMANCE, Vector2i(),
			"DLSS quality must be one of the DLSS_QUALITY_* constants.");
	ERR_FAIL_COND_V_MSG(target_size.x <= 0 || target_size.y <= 0, Vector2i(), "The target size must be positive.");
	const upscale::Size render = upscale::render_size_for(
			upscale::Size{ static_cast<uint32_t>(target_size.x), static_cast<uint32_t>(target_size.y) },
			static_cast<upscale::Quality>(quality));
	return Vector2i(static_cast<int>(render.width), static_cast<int>(render.height));
}

void LatencyUpscaling::set_dlss_enabled(bool enabled) {
	Upscaler::get().set_enabled(enabled);
}

bool LatencyUpscaling::is_dlss_enabled() const {
	return Upscaler::get().is_enabled();
}

void LatencyUpscaling::set_dlss_quality(DlssQuality quality) {
	ERR_FAIL_COND_MSG(quality < DLSS_QUALITY_AUTO || quality > DLSS_QUALITY_ULTRA_PERFORMANCE,
			"DLSS quality must be one of the DLSS_QUALITY_* constants.");
	Upscaler::get().set_quality(static_cast<upscale::Quality>(quality));
}

LatencyUpscaling::DlssQuality LatencyUpscaling::get_dlss_quality() const {
	return static_cast<DlssQuality>(Upscaler::get().quality());
}

void LatencyUpscaling::set_dlss_preset(DlssPreset preset) {
	ERR_FAIL_COND_MSG(preset < DLSS_PRESET_DEFAULT || preset > DLSS_PRESET_M, "DLSS preset must be one of the DLSS_PRESET_* constants.");
	Upscaler::get().set_preset(static_cast<upscale::Preset>(preset));
}

LatencyUpscaling::DlssPreset LatencyUpscaling::get_dlss_preset() const {
	return static_cast<DlssPreset>(Upscaler::get().preset());
}

void LatencyUpscaling::reset_dlss_history() {
	Upscaler::get().reset_history();
}

// ---------------------------------------------------------------------------------------------
// Frame Generation (Phase 3). dlss::FgFeature reports the hardware capability and whether this run
// prepared it at startup; Frame Generation is driven only on a GeForce RTX 40 series+ with the NVIDIA
// runtime, when frame_generation is On, DLSS Super Resolution / DLAA is really upscaling frames (Frame
// Generation rides on its compositor + tagging path), VSync is off and Godot renders on the main
// thread. The request is pushed to the DLSS backend (Streamline), which drives it on its viewport;
// nothing of this runs with Frame Generation off (the default). Without the game's HUD-less and UI
// images the UI ghosts on generated frames (docs/PHASE3_FG.md).
// ---------------------------------------------------------------------------------------------

bool LatencyUpscaling::is_frame_generation_supported() const {
	return dlss::FgFeature::get().status().supported;
}

bool LatencyUpscaling::frame_generation_vsync_on() const {
	Object *ds = Engine::get_singleton()->get_singleton("DisplayServer");
	if (ds == nullptr) {
		return false; // headless: Frame Generation is ruled out by the other gates, not VSync
	}
	// VSYNC_DISABLED is 0; Frame Generation on Vulkan needs the present not to block (VSync off).
	return static_cast<int>(ds->call("window_get_vsync_mode", 0)) != 0;
}

bool LatencyUpscaling::is_frame_generation_active() const {
	dlss::UpscalerProvider::FrameGenerationRuntime runtime;
	return Upscaler::get().frame_generation_runtime(runtime) && runtime.active;
}

bool LatencyUpscaling::is_frame_generation_recomposing() const {
	dlss::UpscalerProvider::FrameGenerationRuntime runtime;
	return Upscaler::get().frame_generation_runtime(runtime) && runtime.recomposition_engaged;
}

String LatencyUpscaling::get_frame_generation_status() const {
	return frame_generation_status_text(true);
}

String LatencyUpscaling::frame_generation_status_text(bool with_counters) const {
	const dlss::FgStatus s = dlss::FgFeature::get().status();
	const bool mode_on = fg_mode_ == FRAME_GENERATION_ON;
	const bool sr_active = Upscaler::get().backend() == UpscaleBackend::Dlss && Upscaler::get().is_active();
	const bool vsync_on = s.available && mode_on && frame_generation_vsync_on(); // only asked when it can matter
	switch (dlss::fg_availability(s.available, mode_on, sr_active, vsync_on, separate_render_thread_)) {
		case dlss::FgAvailability::Unavailable:
			return String("unavailable: ") +
					(s.reason.empty() ? String("Frame Generation is not available in this run") : String::utf8(s.reason.c_str()));
		case dlss::FgAvailability::Off:
			return "off: Frame Generation is off (set frame_generation to On)";
		case dlss::FgAvailability::NeedsDefaultThreadModel:
			return "unavailable: Frame Generation needs the default render thread model";
		case dlss::FgAvailability::NeedsUpscaler:
			return "off: needs a DLSS or DLAA upscaler (Frame Generation runs on the Super Resolution path)";
		case dlss::FgAvailability::NeedsVSyncOff:
			return "unavailable: Frame Generation needs VSync off";
		case dlss::FgAvailability::Driving: {
			dlss::UpscalerProvider::FrameGenerationRuntime rt;
			const bool have = Upscaler::get().frame_generation_runtime(rt);
			if (have && rt.active) {
				// The UI path: "UI recomposed" when DLSS-G recomposes the HUD cleanly this frame, else
				// "present-only" (the UI ghosts on generated frames because no clean layers engaged).
				return vformat("active (%dx, %dx%d -> %d presented, %s)", static_cast<int>(rt.num_frames_to_generate) + 1,
						static_cast<int>(rt.render_width), static_cast<int>(rt.render_height),
						with_counters ? static_cast<int>(rt.num_frames_presented) : 0,
						rt.recomposition_engaged ? "UI recomposed" : "present-only");
			}
			if (have && !rt.status.empty()) {
				return String("off: ") + String::utf8(rt.status.c_str());
			}
			return "on (starting Frame Generation)";
		}
	}
	return "off";
}

// Recomputes whether Frame Generation should be driven (and with how many generated frames) and
// pushes it to the DLSS backend, only when it changed. Called every frame and on a settings change.
void LatencyUpscaling::update_frame_generation_request() {
	if (fg_mode_ == FRAME_GENERATION_OFF && !fg_request_on_) {
		return; // the common case (Frame Generation off, nothing driven): no per-frame work at all
	}
	const dlss::FgStatus s = dlss::FgFeature::get().status();
	const bool mode_on = fg_mode_ == FRAME_GENERATION_ON;
	// "DLSS is upscaling frames right now", not "DLSS is enabled": in a menu without a 3D camera no
	// evaluation runs, and NVIDIA requires Frame Generation off there.
	const bool sr_active = Upscaler::get().backend() == UpscaleBackend::Dlss && Upscaler::get().is_active();
	const bool vsync_on = s.available && mode_on && frame_generation_vsync_on();
	const bool on = dlss::fg_availability(s.available, mode_on, sr_active, vsync_on, separate_render_thread_) ==
			dlss::FgAvailability::Driving;
	const uint32_t max_frames = s.max_multiplier > 1 ? static_cast<uint32_t>(s.max_multiplier) - 1 : 0;
	const uint32_t num_frames = dlss::fg_num_frames_to_generate(mfg_multiplier_, max_frames);
	if (on != fg_request_on_ || num_frames != fg_request_frames_) {
		const bool lowered = fg_request_on_ && !on;
		const bool raised = on && !fg_request_on_;
		fg_request_on_ = on;
		fg_request_frames_ = num_frames;
		if (raised) {
			// Before Frame Generation is switched on: DLSS-G requires Reflex, so from here on the
			// Streamline Reflex device applies mode Off as On.
			reflex::ReflexFeature::get().set_frame_generation_requested(true);
		}
		Upscaler::get().set_frame_generation(on, num_frames);
		if (lowered) {
			// Frame Generation's options only reach Streamline from inside the DLSS evaluation. When the
			// request is lowered because that evaluation stopped, nothing would switch it off: send the
			// "off" once on the render thread (a no-op if an evaluation got there first).
			RenderingServer::get_singleton()->call_on_render_thread(callable_mp(this, &LatencyUpscaling::flush_frame_generation_off));
			// Frame Generation is off again: the player's Reflex mode counts, Off included.
			reflex::ReflexFeature::get().set_frame_generation_requested(false);
		}
	}
}

void LatencyUpscaling::flush_frame_generation_off() {
	Upscaler::get().flush_frame_generation_off();
}

void LatencyUpscaling::set_frame_generation_mode(FrameGenerationMode mode) {
	ERR_FAIL_COND_MSG(mode < FRAME_GENERATION_OFF || mode > FRAME_GENERATION_ON,
			"Frame Generation mode must be FRAME_GENERATION_OFF or FRAME_GENERATION_ON.");
	fg_mode_ = mode;
	update_frame_generation_request();
	slow_poll_countdown_ = 0; // frame_generation_status_changed at the end of this iteration
}

LatencyUpscaling::FrameGenerationMode LatencyUpscaling::get_frame_generation_mode() const {
	return fg_mode_;
}

void LatencyUpscaling::set_mfg_multiplier(int multiplier) {
	ERR_FAIL_COND_MSG(!is_valid_mfg_multiplier(multiplier), "Multi Frame Generation multiplier must be 0 (Auto), 2, 3 or 4.");
	mfg_multiplier_ = multiplier;
	update_frame_generation_request();
	slow_poll_countdown_ = 0;
}

int LatencyUpscaling::get_mfg_multiplier() const {
	return mfg_multiplier_;
}

int LatencyUpscaling::get_max_frame_generation_multiplier() const {
	return dlss::FgFeature::get().status().max_multiplier;
}

void LatencyUpscaling::set_hudless_source(const godot::RID &texture) {
	Upscaler::get().set_hudless_source(texture);
}

void LatencyUpscaling::set_ui_layer(const godot::RID &texture) {
	Upscaler::get().set_ui_layer(texture);
}

#ifdef DEBUG_ENABLED
void LatencyUpscaling::_set_upscaler_test_conventions(double jitter_x, double jitter_y, double motion) {
	Upscaler::get().set_test_conventions(static_cast<float>(jitter_x), static_cast<float>(jitter_y), static_cast<float>(motion));
}

void LatencyUpscaling::_reset_upscaler_history(int phase) {
	Upscaler::get().request_history_reset(phase);
}

void LatencyUpscaling::_request_upscaler_readbacks(int frames) {
	Upscaler::get().request_readbacks(frames);
}

void LatencyUpscaling::_set_upscaler_test_native_mode(int mode) {
	Upscaler::get().set_test_native_mode(mode);
}

void LatencyUpscaling::_set_upscaler_test_velocity_fill(int mode) {
	Upscaler::get().set_test_velocity_fill(mode);
}

void LatencyUpscaling::_set_upscaler_test_cut_thresholds(double angle_degrees, double distance) {
	Upscaler::get().set_cut_thresholds(upscale::CutThresholds{ angle_degrees, distance });
}
#endif

String LatencyUpscaling::get_version() const {
	return LU_VERSION;
}

void LatencyUpscaling::apply_sleep_mode() {
	reflex::SleepMode mode;
	mode.mode = static_cast<lu::ReflexMode>(mode_);
	fps_interval_us_ = fps_limit_to_interval_us(fps_limit_);
	mode.minimum_interval_us = fps_interval_us_;
	reflex::ReflexFeature::get().set_sleep_mode(mode);
}

void LatencyUpscaling::set_reflex_mode(ReflexMode mode) {
	ERR_FAIL_COND_MSG(mode < REFLEX_MODE_OFF || mode > REFLEX_MODE_ON_BOOST, "Reflex mode must be REFLEX_MODE_OFF, REFLEX_MODE_ON or REFLEX_MODE_ON_BOOST.");
	mode_ = mode;
	apply_sleep_mode();
}

LatencyUpscaling::ReflexMode LatencyUpscaling::get_reflex_mode() const {
	return mode_;
}

void LatencyUpscaling::set_reflex_fps_limit(double fps) {
	// The property offers the range from 0: a value between 0 and the minimum means "as low as it
	// goes" and is raised to it; anything else outside the range is an error.
	bool raised = false;
	const double limit = raise_fps_limit_to_minimum(fps, &raised);
	ERR_FAIL_COND_MSG(!is_valid_fps_limit(limit), vformat("Reflex frame-rate limit must be 0 (none) or between %d and %d.",
														   static_cast<int>(MIN_FPS_LIMIT), static_cast<int>(MAX_FPS_LIMIT)));
	if (raised) {
		WARN_PRINT_ONCE(vformat("LatencyUpscaling.reflex_fps_limit: values between 0 and %d are raised to %d, the lowest frame-rate limit.",
				static_cast<int>(MIN_FPS_LIMIT), static_cast<int>(MIN_FPS_LIMIT)));
	}
	fps_limit_ = limit;
	frame_start_us_ = 0; // the fallback limiter starts afresh with the new interval
	apply_sleep_mode();
}

double LatencyUpscaling::get_reflex_fps_limit() const {
	return fps_limit_;
}

bool LatencyUpscaling::is_reflex_supported() const {
	return reflex::ReflexFeature::get().status().supported;
}

bool LatencyUpscaling::is_reflex_active() const {
	return reflex::ReflexFeature::get().status().active;
}

String LatencyUpscaling::get_reflex_status() const {
	const reflex::ReflexFeature::Status s = reflex::ReflexFeature::get().status();
	if (s.active) {
		return s.reason.empty() ? String("active") : String("active (") + String::utf8(s.reason.c_str()) + ")";
	}
	return String("unavailable: ") + String::utf8(s.reason.c_str());
}

void LatencyUpscaling::trigger_flash() {
	if (std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device()) {
		device->sequencer().request_flash();
	}
}

Dictionary LatencyUpscaling::get_status() const {
	const BootState &boot = boot_state();
	const vk::LayerSnapshot layer = vk::snapshot();
	RenderingServer *rs = RenderingServer::get_singleton();
	const String driver = rs != nullptr ? rs->get_current_rendering_driver_name() : String();
	const String method = rs != nullptr ? rs->get_current_rendering_method() : String();
	String display;
	if (Object *ds = Engine::get_singleton()->get_singleton("DisplayServer")) {
		display = ds->call("get_name");
	}

	Dictionary d;
	d["version"] = LU_VERSION;
	d["godot_version"] = String::utf8(boot.godot_version.c_str());
	d["editor"] = boot.editor;

	// Why the layer is (not) in front of the loader, most specific reason first.
	String hook_reason;
	if (!boot.hook_installed) {
		hook_reason = String::utf8(boot.hook_reason.c_str());
	} else if (!layer.loader_intercepted) {
		if (display == "headless") {
			hook_reason = "headless display server: no Vulkan device";
		} else {
			hook_reason = vformat("the Vulkan loader was never requested (rendering driver '%s', method '%s'); the addon needs the Vulkan driver", driver, method);
		}
	} else if (!layer.loader_problem.empty()) {
		hook_reason = String::utf8(layer.loader_problem.c_str());
	} else if (layer.devices_created == 0) {
		// The layer's own note says why it saw no presenting device, when it knows.
		hook_reason = layer.device_note.empty() ? String("no Vulkan device has been created") : String::utf8(layer.device_note.c_str());
	}
	Dictionary hook;
	hook["installed"] = boot.hook_installed;
	hook["active"] = hook_reason.is_empty();
	hook["reason"] = hook_reason;
	hook["patched_imports"] = to_packed(boot.patched_imports);
	d["hook"] = hook;

	Dictionary vulkan;
	vulkan["loader_intercepted"] = layer.loader_intercepted;
	vulkan["instances_created"] = layer.instances_created;
	vulkan["instance_layers"] = to_packed(layer.instance_layers);
	vulkan["devices_created"] = layer.devices_created;
	vulkan["local_devices_created"] = layer.local_devices_created;
	vulkan["device_handle"] = static_cast<int64_t>(layer.device_handle);
	vulkan["gpu"] = String::utf8(layer.gpu_name.c_str());
	vulkan["vendor_id"] = static_cast<int64_t>(layer.vendor_id);
	vulkan["driver_version"] = layer.devices_created > 0 ? driver_version_string(layer.vendor_id, layer.driver_version) : String();
	vulkan["api_version"] = layer.devices_created > 0 ? vk_version_string(layer.api_version) : String();
	vulkan["device_extensions"] = to_packed(layer.device_extensions);
	vulkan["added_device_extensions"] = to_packed(layer.added_device_extensions);
	vulkan["note"] = String::utf8(layer.device_note.c_str());
	vulkan["loader_override"] = String::utf8(layer.loader_override.c_str()); // "sl.interposer.dll" with DLSS
	vulkan["loader_override_active"] = layer.loader_override_active;
	vulkan["loader_override_problem"] = String::utf8(layer.loader_override_problem.c_str());
	d["vulkan"] = vulkan;

	const reflex::ReflexFeature::Status rs_status = reflex::ReflexFeature::get().status();
	Dictionary reflex_info;
	reflex_info["requested"] = rs_status.requested;
	reflex_info["supported"] = rs_status.supported;
	reflex_info["active"] = rs_status.active;
	reflex_info["reason"] = String::utf8(rs_status.reason.c_str());
	reflex_info["mode"] = static_cast<int>(mode_);
	reflex_info["fps_limit"] = fps_limit_;
	if (std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device()) {
		const reflex::DeviceState st = device->state();
		reflex_info["sleep_enabled"] = st.sleep_enabled;
		reflex_info["sleep_mode_error"] = String::utf8(st.sleep_mode_error.c_str());
		// The mode the device was asked for, and whether Off is applied as On because Frame Generation
		// requires Reflex (Streamline backend only).
		reflex_info["requested_mode"] = static_cast<int>(st.requested_mode);
		reflex_info["mode_raised_for_frame_generation"] = st.mode_raised_for_frame_generation;
		Dictionary counters;
		for (size_t i = 0; i < reflex::MARKER_COUNT; ++i) {
			counters[reflex::marker_name(static_cast<reflex::Marker>(i))] = static_cast<int64_t>(st.counters.markers[i]);
		}
		counters["sleeps"] = static_cast<int64_t>(st.counters.sleeps);
		counters["sleeps_skipped"] = static_cast<int64_t>(st.counters.sleeps_skipped);
		counters["sleep_timeouts"] = static_cast<int64_t>(st.counters.sleep_timeouts);
		counters["presents_stamped"] = static_cast<int64_t>(st.counters.presents_stamped);
		counters["submits_tagged"] = static_cast<int64_t>(st.counters.submits_tagged);
		counters["swapchains_with_latency_mode"] = static_cast<int64_t>(st.counters.swapchains_with_latency_mode);
		counters["other_swapchains"] = static_cast<int64_t>(st.counters.other_swapchains);
		counters["present_lock_waits_over_1ms"] = static_cast<int64_t>(st.counters.present_lock_waits_over_1ms);
		counters["present_lock_wait_max_us"] = static_cast<int64_t>(st.counters.present_lock_wait_max_us);
		counters["latency_sleep_call_max_us"] = static_cast<int64_t>(st.counters.latency_sleep_call_max_us);
		reflex_info["counters"] = counters;
	}
	d["reflex"] = reflex_info;

	Dictionary rendering;
	rendering["driver"] = driver;
	rendering["method"] = method;
	rendering["display_server"] = display;
	d["rendering"] = rendering;

	Dictionary settings;
	const Settings &s = boot.resolved.settings;
	auto source = [&](const char *key) {
		const auto it = boot.resolved.source_of.find(key);
		return String::utf8(it != boot.resolved.source_of.end() ? it->second.c_str() : "built-in default");
	};
	auto entry = [&](const char *key, const Variant &value) {
		Dictionary e;
		e["value"] = value;
		e["source"] = source(key);
		settings[key] = e;
	};
	entry(keys::ENABLED, s.enabled);
	entry(keys::ENABLE_IN_EDITOR, s.enable_in_editor);
	entry(keys::REFLEX_MODE, static_cast<int>(s.reflex_mode));
	entry(keys::REFLEX_FPS_LIMIT, s.reflex_fps_limit);
	entry(keys::REFLEX_FLASH_INDICATOR, s.reflex_flash_indicator);
	entry(keys::OVERLAY_ENABLED, s.overlay_enabled);
	entry(keys::DLSS_ENABLED, s.dlss_enabled);
	entry(keys::DLSS_QUALITY, static_cast<int>(s.dlss_quality));
	entry(keys::DLSS_PRESET, static_cast<int>(s.dlss_preset));
	entry(keys::DLSS_CUT_ANGLE, s.dlss_cut_angle_degrees);
	entry(keys::DLSS_CUT_DISTANCE, s.dlss_cut_distance);
	entry(keys::FG_ENABLED, s.fg_enabled);
	entry(keys::FG_MODE, static_cast<int>(s.fg_mode));
	entry(keys::FG_MULTIPLIER, s.fg_multiplier);
	d["settings"] = settings;
	Dictionary upscaling = Upscaler::get().status();
	Dictionary dlss;
	const dlss::DlssDeviceStatus dlss_status = dlss::DlssFeature::get().status();
	dlss["device_checked"] = dlss_status.device_seen;
	dlss["available"] = dlss_status.available;
	dlss["reason"] = String::utf8(dlss_status.reason.c_str());
	dlss["tensor_core_hint"] = dlss_status.tensor_core_hint;
	dlss["runtime_dir"] = String::utf8(boot.dlss_runtime_dir.c_str());
	PackedStringArray runtime_missing;
	for (const std::string &name : boot.dlss_runtime_missing) {
		runtime_missing.push_back(String::utf8(name.c_str()));
	}
	dlss["runtime_missing"] = runtime_missing;
	// Why the NVIDIA runtime was not loaded, even where the GPU check already rules DLSS out (e.g. an
	// interposer without NVIDIA's signature).
	dlss["runtime_reason"] = String::utf8(boot.dlss_runtime_reason.c_str());
	dlss["project_id"] = String::utf8(boot.dlss_project_id.c_str());
	dlss["project_id_source"] = String::utf8(boot.dlss_project_id_source.c_str());
	upscaling["dlss"] = dlss;
	// Frame Generation (Phase 3). supported: the hardware could run it; permitted / available: this
	// run prepared it at startup (the settings, the NVIDIA runtime's files, DLSS, Forward+), with the
	// reason when not; mode / multiplier are the live settings; max_multiplier is the hardware's
	// ceiling; gpu_architecture and driver_version are what the startup probe classified.
	Dictionary fg;
	const dlss::FgStatus fg_status = dlss::FgFeature::get().status();
	const dlss::FgCaps fg_caps = dlss::FgFeature::get().caps();
	fg["supported"] = fg_status.supported;
	fg["permitted"] = boot.fg_permitted;
	fg["available"] = fg_status.available;
	fg["reason"] = String::utf8(boot.fg_reason.c_str());
	fg["gpu_architecture"] = dlss::nv_architecture_name(fg_caps.architecture);
	fg["driver_version"] = fg_caps.probed && fg_caps.vendor_id == 0x10DE ?
			vformat("%d.%02d", static_cast<int>(fg_caps.driver_major), static_cast<int>(fg_caps.driver_minor)) :
			String();
	fg["active"] = is_frame_generation_active();
	fg["mode"] = static_cast<int>(fg_mode_);
	fg["multiplier"] = mfg_multiplier_;
	fg["max_multiplier"] = fg_status.max_multiplier;
	fg["status"] = get_frame_generation_status();
	// Milestone H6 HUD-less recomposition, measured in-engine (the authoritative signal for the RTX
	// verifier: no desktop/swapchain grab needed). The keys always exist; they are false on any GPU
	// where Frame Generation is not driving. recomposition_engaged true means DLSS-G is recomposing a
	// clean UI this frame; ui_layers_provided / hudless_source_valid / ui_layer_valid pinpoint why not.
	fg["recomposition_engaged"] = false;
	fg["ui_layers_provided"] = false;
	fg["hudless_source_valid"] = false;
	fg["ui_layer_valid"] = false;
	dlss::UpscalerProvider::FrameGenerationRuntime fg_runtime;
	if (Upscaler::get().frame_generation_runtime(fg_runtime)) {
		fg["num_frames_to_generate"] = static_cast<int>(fg_runtime.num_frames_to_generate);
		fg["num_frames_presented"] = static_cast<int>(fg_runtime.num_frames_presented);
		fg["recomposition_engaged"] = fg_runtime.recomposition_engaged;
		fg["ui_layers_provided"] = fg_runtime.ui_layers_provided;
		fg["hudless_source_valid"] = fg_runtime.hudless_source_valid;
		fg["ui_layer_valid"] = fg_runtime.ui_layer_valid;
	}
	upscaling["frame_generation"] = fg;
	d["upscaling"] = upscaling;
	d["warnings"] = to_packed(boot.resolved.warnings);
	return d;
}

Dictionary LatencyUpscaling::get_latency_stats() const {
	Dictionary d;
	std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device();
	const reflex::LatencyStats stats = reflex::compute_latency_stats(device ? device->latency_reports() : std::vector<reflex::FrameReport>());
	d["frames"] = stats.frames;
	d["latest_present_id"] = static_cast<int64_t>(stats.latest_present_id);
	d["sim_start_to_gpu_end_ms"] = stats.sim_start_to_gpu_end_ms;
	d["input_sample_to_gpu_end_ms"] = stats.input_sample_to_gpu_end_ms;
	d["render_submit_start_to_gpu_end_ms"] = stats.render_submit_start_to_gpu_end_ms;
	d["simulation_ms"] = stats.simulation_ms;
	d["render_submit_ms"] = stats.render_submit_ms;
	d["present_ms"] = stats.present_ms;
	d["driver_ms"] = stats.driver_ms;
	d["os_render_queue_ms"] = stats.os_render_queue_ms;
	d["gpu_render_ms"] = stats.gpu_render_ms;
	d["frame_interval_ms"] = stats.frame_interval_ms;
	d["gpu_frame_interval_ms"] = stats.gpu_frame_interval_ms;
	d["frame_interval_pairs"] = stats.frame_interval_pairs; // consecutive-ID report pairs the two intervals average
	// The headline number's distribution over the same frames as its mean, and the interval between
	// the present call returning and the GPU starting the frame (reflex/latency_stats.h).
	d["sim_start_to_gpu_end_median_ms"] = stats.sim_start_to_gpu_end_median_ms;
	d["sim_start_to_gpu_end_p95_ms"] = stats.sim_start_to_gpu_end_p95_ms;
	d["sim_start_to_gpu_end_max_ms"] = stats.sim_start_to_gpu_end_max_ms;
	d["present_end_to_gpu_start_ms"] = stats.present_end_to_gpu_start_ms;
	d["mode"] = static_cast<int>(mode_);
	d["fps_limit"] = fps_limit_;
	if (device) {
		const reflex::DeviceState st = device->state();
		d["reflex_sleep_ms"] = st.counters.average_sleep_ms;
		d["reflex_sleep_enabled"] = st.sleep_enabled;
		d["sleeps"] = static_cast<int64_t>(st.counters.sleeps);
		d["sleeps_skipped"] = static_cast<int64_t>(st.counters.sleeps_skipped);
		d["sleep_timeouts"] = static_cast<int64_t>(st.counters.sleep_timeouts);
	} else {
		d["reflex_sleep_ms"] = 0.0;
		d["reflex_sleep_enabled"] = false;
		d["sleeps"] = 0;
		d["sleeps_skipped"] = 0;
		d["sleep_timeouts"] = 0;
	}
	return d;
}

Array LatencyUpscaling::get_latency_reports() const {
	Array out;
	if (std::shared_ptr<reflex::ReflexDevice> device = active_reflex_device()) {
		for (const reflex::FrameReport &r : device->latency_reports()) {
			out.push_back(report_to_dictionary(r));
		}
	}
	return out;
}

bool LatencyUpscaling::is_overlay_visible() const {
	return overlay_id_ != 0 && ObjectDB::get_instance(overlay_id_) != nullptr;
}

void LatencyUpscaling::set_overlay_visible(bool visible) {
	if (Engine::get_singleton()->is_editor_hint() || visible == is_overlay_visible()) {
		return;
	}
	if (!visible) {
		ObjectDB::get_instance(overlay_id_)->call("queue_free");
		overlay_id_ = 0;
		return;
	}
	MainLoop *loop = Engine::get_singleton()->get_main_loop();
	Object *root = loop != nullptr && loop->has_method("get_root") ? static_cast<Object *>(loop->call("get_root")) : nullptr;
	ERR_FAIL_NULL_MSG(root, "The latency overlay needs a SceneTree main loop.");
	Ref<Resource> script = ResourceLoader::get_singleton()->load(OVERLAY_SCRIPT);
	ERR_FAIL_COND_MSG(script.is_null(), vformat("Could not load %s.", OVERLAY_SCRIPT));
	Object *overlay = script->call("new");
	ERR_FAIL_NULL_MSG(overlay, "Could not instantiate the latency overlay.");
	overlay->set("name", OVERLAY_NODE_NAME);
	root->call_deferred("add_child", overlay);
	overlay_id_ = overlay->get_instance_id();
}

void LatencyUpscaling::register_project_settings() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const Settings &defaults = boot_state().addon_defaults;
	struct Definition {
		const char *key;
		Variant value;
		PropertyHint hint;
		const char *hint_string;
		bool restart;
	};
	const Definition definitions[] = {
		{ keys::ENABLED, defaults.enabled, PROPERTY_HINT_NONE, "", true },
		{ keys::ENABLE_IN_EDITOR, defaults.enable_in_editor, PROPERTY_HINT_NONE, "", true },
		{ keys::REFLEX_MODE, static_cast<int>(defaults.reflex_mode), PROPERTY_HINT_ENUM, "Off,On,On + Boost", false },
		{ keys::REFLEX_FPS_LIMIT, defaults.reflex_fps_limit, PROPERTY_HINT_RANGE, "0,1000,0.1", false },
		{ keys::REFLEX_FLASH_INDICATOR, defaults.reflex_flash_indicator, PROPERTY_HINT_NONE, "", false },
		{ keys::OVERLAY_ENABLED, defaults.overlay_enabled, PROPERTY_HINT_NONE, "", false },
		{ keys::DLSS_ENABLED, defaults.dlss_enabled, PROPERTY_HINT_NONE, "", false },
		{ keys::DLSS_QUALITY, static_cast<int>(defaults.dlss_quality), PROPERTY_HINT_ENUM,
				"Auto,DLAA,Quality,Balanced,Performance,Ultra Performance", false },
		{ keys::DLSS_PRESET, static_cast<int>(defaults.dlss_preset), PROPERTY_HINT_ENUM, "Default,J,K,L,M", false },
		{ keys::DLSS_CUT_ANGLE, defaults.dlss_cut_angle_degrees, PROPERTY_HINT_RANGE, "0,180,0.1,degrees", false },
		{ keys::DLSS_CUT_DISTANCE, defaults.dlss_cut_distance, PROPERTY_HINT_RANGE, "0,1000,0.01,or_greater,suffix:m", false },
		// Frame Generation (Phase 3). fg/enabled permits it at startup (the NVIDIA runtime's Frame
		// Generation plugins are only loaded then), so it needs a restart; the mode and multiplier are
		// run-time values, but the mode must not be Off at startup either (core/settings.h fg_permitted).
		{ keys::FG_ENABLED, defaults.fg_enabled, PROPERTY_HINT_NONE, "", true },
		{ keys::FG_MODE, static_cast<int>(defaults.fg_mode), PROPERTY_HINT_ENUM, "Off,On", false },
		{ keys::FG_MULTIPLIER, defaults.fg_multiplier, PROPERTY_HINT_ENUM, "Auto:0,2x:2,3x:3,4x:4", false },
	};
	// The project ID for NGX: a string, so not part of the numeric settings above. Empty means
	// "derived from application/config/name" (dlss/project_id.h).
	const String project_id = PROJECT_ID_SETTING;
	if (!ps->has_setting(project_id)) {
		ps->set_setting(project_id, String());
	}
	ps->set_initial_value(project_id, String());
	Dictionary id_info;
	id_info["name"] = project_id;
	id_info["type"] = Variant::STRING;
	id_info["hint"] = PROPERTY_HINT_PLACEHOLDER_TEXT;
	id_info["hint_string"] = "derived from application/config/name";
	ps->add_property_info(id_info);
	ps->set_as_basic(project_id, true);
	ps->set_restart_if_changed(project_id, true);

	for (const Definition &def : definitions) {
		const String name = String(PROJECT_SETTING_PREFIX) + def.key;
		// Like GLOBAL_DEF: a value equal to the initial value is not written to project.godot, so
		// the settings only appear there once a developer changes them.
		if (!ps->has_setting(name)) {
			ps->set_setting(name, def.value);
		}
		ps->set_initial_value(name, def.value);
		Dictionary info;
		info["name"] = name;
		info["type"] = def.value.get_type();
		info["hint"] = def.hint;
		info["hint_string"] = def.hint_string;
		ps->add_property_info(info);
		ps->set_as_basic(name, true);
		ps->set_restart_if_changed(name, def.restart);
	}
}

} // namespace lu
