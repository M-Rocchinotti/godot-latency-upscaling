extends SceneTree
## Measures the frame interval of the demo scene under the configuration the run was started with
## and prints it as one line ("FPS_LIMIT {...}"): tests/run_all.py, suite "frame-rate limit without
## Reflex". With latency_upscaling/reflex/fps_limit set and no Reflex device (its extension hidden)
## the limit must hold all the same; with the addon disabled it must not be applied at all.

const WARMUP_FRAMES := 40
const MEASURED_FRAMES := 30


func _initialize() -> void:
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	root.add_child(load("res://demo/demo_main.tscn").instantiate())
	_run.call_deferred()


func _run() -> void:
	for i in WARMUP_FRAMES:
		await process_frame
	var start := Time.get_ticks_usec()
	for i in MEASURED_FRAMES:
		await process_frame
	var result := {"interval_ms": (Time.get_ticks_usec() - start) / (1000.0 * MEASURED_FRAMES)}
	if Engine.has_singleton("LatencyUpscaling"):
		var lu := Engine.get_singleton("LatencyUpscaling")
		var status: Dictionary = lu.get_status()
		result["fps_limit"] = lu.get("reflex_fps_limit")
		result["reflex_supported"] = lu.is_reflex_supported()
		result["hook_installed"] = status["hook"]["installed"]
		result["sleeps"] = lu.get_latency_stats()["sleeps"]
	print("FPS_LIMIT " + JSON.stringify(result))
	quit()
