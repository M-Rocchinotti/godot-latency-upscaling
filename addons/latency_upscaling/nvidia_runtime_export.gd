@tool
extends EditorExportPlugin
## Ships the NVIDIA runtime for DLSS with Windows exports: the Super Resolution DLLs, the Frame
## Generation DLLs (Phase 3; they ride along but are only loaded at runtime when Frame Generation is
## enabled on a supported GPU) and NVIDIA's licence files go into nvidia/ beside the game executable,
## where the addon looks for them (the folder of its own library). The exact set is
## nvidia_runtime.json "export_files". Only Windows x86_64 presets get it (the addon has no library
## for anything else), and only while the addon and DLSS are enabled in Project Settings. Nothing is
## added when the runtime is not installed; then the export says so, because the game will run
## without DLSS. The files are read by path, so the .gdignore in their folder does not matter.

const Runtime := preload("res://addons/latency_upscaling/nvidia_runtime.gd")
const ENABLED_SETTING := "latency_upscaling/general/enabled"
const DLSS_ENABLED_SETTING := "latency_upscaling/dlss/enabled"


func _get_name() -> String:
	return "LatencyUpscalingNvidiaRuntime"


## Whether an export with these preset features uses the runtime: Windows x86_64, with the addon
## and DLSS enabled (nvidia_runtime_export_check.gd asks the same question).
static func wanted(features: PackedStringArray) -> bool:
	return features.has("windows") and features.has("x86_64") \
			and ProjectSettings.get_setting(ENABLED_SETTING, true) and ProjectSettings.get_setting(DLSS_ENABLED_SETTING, true)


func _export_begin(features: PackedStringArray, _is_debug: bool, _path: String, _flags: int) -> void:
	if not wanted(features):
		return
	if not Runtime.is_installed():
		push_warning("Latency & Upscaling: the NVIDIA DLSS runtime is not installed, so this export has no DLSS "
				+ "(Project > Tools > \"Latency & Upscaling: Get the NVIDIA DLSS Runtime\").")
		return
	for file in Runtime.export_files():
		if FileAccess.file_exists(file):
			add_shared_object(file, PackedStringArray(), Runtime.export_folder())
		else:
			push_warning("Latency & Upscaling: %s is missing from the NVIDIA runtime; fetch it again." % file)
