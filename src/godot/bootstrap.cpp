#include "godot/bootstrap.h"

#include "core/log.h"
#include "core/testing.h"
#include "dlss/dlss_feature.h"
#include "dlss/fg_feature.h"
#include "dlss/gpu_precheck.h"
#include "dlss/project_id.h"
#include "dlss/runtime_files.h"
#include "dlss/streamline.h"
#include "hook/loader_hook.h"
#include "reflex/reflex_ll2.h"
#include "upscale/upscale_feature.h"
#include "vk/dispatch.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>

using namespace godot;

namespace lu {
namespace {

BootState g_state;

// Whether this run will render with Vulkan (Forward+ / Mobile on the Vulkan driver, with a window),
// judged from the command line and the project settings at CORE initialisation. `forward_plus`
// (optional): whether the renderer is Forward+, the only one with a temporal upscaler slot.
bool vulkan_rendering_expected(std::string &why, bool *forward_plus = nullptr) {
	if (forward_plus != nullptr) {
		*forward_plus = false;
	}
	const PackedStringArray args = OS::get_singleton()->get_cmdline_args();
	String method = ProjectSettings::get_singleton()->get_setting("rendering/renderer/rendering_method", "forward_plus");
	String driver = ProjectSettings::get_singleton()->get_setting("rendering/rendering_device/driver.windows", "vulkan");
	for (int i = 0; i < args.size(); ++i) {
		const String arg = args[i];
		const String next = i + 1 < args.size() ? args[i + 1] : String();
		if (arg == "--headless" || (arg == "--display-driver" && next == "headless")) {
			why = "headless: no Vulkan device, nothing to upscale";
			return false;
		}
		if (arg == "--rendering-method") {
			method = next;
		} else if (arg == "--rendering-driver") {
			driver = next;
		}
	}
	if (method == "gl_compatibility" || method == "dummy") {
		why = std::string("the ") + method.utf8().get_data() + " renderer does not use Vulkan";
		return false;
	}
	if (driver != "vulkan") {
		why = std::string("the ") + driver.utf8().get_data() + " rendering driver is not Vulkan";
		return false;
	}
	if (forward_plus != nullptr) {
		*forward_plus = method == "forward_plus";
	}
	return true;
}

// Whether DLSS can take over an upscaler slot in this run: a Vulkan run (above) with the Forward+
// renderer. Godot's FSR2 mode, which the upscaler takes over, only exists there
// (renderer_viewport.cpp falls back to bilinear scaling in the Mobile renderer), so for Mobile the
// NVIDIA runtime is not loaded at all. Reflex does not depend on the renderer and keeps working.
bool dlss_rendering_expected(std::string &why) {
	bool forward_plus = false;
	if (!vulkan_rendering_expected(why, &forward_plus)) {
		return false;
	}
	if (!forward_plus) {
		why = lu::DLSS_NEEDS_FORWARD_PLUS;
		return false;
	}
	return true;
}

// Loads Streamline when a GPU can run DLSS (or `force`): a temporary instance lists the GPUs, the
// addon's own checks come first, Streamline's verdict second. Returns the backend with the host's
// Vulkan routed through Streamline, or nullptr with `reason`.
// The project ID for NGX: the project setting when it is GUID-like, else derived from the project's
// name (dlss/project_id.h).
void resolve_project_id(std::vector<std::string> &warnings) {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const String configured = ps->has_setting(PROJECT_ID_SETTING) ? String(ps->get_setting(PROJECT_ID_SETTING)).strip_edges() : String();
	if (!configured.is_empty()) {
		const std::string id = configured.utf8().get_data();
		if (dlss::is_guid_like(id)) {
			g_state.dlss_project_id = id;
			g_state.dlss_project_id_source = "project setting";
			return;
		}
		warnings.push_back(std::string("project setting '") + PROJECT_ID_SETTING + "' = '" + id +
				"' ignored (expected a GUID like a0f57b54-1daf-4934-90ae-c4035c19df04)");
	}
	const String name = ps->get_setting("application/config/name", "");
	const PackedByteArray digest = (String(dlss::PROJECT_ID_SEED_PREFIX) + name).sha256_buffer();
	if (digest.size() == 32) {
		g_state.dlss_project_id = dlss::project_id_from_digest(digest.ptr());
		g_state.dlss_project_id_source = "derived from application/config/name";
	}
}

dlss::UpscalerProvider *load_streamline(const std::wstring &runtime_dir, bool force, std::string &reason) {
	dlss::Streamline &streamline = dlss::Streamline::get();
	bool load_failed = false;
	std::string error;
	const std::vector<dlss::AdapterVerdict> verdicts = dlss::check_adapters(
			[&](const vk::PhysicalDeviceCaps &caps, std::string &why) {
				why = dlss::check_device(caps, g_state.hidden_extensions);
				if (!why.empty() && !force) {
					return false;
				}
				if (load_failed || (!streamline.loaded() && !streamline.load(runtime_dir, g_state.dlss_project_id, g_state.fg_permitted, why))) {
					load_failed = true;
					return false;
				}
				std::string unsupported;
				const bool supported = streamline.adapter_supported(caps.handle, unsupported);
				if (why.empty()) {
					why = unsupported;
				}
				return supported || force;
			},
			error);
	const auto accepted = std::find_if(verdicts.begin(), verdicts.end(), [](const dlss::AdapterVerdict &v) { return v.accepted; });
	if (accepted == verdicts.end()) {
		streamline.unload();
		if (!error.empty()) {
			reason = error;
		} else if (verdicts.empty()) {
			reason = "Vulkan reports no GPU";
		} else {
			reason = verdicts.front().reason; // the first GPU is the one Godot picks by default
		}
		return nullptr;
	}
	vk::set_loader_override(streamline.interposer(), "sl.interposer.dll");
	log::info("DLSS: NVIDIA runtime loaded for %s; Vulkan goes through Streamline", accepted->name.c_str());
	return &streamline;
}

void godot_log_sink(log::Level level, const char *message) {
	switch (level) {
		case log::Level::Info:
			UtilityFunctions::print(String::utf8(message));
			break;
		case log::Level::Warning:
			UtilityFunctions::push_warning(String::utf8(message));
			break;
		case log::Level::Error:
			UtilityFunctions::push_error(String::utf8(message));
			break;
	}
}

bool variant_to_number(const Variant &value, double &out) {
	switch (value.get_type()) {
		case Variant::BOOL:
			out = static_cast<bool>(value) ? 1.0 : 0.0;
			return true;
		case Variant::INT:
			out = static_cast<double>(static_cast<int64_t>(value));
			return true;
		case Variant::FLOAT:
			out = static_cast<double>(value);
			return true;
		default:
			return false;
	}
}

SettingsLayer project_layer(std::vector<std::string> &warnings) {
	SettingsLayer layer;
	layer.name = "project setting";
	ProjectSettings *ps = ProjectSettings::get_singleton();
	for (const char *key : all_setting_keys()) {
		const String name = String(PROJECT_SETTING_PREFIX) + key;
		if (!ps->has_setting(name)) {
			continue;
		}
		double number = 0.0;
		if (variant_to_number(ps->get_setting(name), number)) {
			layer.values[key] = number;
		} else {
			warnings.push_back(std::string("project setting '") + name.utf8().get_data() + "' is not a boolean or number");
		}
	}
	return layer;
}

#ifdef DEBUG_ENABLED
std::vector<std::string> split_list(const String &text) {
	std::vector<std::string> out;
	const PackedStringArray parts = text.split(",", false);
	for (int i = 0; i < parts.size(); ++i) {
		const String item = parts[i].strip_edges();
		if (!item.is_empty()) {
			out.emplace_back(item.utf8().get_data());
		}
	}
	return out;
}
#endif

// Phase 3, Frame Generation (milestone H2): the REAL capability of the GPU the plugin sees at
// start-up. The vendor, architecture and driver come from the gpu_precheck adapter probe (the same
// temporary-instance enumeration DLSS uses, through the real Vulkan loader, before Godot's device
// exists; dlss::check_adapters / dlss::nvidia_driver_version / dlss::classify_nvidia_architecture),
// reading the first adapter — the one Godot picks by default. Nothing of the NVIDIA runtime is
// loaded here and the Reflex backend is not touched. The OS / HAGS gate is deferred (os_known
// false): its real check belongs to the milestone that loads Frame Generation, and leaving it
// unknown avoids falsely refusing a capable GPU.
dlss::FgCaps resolve_fg_caps() {
	dlss::FgCaps caps;
	if (!g_state.hook_installed || g_state.editor) {
		return caps; // not probed (the editor, or no hook): "needs a GeForce RTX 40 series GPU"
	}
	std::string why;
	if (!vulkan_rendering_expected(why)) {
		caps.probed = true;
		caps.vulkan_device = false; // headless / non-Vulkan: nothing to generate
		return caps;
	}
	std::string error;
	bool captured = false;
	dlss::check_adapters(
			[&](const vk::PhysicalDeviceCaps &c, std::string &) -> bool {
				if (!captured) { // the first adapter is the one Godot picks by default
					caps.probed = true;
					caps.vulkan_device = true;
					caps.vendor_id = c.vendor_id;
					caps.device_id = c.device_id;
					caps.gpu_name = c.name;
					const dlss::DriverVersion driver = dlss::nvidia_driver_version(c.driver_version);
					caps.driver_major = driver.major;
					caps.driver_minor = driver.minor;
					caps.architecture = dlss::classify_nvidia_architecture(c.vendor_id, c.name, c.device_id);
					captured = true;
				}
				return false; // Frame Generation only reads the adapter; it accepts none and loads nothing
			},
			error);
	if (!captured) {
		caps.probed = true;
		caps.vulkan_device = false; // Vulkan reported no GPU, or the loader was unavailable
	}
	return caps;
}

} // namespace

const BootState &boot_state() {
	return g_state;
}

void bootstrap_core() {
	if (g_state.ran) {
		return;
	}
	g_state.ran = true;
	OS *os = OS::get_singleton();
	Engine *engine = Engine::get_singleton();

	log::set_sink(&godot_log_sink);
	log::set_verbose(os->get_environment(ENV_VERBOSE) == "1" || os->is_stdout_verbose());
	if (!hook::pin_addon_module()) {
		log::warning("could not pin the addon DLL in memory; unloading it at exit may crash the editor");
	}

	// Settings resolve as: built-in defaults < project settings < environment. The store for
	// overrides is project settings, which Godot always writes into project.godot (hence into
	// project.binary in an export) and which are already parsed before CORE-level GDExtensions
	// initialise (main.cpp registers core extensions "after globals setup"). This works whether
	// or not the editor plugin is enabled and needs no separate config file to be exported.
	std::vector<std::string> read_warnings;
	g_state.addon_defaults = resolve_settings({}).settings; // built-in defaults, for the editor UI
	std::vector<SettingsLayer> layers;
	layers.push_back(project_layer(read_warnings));
	const String env_settings = os->get_environment(ENV_SETTINGS);
	if (!env_settings.is_empty()) {
		layers.push_back(parse_settings_override(std::string("environment variable ") + ENV_SETTINGS,
				env_settings.utf8().get_data(), read_warnings));
	}
	if (os->get_environment(ENV_DISABLE) == "1") {
		SettingsLayer env;
		env.name = std::string("environment variable ") + ENV_DISABLE;
		env.values[keys::ENABLED] = 0.0;
		layers.push_back(env);
	}
	g_state.resolved = resolve_settings(layers);
	g_state.resolved.warnings.insert(g_state.resolved.warnings.begin(), read_warnings.begin(), read_warnings.end());
	for (const std::string &warning : g_state.resolved.warnings) {
		log::warning("%s", warning.c_str());
	}
	const Settings &settings = g_state.resolved.settings;

	g_state.editor = engine->is_editor_hint();
	const Dictionary version = engine->get_version_info();
	int major = version.get("major", 0);
	int minor = version.get("minor", 0);
	int patch = version.get("patch", 0);
#ifdef DEBUG_ENABLED
	const String fake_version = os->get_environment(ENV_TEST_GODOT_VERSION);
	if (!fake_version.is_empty()) {
		const PackedStringArray parts = fake_version.split(".");
		major = parts.size() > 0 ? static_cast<int>(parts[0].to_int()) : 0;
		minor = parts.size() > 1 ? static_cast<int>(parts[1].to_int()) : 0;
		patch = parts.size() > 2 ? static_cast<int>(parts[2].to_int()) : 0;
	}
	g_state.hidden_extensions = split_list(os->get_environment(ENV_TEST_HIDE_EXTENSIONS));
	testing::set_faults(split_list(os->get_environment(ENV_TEST_FAULT)));
	g_state.test_upscaler = os->get_environment(ENV_TEST_UPSCALER).strip_edges().utf8().get_data();
	g_state.test_readback_frames = static_cast<int>(os->get_environment(ENV_TEST_READBACK_FRAMES).to_int());
#endif
	g_state.godot_version = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
	// A RenderingServer only exists at CORE level when the extension is loaded into a running
	// engine: the editor loads a freshly added addon while its Vulkan device already exists.
	g_state.late_load = engine->has_singleton("RenderingServer");

	if (!settings.enabled) {
		const auto it = g_state.resolved.source_of.find(keys::ENABLED);
		g_state.hook_reason = "disabled by " + (it != g_state.resolved.source_of.end() ? it->second : std::string("settings"));
	} else if (major != 4 || minor != 7) {
		// The hook depends on 4.7 internals (volk's loader call, device-creation order).
		g_state.hook_reason = "Godot " + g_state.godot_version + " is not supported: this build targets Godot 4.7.x";
	} else if (g_state.late_load) {
		g_state.hook_reason =
				"the addon was loaded after the Vulkan device was created (added while the editor was running): restart the editor to activate it";
	} else {
		const hook::InstallResult result = hook::install();
		g_state.hook_installed = result.installed;
		g_state.hook_reason = result.reason;
		g_state.patched_imports = result.patched;
	}

	// Phase 3, Frame Generation: resolve the REAL first-adapter FG capability now. resolve_fg_caps()
	// needs the hook state and the editor flag, both set just above, and the probe runs through the
	// real Vulkan loader before Godot's device exists. Frame Generation is then permitted only when the
	// settings ask for it AND the hardware can actually run it. This is finalised HERE — before
	// reflex.configure(), load_streamline() and the optical-flow queue remap read g_state.fg_permitted
	// below — so on non-FG hardware (any non-Ada GPU: this GTX 1080, RTX 20/30, AMD, Intel) the value
	// is false and the Reflex LL2 path, the DLSS load and the device are byte-identical to Frame
	// Generation off. Permitting FG in project.godot therefore never regresses a non-FG player.
	const dlss::FgCaps fg_caps = resolve_fg_caps();
	dlss::FgFeature::get().configure(fg_caps);
	const bool fg_hardware_supported = dlss::FgFeature::get().status().supported;

	// Where the NVIDIA runtime is looked for, and which of its files are there. Needed before the Frame
	// Generation permit: a permitted Frame Generation routes Reflex through Streamline's sl.reflex, so
	// without the runtime (or without its Frame Generation files, DLSS, or the Forward+ renderer) the
	// player would get no Reflex at all. Then Frame Generation is not permitted, Reflex keeps its
	// VK_NV_low_latency2 path and get_frame_generation_status() says what is missing.
	const bool nvidia_runtime_wanted = g_state.hook_installed && !g_state.editor;
	dlss::RuntimeFiles runtime;
	if (nvidia_runtime_wanted) {
		std::wstring runtime_dir = dlss::default_runtime_dir();
#ifdef DEBUG_ENABLED
		// Tests: another runtime folder (e.g. one with an unsigned interposer, which must be refused).
		const String test_dir = os->get_environment(ENV_TEST_RUNTIME_DIR);
		if (!test_dir.is_empty()) {
			runtime_dir = reinterpret_cast<const wchar_t *>(test_dir.utf16().get_data());
		}
#endif
		runtime = dlss::check_runtime_files(runtime_dir);
		g_state.dlss_runtime_dir = dlss::to_utf8(runtime.dir);
		g_state.dlss_runtime_missing = runtime.missing;
	}
	std::string fg_block;
	if (fg_hardware_supported) { // otherwise the hardware's own reason is the answer
		dlss::FgStartup startup;
		startup.fg_enabled = settings.fg_enabled;
		startup.fg_mode_on = settings.fg_mode != FrameGenerationMode::Off;
		startup.dlss_enabled = settings.dlss_enabled;
		std::string not_forward_plus;
		startup.forward_plus = dlss_rendering_expected(not_forward_plus);
		startup.runtime_dir = g_state.dlss_runtime_dir;
		startup.missing_files = runtime.missing;
		const std::vector<std::string> missing_fg = dlss::missing_files(runtime.dir, dlss::fg_files());
		startup.missing_files.insert(startup.missing_files.end(), missing_fg.begin(), missing_fg.end());
		fg_block = dlss::fg_startup_block_reason(startup);
		dlss::FgFeature::get().set_startup_block(fg_block);
	}
	g_state.fg_permitted = fg_permitted(settings.fg_enabled, settings.fg_mode, fg_hardware_supported, fg_block.empty());

	reflex::ReflexFeature &reflex = reflex::ReflexFeature::get();
	if (!g_state.hook_installed) {
		g_state.reflex_reason = g_state.hook_reason;
	} else if (g_state.editor && !settings.enable_in_editor) {
		g_state.reflex_reason = std::string("inactive in the editor (games started from it use it; set ") +
				PROJECT_SETTING_PREFIX + keys::ENABLE_IN_EDITOR + " to use it in the editor itself)";
	} else {
		g_state.reflex_enabled = true;
	}
	reflex.configure(g_state.reflex_enabled, g_state.reflex_reason, settings, g_state.hidden_extensions, g_state.fg_permitted);
	if (g_state.hook_installed) {
		vk::register_feature(&reflex);
		// The LL2 submit/present hooks stamp present IDs and tag submissions for VK_NV_low_latency2.
		// With Frame Generation permitted, Reflex runs through Streamline: those hooks stay off
		// (ReflexFeature also declines the device, keeping VK_NV_low_latency2 out of it) and the present
		// reaches the interposer exactly as Godot issued it. Only the PRESENT_START / PRESENT_END markers
		// are put around it (reflex::SlPresentHooks, through sl.pcl): Streamline's DLSS-G guide (8.0)
		// requires the host to send them with the frame's token, and sl.reflex takes the frame being
		// presented from PRESENT_START (reflexEntry.cpp: kMarkerPresentFrame).
		if (g_state.reflex_enabled) {
			vk::set_queue_hooks(g_state.fg_permitted ? &reflex::streamline_present_hooks() : &reflex);
		}
	}
	// Phase 2, DLSS. The runtime (Streamline + DLSS, fetched by the developer after accepting NVIDIA's
	// licences) is only loaded when its files are there and a GPU passes the checks; then the host's
	// Vulkan calls go through Streamline's interposer (see dlss/streamline.h). Otherwise nothing of
	// NVIDIA's is loaded and the API reports why DLSS is unavailable.
	if (nvidia_runtime_wanted) {
		std::vector<std::string> id_warnings;
		resolve_project_id(id_warnings);
		for (const std::string &warning : id_warnings) {
			log::warning("%s", warning.c_str());
			g_state.resolved.warnings.push_back(warning);
		}
		std::string no_backend;
		dlss::UpscalerProvider *backend = nullptr;
		if (!settings.dlss_enabled) {
			const auto it = g_state.resolved.source_of.find(keys::DLSS_ENABLED);
			no_backend = "disabled by " + (it != g_state.resolved.source_of.end() ? it->second : std::string("settings")) +
					" at startup (the NVIDIA runtime is only loaded when DLSS is enabled when the game starts)";
		} else if (!runtime.present()) {
			std::string missing;
			for (const std::string &name : runtime.missing) {
				missing += (missing.empty() ? "" : ", ") + name;
			}
			no_backend = "the NVIDIA DLSS runtime is not installed (" + g_state.dlss_runtime_dir + " lacks " + missing +
					"): get it with Project > Tools > \"Latency & Upscaling: Get the NVIDIA DLSS Runtime\" or tools/fetch_nvidia_sdk.py";
		} else if (!dlss_rendering_expected(no_backend)) {
			// Nothing to upscale (no Vulkan, or a renderer without an upscaler slot): the NVIDIA runtime
			// stays unloaded.
		} else {
			bool force = false;
#ifdef DEBUG_ENABLED
			// Tests: route through Streamline even without a DLSS-capable GPU (its pass-through path).
			force = os->get_environment(ENV_TEST_FORCE_STREAMLINE) == "1";
#endif
			backend = load_streamline(runtime.dir, force, no_backend);
		}
		g_state.dlss_streamline = backend != nullptr;
		g_state.dlss_runtime_reason = backend != nullptr ? std::string() : no_backend;
		dlss::DlssFeature::get().configure(backend, no_backend, g_state.hidden_extensions);
		vk::register_feature(&dlss::DlssFeature::get());
		if (backend != nullptr) {
			vk::register_feature(&dlss::StreamlineChainFeature::get());
			vk::enable_command_interception(); // DLSS evaluates at the upscaler's marker dispatch
			if (g_state.fg_permitted) {
				// Frame Generation: the interposer adds its own optical-flow queue, so the patch drops
				// Godot's colliding one (Streamline::request_device) and the layer remaps Godot's
				// vkGetDeviceQueue for that family.
				vk::enable_optical_flow_queue_remap();
			}
		}
	}

	// Phase 2: recording an upscaler into Godot's command buffer needs the vkCmd* hooks, which
	// must be in place before Godot resolves its Vulkan functions, i.e. now. Only the native test
	// backend uses it so far (DLSS joins in the DLSS step).
	bool native_recording = false;
#ifdef DEBUG_ENABLED
	native_recording = g_state.test_upscaler == "native" && !g_state.editor;
#endif
	upscale::UpscaleFeature &upscale_feature = upscale::UpscaleFeature::get();
	upscale_feature.configure(native_recording, g_state.hidden_extensions);
	if (g_state.hook_installed && native_recording) {
		vk::enable_command_interception();
		vk::register_feature(&upscale_feature);
	}

	// Phase 3, Frame Generation: the capability was resolved and fg_permitted finalised above (before
	// anything read it). Here only the human-readable reason is composed and logged; when permitted, the
	// Frame Generation plugins were requested from Streamline in the DLSS step above (their functions
	// resolved on an RTX 40 series+). On every non-Ada GPU it reports "unavailable" and the Reflex /
	// DLSS / pass-through behaviour is unchanged.
	const dlss::FgStatus fg_status = dlss::FgFeature::get().status();
	if (!fg_status.supported) {
		g_state.fg_reason = fg_status.reason; // why the hardware cannot run Frame Generation
	} else if (g_state.fg_permitted) {
		g_state.fg_reason = "hardware-capable and permitted by settings";
		if (!g_state.dlss_streamline) {
			// Permitted, so Reflex was routed through sl.reflex, but the NVIDIA runtime did not load after
			// all (its signature, slInit or Streamline's own GPU verdict): this run has neither.
			g_state.fg_reason = "permitted, but the NVIDIA runtime could not be loaded (" + g_state.dlss_runtime_reason +
					"): no Frame Generation and no Reflex in this run";
			dlss::FgFeature::get().set_startup_block("the NVIDIA runtime could not be loaded: " + g_state.dlss_runtime_reason);
			log::warning("Frame Generation: %s", g_state.fg_reason.c_str());
		}
	} else {
		g_state.fg_reason = "hardware-capable, but not prepared: " + fg_block;
	}
	log::info("Frame Generation: %s", g_state.fg_reason.c_str());

	if (g_state.hook_installed) {
		log::info("Vulkan hook installed (%d import slot(s)); Reflex %s", static_cast<int>(g_state.patched_imports.size()),
				g_state.reflex_enabled ? "enabled" : g_state.reflex_reason.c_str());
	} else if (settings.enabled) {
		log::info("Vulkan hook not installed: %s", g_state.hook_reason.c_str());
	}
}

} // namespace lu
