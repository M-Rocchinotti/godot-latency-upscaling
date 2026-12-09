extends SceneTree
## The upscaler's life cycle around the takeover of the root viewport, with the reference upscaler
## (debug builds), and the cheap status API that reports it:
##
##     python tools/godot.py --env GODOT_LATENCY_UPSCALING_TEST_UPSCALER=reference \
##         --env "GODOT_LATENCY_UPSCALING_SETTINGS=dlss/quality=4" --script res://tests/upscaler_lifecycle_run.gd
##
##   api         get_render_size / get_target_size / get_render_scale / get_dlss_render_size agree with
##               the status; dlss_status_changed and render_size_changed fire on a change, not per frame
##   no camera   without a current Camera3D nothing is upscaled: not "active", the status says why, the
##               sizes are 0x0; with the camera back it is active again
##   user change a scaling mode / scale the game sets during the takeover is what is restored later
##   give-back   a project that itself uses FSR2 at the upscaler's scale gets a live image back when
##               the upscaler is switched off (Godot's setters return early for unchanged values)
##   auto        (only on a display of at least 1920x1080) Auto switches off when the window shrinks
##               below 1920x1080 and comes back when it grows again; with stretch mode "viewport" and
##               a base size below 1920x1080 in such a window it settles on off after one takeover
##
## With GODOT_LATENCY_UPSCALING_TEST_FAULT=upscaler_pipeline (the pipeline cannot be created) only the
## failure path is checked: the upscaler reports the failure, is not "active", and the viewport is
## given back with a live image.
## Ends "lifecycle run: <passed> passed, <failed> failed".

const TestScene := preload("res://tests/test_scene.gd")
const SIZE := Vector2i(1280, 720) # the window is smaller where the display is

var _lu: Object
var _camera: Camera3D
var _passed := 0
var _failed := 0
var _dlss_signals: Array = [] # [active, status]
var _size_signals: Array = [] # [render, target]


func _initialize() -> void:
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	DisplayServer.window_set_size(SIZE)
	_camera = TestScene.build(root)
	_lu = Engine.get_singleton("LatencyUpscaling") if Engine.has_singleton("LatencyUpscaling") else null
	_run.call_deferred()


func _check(name: String, ok: bool, detail: String = "") -> void:
	print(("PASS " if ok else "FAIL ") + name + ("  " + detail if detail != "" else ""))
	if ok:
		_passed += 1
	else:
		_failed += 1


func _frames(n: int) -> void:
	for i in n:
		await process_frame


func _status() -> Dictionary:
	return _lu.get_status()["upscaling"]


func _wait_active(want: bool, limit: int = 240) -> bool:
	for i in limit:
		if _status()["active"] == want:
			return true
		await process_frame
	return false


# How much the image changes when the camera turns: a frozen 3D image (render buffers nobody writes)
# gives 0, a live one a large mean difference.
func _turn_difference() -> float:
	TestScene.reset_camera(_camera)
	await _frames(12)
	var before := root.get_texture().get_image()
	_camera.rotation.y += deg_to_rad(40.0)
	await _frames(12)
	var after := root.get_texture().get_image()
	TestScene.reset_camera(_camera)
	await _frames(4)
	if before.get_size() != after.get_size():
		return -1.0
	return float(before.compute_image_metrics(after, false)["mean"])


func _run() -> void:
	if _lu == null or not _lu.has_method("_set_upscaler_test_conventions"):
		_check("debug build with the LatencyUpscaling singleton", false)
		_finish()
		return
	_lu.dlss_status_changed.connect(func(active: bool, status: String) -> void: _dlss_signals.append([active, status]))
	_lu.render_size_changed.connect(func(render: Vector2i, target: Vector2i) -> void: _size_signals.append([render, target]))
	if "upscaler_pipeline" in OS.get_environment("GODOT_LATENCY_UPSCALING_TEST_FAULT"):
		await _test_failure()
		_finish()
		return
	_check("before the first upscaled frame the status is 'off: <reason>', never empty",
			_lu.get_dlss_status().begins_with("active") or _lu.get_dlss_status().length() > len("off: "), _lu.get_dlss_status())
	_check("the reference upscaler becomes active", await _wait_active(true), _lu.get_dlss_status())
	await _frames(20)
	await _test_api()
	await _test_no_camera()
	await _test_user_change()
	await _test_give_back()
	await _test_auto()
	await _test_auto_stretched()
	_finish()


func _finish() -> void:
	print("lifecycle run: %d passed, %d failed" % [_passed, _failed])
	quit(1 if _failed > 0 else 0)


func _test_api() -> void:
	var s := _status()
	var render: Vector2i = _lu.get_render_size()
	var target: Vector2i = _lu.get_target_size()
	_check("get_render_size / get_target_size are the status' sizes", render == s["render_size"] and target == s["target_size"]
			and target == Vector2i(root.get_visible_rect().size) and render.x * 2 == target.x, "render %s target %s, status %s -> %s" % [render, target, s["render_size"], s["target_size"]])
	_check("get_render_scale is render / target", is_equal_approx(_lu.get_render_scale(), float(render.x) / float(target.x)),
			"%.4f" % _lu.get_render_scale())
	_check("get_dlss_render_size: NVIDIA's table per mode",
			_lu.get_dlss_render_size(_lu.DLSS_QUALITY_PERFORMANCE, Vector2i(1920, 1080)) == Vector2i(960, 540)
			and _lu.get_dlss_render_size(_lu.DLSS_QUALITY_QUALITY, Vector2i(2560, 1440)) == Vector2i(1707, 960)
			and _lu.get_dlss_render_size(_lu.DLSS_QUALITY_DLAA, Vector2i(1920, 1080)) == Vector2i(1920, 1080)
			and _lu.get_dlss_render_size(_lu.DLSS_QUALITY_AUTO, Vector2i(3840, 2160)) == Vector2i(1920, 1080)
			and _lu.get_dlss_render_size(_lu.DLSS_QUALITY_AUTO, Vector2i(1280, 720)) == Vector2i(1280, 720))
	_check("the status text carries the same sizes",
			_lu.get_dlss_status() == "active (Performance, reference backend, %dx%d -> %dx%d)" % [render.x, render.y, target.x, target.y],
			_lu.get_dlss_status())
	# The start-up went from "off: ..." to "active (...)": signalled, with the new sizes.
	# (Its `active` is is_dlss_active(): false with the reference backend, which is not DLSS.)
	_check("dlss_status_changed reported the activation, once", _dlss_signals == [[_lu.is_dlss_active(), _lu.get_dlss_status()]],
			str(_dlss_signals))
	_check("render_size_changed reported the sizes", not _size_signals.is_empty() and _size_signals.back() == [render, target],
			str(_size_signals))
	# ... and nothing is emitted while nothing changes.
	var dlss_count := _dlss_signals.size()
	var size_count := _size_signals.size()
	await _frames(40)
	_check("no signal while nothing changes", _dlss_signals.size() == dlss_count and _size_signals.size() == size_count,
			"%d dlss, %d size signals in 40 steady frames" % [_dlss_signals.size() - dlss_count, _size_signals.size() - size_count])


func _test_no_camera() -> void:
	_dlss_signals.clear()
	_size_signals.clear()
	_camera.clear_current(false)
	await _frames(12)
	var upscaled: int = _status()["frames_upscaled"]
	await _frames(12)
	var s := _status()
	_check("without a current Camera3D nothing is upscaled", s["frames_upscaled"] == upscaled, "+%d frames" % (s["frames_upscaled"] - upscaled))
	_check("... so the upscaler is not 'active'", not s["active"] and not _lu.get_dlss_status().begins_with("active"), _lu.get_dlss_status())
	_check("... and the status says why", _lu.get_dlss_status() == "off: no 3D camera in the main viewport", _lu.get_dlss_status())
	_check("... the sizes are 0x0 and the scale 1", _lu.get_render_size() == Vector2i.ZERO and _lu.get_target_size() == Vector2i.ZERO
			and _lu.get_render_scale() == 1.0, "%s %s %.2f" % [_lu.get_render_size(), _lu.get_target_size(), _lu.get_render_scale()])
	_check("... and both signals said so once", _dlss_signals == [[false, "off: no 3D camera in the main viewport"]]
			and _size_signals == [[Vector2i.ZERO, Vector2i.ZERO]], "%s %s" % [_dlss_signals, _size_signals])
	_camera.make_current()
	_check("with the camera back it is active again", await _wait_active(true), _lu.get_dlss_status())
	await _frames(8)


func _test_user_change() -> void:
	# The game changes the root viewport's scaling while the upscaler has it: the upscaler keeps its
	# slot, and what the game set (not what was there before the takeover) comes back afterwards.
	root.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	root.scaling_3d_scale = 0.77
	await _frames(20)
	_check("the upscaler keeps its slot after the game changed the viewport's scaling",
			root.scaling_3d_mode == Viewport.SCALING_3D_MODE_FSR2 and is_equal_approx(root.scaling_3d_scale, 0.5)
			and await _wait_active(true), "mode %d scale %.3f, %s" % [root.scaling_3d_mode, root.scaling_3d_scale, _lu.get_dlss_status()])
	_lu.dlss_enabled = false
	await _frames(6)
	_check("the game's own scaling mode and scale are restored, not the values from before the takeover",
			root.scaling_3d_mode == Viewport.SCALING_3D_MODE_BILINEAR and is_equal_approx(root.scaling_3d_scale, 0.77),
			"mode %d scale %.3f" % [root.scaling_3d_mode, root.scaling_3d_scale])
	_check("disabled: the status says so", _lu.get_dlss_status() == "off: disabled (dlss/enabled is off)", _lu.get_dlss_status())
	root.scaling_3d_scale = 1.0


func _test_give_back() -> void:
	# The project's own setting is FSR2 at exactly the scale the upscaler uses (Performance: 0.5).
	_lu.dlss_enabled = false
	await _frames(4)
	root.scaling_3d_mode = Viewport.SCALING_3D_MODE_FSR2
	root.scaling_3d_scale = 0.5
	await _frames(12)
	var live := await _turn_difference()
	_lu.dlss_enabled = true
	_check("the upscaler takes over a viewport that is already in FSR2 at its scale", await _wait_active(true), _lu.get_dlss_status())
	await _frames(20)
	var fsr2_frames: int = _status()["fsr2_frames"]
	_lu.dlss_enabled = false
	await _frames(12)
	var s := _status()
	_check("given back: the viewport is in the project's FSR2 mode at its scale",
			not s["viewport_taken_over"] and root.scaling_3d_mode == Viewport.SCALING_3D_MODE_FSR2 and is_equal_approx(root.scaling_3d_scale, 0.5),
			"mode %d scale %.3f" % [root.scaling_3d_mode, root.scaling_3d_scale])
	var after := await _turn_difference()
	_check("given back: the 3D image is live again (Godot re-configured its buffers)", live > 2.0 and after > live * 0.5,
			"mean difference of a 40 degree turn: %.2f before the takeover, %.2f after the give-back" % [live, after])
	_check("the upscaler stayed out of Godot's FSR2 frames", _status()["fsr2_frames"] == fsr2_frames and not _status()["active"],
			"fsr2 frames %d -> %d" % [fsr2_frames, _status()["fsr2_frames"]])
	root.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
	root.scaling_3d_scale = 1.0
	await _frames(4)


func _test_auto() -> void:
	var screen := DisplayServer.screen_get_size()
	if screen.x < 1920 or screen.y < 1080:
		print("SKIP Auto across a resize  (the display is %s: no output of 1920x1080 or more)" % screen)
		return
	_lu.dlss_quality = _lu.DLSS_QUALITY_AUTO
	_lu.dlss_enabled = true
	await _frames(20)
	_check("Auto below 1920x1080: off, with the reason", not _status()["active"] and _lu.get_dlss_status().begins_with("off: Auto: output below 1920x1080"),
			_lu.get_dlss_status())
	for round in 2:
		DisplayServer.window_set_mode(DisplayServer.WINDOW_MODE_FULLSCREEN)
		var on := await _wait_active(true, 300)
		_check("Auto at %s (round %d): active" % [screen, round + 1], on and _lu.get_target_size() == Vector2i(root.get_visible_rect().size),
				_lu.get_dlss_status())
		DisplayServer.window_set_mode(DisplayServer.WINDOW_MODE_WINDOWED)
		DisplayServer.window_set_size(SIZE)
		var off := await _wait_active(false, 300)
		await _frames(20)
		_check("Auto back at %s (round %d): off again" % [SIZE, round + 1], off and not _status()["active"]
				and _lu.get_dlss_status().begins_with("off: Auto"), _lu.get_dlss_status())
	_lu.dlss_quality = _lu.DLSS_QUALITY_PERFORMANCE


# Stretch mode "viewport" with a base size below 1920x1080 in a window of 1080p or more: the window's
# size says "upscale", the render buffers' real target size says "off". One takeover finds that out;
# after it Auto must stay off (it used to take over and give back every few frames, for ever).
func _test_auto_stretched() -> void:
	var screen := DisplayServer.screen_get_size()
	if screen.x < 1920 or screen.y < 1080:
		print("SKIP Auto with a stretched viewport  (the display is %s: no window of 1920x1080 or more)" % screen)
		return
	_lu.dlss_enabled = false
	await _frames(4)
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_VIEWPORT
	root.content_scale_size = Vector2i(1152, 648)
	DisplayServer.window_set_mode(DisplayServer.WINDOW_MODE_FULLSCREEN)
	await _frames(30)
	_dlss_signals.clear()
	_lu.dlss_quality = _lu.DLSS_QUALITY_AUTO
	_lu.dlss_enabled = true
	await _frames(60)
	var takeovers: int = _status()["takeovers"]
	var signals := _dlss_signals.size()
	await _frames(120)
	var s := _status()
	_check("Auto with a stretched sub-1080p viewport settles on off (no take-over / give-back loop)",
			s["takeovers"] == takeovers and not s["active"] and not s["viewport_taken_over"]
			and _lu.get_dlss_status().begins_with("off: Auto") and _dlss_signals.size() == signals,
			"takeovers %d -> %d in 120 frames, %d status signals, %s" % [takeovers, s["takeovers"], _dlss_signals.size() - signals,
					_lu.get_dlss_status()])
	DisplayServer.window_set_mode(DisplayServer.WINDOW_MODE_WINDOWED)
	DisplayServer.window_set_size(SIZE)
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
	_lu.dlss_quality = _lu.DLSS_QUALITY_PERFORMANCE
	await _frames(20)


func _test_failure() -> void:
	await _frames(60)
	var s := _status()
	_check("the failure is reported", s["failed"] and "pipeline could not be created" in s["error"], "failed %s, error '%s'" % [s["failed"], s["error"]])
	_check("a failed upscaler is not 'active'", not s["active"] and s["frames_upscaled"] == 0, _lu.get_dlss_status())
	_check("the status names the failure", _lu.get_dlss_status().begins_with("off: the upscaler failed and was switched off: "), _lu.get_dlss_status())
	_check("the viewport is given back", not s["viewport_taken_over"] and root.scaling_3d_mode != Viewport.SCALING_3D_MODE_FSR2,
			"mode %d scale %.3f" % [root.scaling_3d_mode, root.scaling_3d_scale])
	var difference := await _turn_difference()
	_check("the 3D image is live (Godot renders it itself)", difference > 2.0, "mean difference of a 40 degree turn: %.2f" % difference)
	_check("it stays switched off", not _status()["active"] and not _status()["viewport_taken_over"])
