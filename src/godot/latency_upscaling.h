// The LatencyUpscaling engine singleton: the GDScript API and the wiring of Reflex into Godot's frame
// loop. Registered automatically at SCENE initialisation; projects need no setup.
#pragma once

#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/core/binder_common.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/rid.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <cstdint>
#include <memory>

namespace lu {

namespace reflex {
class ReflexDevice; // reflex/reflex_device.h
}

class LatencyUpscaling : public godot::Object {
	GDCLASS(LatencyUpscaling, godot::Object)

public:
	enum ReflexMode {
		REFLEX_MODE_OFF = 0,
		REFLEX_MODE_ON = 1,
		REFLEX_MODE_ON_BOOST = 2,
	};
	// Values match upscale::Quality / upscale::Preset and the dlss/* project settings.
	enum DlssQuality {
		DLSS_QUALITY_AUTO = 0,
		DLSS_QUALITY_DLAA = 1,
		DLSS_QUALITY_QUALITY = 2,
		DLSS_QUALITY_BALANCED = 3,
		DLSS_QUALITY_PERFORMANCE = 4,
		DLSS_QUALITY_ULTRA_PERFORMANCE = 5,
	};
	enum DlssPreset {
		DLSS_PRESET_DEFAULT = 0,
		DLSS_PRESET_J = 1,
		DLSS_PRESET_K = 2,
		DLSS_PRESET_L = 3,
		DLSS_PRESET_M = 4,
	};
	// DLSS Frame Generation (Phase 3). The multiplier (0 Auto, 2 / 3 / 4) chooses 2x / MFG.
	enum FrameGenerationMode {
		FRAME_GENERATION_OFF = 0,
		FRAME_GENERATION_ON = 1,
	};

	static LatencyUpscaling *get_singleton() { return singleton_; }

	LatencyUpscaling();
	~LatencyUpscaling() override;

	// --- GDScript API ---
	godot::Dictionary get_status() const;
	bool is_reflex_supported() const;
	bool is_reflex_active() const;
	godot::String get_reflex_status() const;
	void set_reflex_mode(ReflexMode mode);
	ReflexMode get_reflex_mode() const;
	// 0 = no limit, else 10 to 1000 frames per second (fractions allowed); a value between 0 and 10 is
	// raised to 10. Enforced by the Reflex sleep (driver-paced), and by a plain wait where that sleep
	// does not run: a minimised window, a suspended sleep, and a GPU or driver without Reflex. So it
	// replaces Engine.max_fps on every machine. Not applied where the addon does not act on the
	// process at all (general/enabled off, the editor without enable_in_editor).
	void set_reflex_fps_limit(double fps);
	double get_reflex_fps_limit() const;
	godot::Dictionary get_latency_stats() const;
	godot::Array get_latency_reports() const;
	void trigger_flash();
	void set_overlay_visible(bool visible);
	bool is_overlay_visible() const;
	godot::String get_version() const;
	// DLSS Super Resolution / DLAA (Phase 2).
	bool is_dlss_supported() const; // the DLSS backend can run in this process
	bool is_dlss_active() const; // the main viewport is upscaled by DLSS now
	godot::String get_dlss_status() const; // "active (...)", "off: ..." or "unavailable: ..."
	void set_dlss_enabled(bool enabled);
	bool is_dlss_enabled() const;
	void set_dlss_quality(DlssQuality quality);
	DlssQuality get_dlss_quality() const;
	void set_dlss_preset(DlssPreset preset);
	DlssPreset get_dlss_preset() const;
	// Throws the upscaler's history away on the next frame: call it on camera cuts the automatic
	// detection cannot see (a teleport shorter than dlss/cut_distance, a scene change behind a fade).
	void reset_dlss_history();
	// The 3D render size and the output size of the frame the upscaler wrote last, and their ratio
	// (render width / output width). While nothing is upscaled (is_dlss_active() false with the DLSS
	// backend): 0x0, 0x0 and 1.0. Cheap enough to call every frame (no status dictionary).
	godot::Vector2i get_render_size() const;
	godot::Vector2i get_target_size() const;
	double get_render_scale() const;
	// The render size NVIDIA's ratio table gives a quality mode at an output size, for a settings menu
	// (DLSS_QUALITY_AUTO: the mode Auto picks for that size; below 1920x1080, where Auto means "DLSS
	// off", the output size itself). The DLSS runtime may pick a size that differs by a pixel or two:
	// get_render_size() is what is really rendered.
	godot::Vector2i get_dlss_render_size(DlssQuality quality, const godot::Vector2i &target_size) const;
	// DLSS Frame Generation / Multi Frame Generation (Phase 3). Runs on a GeForce RTX 40 series GPU or
	// newer when it was enabled at startup (latency_upscaling/fg/enabled and fg/mode), DLSS Super
	// Resolution or DLAA is upscaling, VSync is off and Godot renders on the main thread.
	bool is_frame_generation_supported() const; // a GeForce RTX 40 series GPU or newer could run it
	bool is_frame_generation_active() const; // Frame Generation is generating frames now
	// Whether DLSS-G is recomposing the clean UI onto presented frames THIS frame (HUD-less + UI layers
	// engaged). A game that renders its HUD into a transparent SubViewport polls this every frame and,
	// while true, keeps its own HUD composite out of the HUD-less source so the UI is drawn once, by
	// Streamline, with no ghost. Lightweight (no status dict); false everywhere Frame Generation is not
	// recomposing (non-FG hardware, present-only, FG off), so the caller's gate is a no-op there.
	bool is_frame_generation_recomposing() const;
	godot::String get_frame_generation_status() const; // "active (...)", "off: ..." or "unavailable: ..."
	void set_frame_generation_mode(FrameGenerationMode mode);
	FrameGenerationMode get_frame_generation_mode() const;
	void set_mfg_multiplier(int multiplier); // Multi Frame Generation: 0 = Auto, else 2 / 3 / 4
	int get_mfg_multiplier() const;
	int get_max_frame_generation_multiplier() const; // highest multiplier the hardware offers (1 = none)
	// Clean UI on generated frames (milestone H6). By default Frame Generation interpolates the whole
	// composited image, so the HUD ghosts on generated frames. A game can avoid that by rendering its
	// HUD into a transparent SubViewport (leaving the root viewport HUD-less) and handing both here:
	// the HUD-less source (the root viewport's texture) and the UI layer (the HUD SubViewport's
	// texture). Frame Generation then interpolates the HUD-less colour and recomposes the UI cleanly.
	// Pass an empty RID to clear. No effect unless DLSS Frame Generation is driving; with neither set,
	// the present-only path (ghosting UI) is unchanged. Both are RenderingServer texture RIDs, e.g.
	// get_viewport().get_texture().get_rid() and $HudSubViewport.get_texture().get_rid().
	void set_hudless_source(const godot::RID &texture);
	void set_ui_layer(const godot::RID &texture);
#ifdef DEBUG_ENABLED
	// Test hooks (debug builds only, tests/upscaler_tests.gd): upscaler conventions relative to
	// Godot's (+1 = Godot's), a history reset, N frames of UBO / velocity read-backs, and the native
	// recorder's mode (0 record, 1 let Godot's marker dispatch run, 2 record with a negated jitter x).
	void _set_upscaler_test_conventions(double jitter_x, double jitter_y, double motion);
	void _reset_upscaler_history(int phase); // phase >= 0: at that jitter phase
	void _request_upscaler_readbacks(int frames);
	void _set_upscaler_test_native_mode(int mode);
	// 0 = fill far-plane motion vectors (default), 1 = derive every pixel from depth, 2 = off.
	void _set_upscaler_test_velocity_fill(int mode);
	void _set_upscaler_test_cut_thresholds(double angle_degrees, double distance); // 0 disables a test
#endif

	// --- Engine wiring (not exposed) ---
	void disconnect_frame_signals(); // SCENE deinitialisation
	void on_startup(); // main loop exists: connects the frame signals, shows the overlay
	void on_frame(); // GDExtension frame callback, end of every main-loop iteration
	void on_shutdown(); // GDExtension shutdown callback: restores the viewport, frees GPU resources

	static void register_project_settings(); // editor only

protected:
	static void _bind_methods();

private:
	void connect_frame_signals();
	bool frame_generation_vsync_on() const; // Frame Generation needs VSync off on Vulkan
	void update_frame_generation_request(); // recompute + push the Frame Generation request to the backend
	void flush_frame_generation_off(); // render thread: the request was lowered
	// `with_counters` false leaves out the numbers that change every frame (for change detection).
	godot::String frame_generation_status_text(bool with_counters) const;
	void reflex_frame(); // on_frame(): the Reflex part (render end, sleep, simulation start)
	void wait_out_frame_limit(bool reflex_slept); // reflex_fps_limit in a frame without a Reflex sleep
	void emit_status_changes(); // the *_changed signals, from the main thread
	void on_frame_pre_draw(); // Reflex
	void on_upscaler_pre_draw(); // the upscaler's camera tracking
	void on_render_frame_begin(int64_t frame_id);
	void on_render_frame_end(int64_t frame_id);
	void apply_sleep_mode();
	void configure_upscaler();
	void run_upscaler_takeovers(); // render thread
	void release_upscaler(); // render thread
	void register_export_check(); // editor: warn when an export goes without the NVIDIA runtime

	static LatencyUpscaling *singleton_;
	ReflexMode mode_ = REFLEX_MODE_ON;
	double fps_limit_ = 0.0;
	bool flash_marker_ = true;
	uint32_t fps_interval_us_ = 0; // fps_limit_ as a frame interval (0: no limit)
	uint64_t frame_start_us_ = 0; // steady clock: when this frame started (only tracked with a limit)
	// Frame Generation's live settings (Phase 3), stored here like the Reflex mode. They take effect
	// when Frame Generation is available (see get_frame_generation_status()).
	FrameGenerationMode fg_mode_ = FRAME_GENERATION_OFF;
	int mfg_multiplier_ = 0; // 0 = Auto, else 2 / 3 / 4
	bool fg_request_on_ = false; // the last Frame Generation request pushed to the backend
	uint32_t fg_request_frames_ = 0; // ... and its numFramesToGenerate (so it is pushed only on change)
	bool left_button_was_down_ = false;
	int64_t drawn_frame_id_ = 0; // main thread: frame whose draw this iteration queued
	uint64_t overlay_id_ = 0; // ObjectID of the overlay node
	bool signals_connected_ = false; // Reflex's frame_pre_draw handler
	bool upscaler_signal_connected_ = false;
	bool export_check_registered_ = false; // nvidia_runtime_export_check.gd, owned by the editor's exporter
	// Godot's "Separate" thread model (found out once at startup). In the default model the render
	// thread is the main thread, so what would be posted to it is called directly.
	bool separate_render_thread_ = false;
	godot::Callable takeover_callable_; // run_upscaler_takeovers, built once
	// The Reflex device of this frame: fetched once per iteration (on_frame) and used until the next.
	std::shared_ptr<reflex::ReflexDevice> frame_device_;
	// What the *_changed signals last reported.
	uint64_t signalled_dlss_serial_ = 0;
	godot::Vector2i signalled_render_size_;
	godot::Vector2i signalled_target_size_;
	godot::String signalled_reflex_status_;
	godot::String signalled_fg_state_;
	bool signalled_fg_active_ = false;
	int slow_poll_countdown_ = 0;
};

} // namespace lu

VARIANT_ENUM_CAST(lu::LatencyUpscaling::ReflexMode);
VARIANT_ENUM_CAST(lu::LatencyUpscaling::DlssQuality);
VARIANT_ENUM_CAST(lu::LatencyUpscaling::DlssPreset);
VARIANT_ENUM_CAST(lu::LatencyUpscaling::FrameGenerationMode);
