@tool
extends EditorPlugin
## Editor side of the Latency & Upscaling addon.
##
## The GDExtension does its work without this plugin, and its settings live in Project Settings
## (latency_upscaling/...), which are always exported. Enabling the plugin only adds:
## - a status report when the editor starts (and a notice when the addon was added while the
##   editor was running, which needs an editor restart to reach the editor's own Vulkan device);
## - Project > Tools > "Latency & Upscaling: Print Status";
## - the NVIDIA runtime for DLSS: when the plugin is enabled and DLSS is on but the runtime is
##   missing, a dialog shows NVIDIA's licences and downloads the runtime only after the developer
##   accepted them (also under Project > Tools > "Latency & Upscaling: Get the NVIDIA DLSS Runtime").
##   It is offered when the plugin gets enabled and, once per project on a machine, when the editor
##   starts (a teammate who cloned a project with the plugin already enabled), never in headless runs;
##   Windows exports then carry it in nvidia/ beside the game (nvidia_runtime_export.gd).

const EXTENSION_PATH := "res://addons/latency_upscaling/latency_upscaling.gdextension"
const SINGLETON := "LatencyUpscaling"
const MENU_ITEM := "Latency & Upscaling: Print Status"
const MENU_RUNTIME := "Latency & Upscaling: Get the NVIDIA DLSS Runtime..."
const ENABLED_SETTING := "latency_upscaling/general/enabled"
const DLSS_ENABLED_SETTING := "latency_upscaling/dlss/enabled"
## Engine meta set once the runtime dialog was offered in this editor process: it outlives the
## plugin being disabled and enabled again, so the offer is made once per session.
const OFFERED_META := "latency_upscaling_runtime_offered"
## Per-project editor metadata (kept outside the project, per machine): the dialog was offered at
## an editor start once, so later starts stay quiet; Project > Tools still opens it.
const OFFERED_SECTION := "latency_upscaling"
const OFFERED_KEY := "runtime_offered"
const Runtime := preload("res://addons/latency_upscaling/nvidia_runtime.gd")
const RuntimeDialog := preload("res://addons/latency_upscaling/nvidia_runtime_dialog.gd")
const RuntimeExport := preload("res://addons/latency_upscaling/nvidia_runtime_export.gd")

var _runtime_dialog: ConfirmationDialog
var _runtime_export: EditorExportPlugin


func _enter_tree() -> void:
	add_tool_menu_item(MENU_ITEM, _print_status)
	add_tool_menu_item(MENU_RUNTIME, _show_runtime_dialog)
	_runtime_export = RuntimeExport.new()
	add_export_plugin(_runtime_export)
	# What an earlier install could not delete (a DLL that was still loaded then), and the
	# .gitignore / .gdignore for a runtime installed before the installer wrote them.
	var runtime_dir := ProjectSettings.globalize_path(Runtime.target_dir())
	Runtime.remove_old_files(runtime_dir)
	Runtime.protect_folder(runtime_dir)
	_report_status.call_deferred()


func _exit_tree() -> void:
	remove_tool_menu_item(MENU_ITEM)
	remove_tool_menu_item(MENU_RUNTIME)
	if _runtime_export != null:
		remove_export_plugin(_runtime_export)
		_runtime_export = null
	if _runtime_dialog != null:
		_runtime_dialog.queue_free()
		_runtime_dialog = null


# The developer enabled the plugin (Project Settings > Plugins): the first-enable moment to offer
# the NVIDIA runtime, when DLSS is on and the runtime is not installed yet.
func _enable_plugin() -> void:
	_offer_runtime_once.call_deferred(true)


# Shows the runtime dialog unasked when the project would use DLSS and the runtime is missing: at
# most once per editor session, and at editor start (`on_enable` false) only once per project on
# this machine, so a developer who does not want the runtime (no RTX GPU) is not asked at every
# start. Never in headless runs (exports, imports and tests from the command line): nobody is
# there to answer.
func _offer_runtime_once(on_enable := false) -> void:
	if Engine.has_meta(OFFERED_META) or DisplayServer.get_name() == "headless" or _is_export_run():
		return
	if not ProjectSettings.get_setting(ENABLED_SETTING, true) or not ProjectSettings.get_setting(DLSS_ENABLED_SETTING, true) \
			or Runtime.is_installed():
		return
	var editor_settings := EditorInterface.get_editor_settings()
	if not on_enable and editor_settings.get_project_metadata(OFFERED_SECTION, OFFERED_KEY, false):
		return
	Engine.set_meta(OFFERED_META, true)
	editor_settings.set_project_metadata(OFFERED_SECTION, OFFERED_KEY, true)
	_show_runtime_dialog()


# The editor was started to export from the command line (--export-release, --export-debug, ...).
static func _is_export_run() -> bool:
	for argument in OS.get_cmdline_args():
		if argument.begins_with("--export"):
			return true
	return false


func _show_runtime_dialog() -> void:
	if _runtime_dialog == null:
		_runtime_dialog = RuntimeDialog.new()
		EditorInterface.get_base_control().add_child(_runtime_dialog)
	if not _runtime_dialog.visible:
		_runtime_dialog.popup_centered()


func _report_status() -> void:
	_offer_runtime_once()
	if not Engine.has_singleton(SINGLETON):
		if GDExtensionManager.is_extension_loaded(EXTENSION_PATH):
			# Loaded into this running editor: it stays dormant until the editor restarts.
			print("Latency & Upscaling: loaded into the running editor; restart the editor to activate it.")
			EditorInterface.get_editor_toaster().push_toast(
					"Latency & Upscaling: restart the editor to activate the addon. Games started with Run already use it.",
					EditorToaster.SEVERITY_WARNING)
		else:
			push_warning("Latency & Upscaling: the GDExtension is not loaded. Check that addons/latency_upscaling/bin/ contains the DLL for this platform.")
		return
	var status: Dictionary = Engine.get_singleton(SINGLETON).get_status()
	var hook: Dictionary = status["hook"]
	if not hook["installed"]:
		push_warning("Latency & Upscaling: inactive: %s" % hook["reason"])
	print("Latency & Upscaling %s: %s" % [status["version"], _summary(status)])


func _print_status() -> void:
	if not Engine.has_singleton(SINGLETON):
		push_warning("Latency & Upscaling: the GDExtension is not loaded.")
		return
	print(JSON.stringify(Engine.get_singleton(SINGLETON).get_status(), "  "))


static func _summary(status: Dictionary) -> String:
	var hook: Dictionary = status["hook"]
	var vulkan: Dictionary = status["vulkan"]
	if not hook["active"]:
		return "Vulkan hook inactive (%s)." % hook["reason"]
	var reflex: Dictionary = status["reflex"]
	var reflex_text := "Reflex active in this process" if reflex["active"] else "Reflex: %s" % reflex["reason"]
	var runtime_text := "NVIDIA DLSS runtime installed" if Runtime.is_installed() else \
			"NVIDIA DLSS runtime not installed (Project > Tools > %s)" % MENU_RUNTIME
	return "Vulkan hook active on %s (driver %s). %s. %s." % [vulkan["gpu"], vulkan["driver_version"], reflex_text, runtime_text]
