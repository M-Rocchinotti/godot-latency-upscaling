#!/usr/bin/env python
"""Mutation checks: prove that the tests catch the bugs they are meant to catch.

Each mutation re-introduces one bug (or removes one safeguard), rebuilds what it affects, runs
the suite that should catch it and expects that suite to FAIL. Sources are restored afterwards,
also on Ctrl+C, and the binaries are rebuilt from the clean sources at the end.

    python tests/run_mutations.py              # all mutations
    python tests/run_mutations.py sequencer    # only mutations whose name contains a word

Builds run with one compile job to keep the machine responsive. Unit-level mutations take
seconds; engine-level ones rebuild the DLL and run a Godot suite (about a minute each).

Outcomes: CAUGHT (suite failed), SURVIVED (suite passed: a test gap), INVALID (the mutant did not
compile), STALE (the original text is no longer in the file: update the mutation), NEEDS RUNTIME
(only a check that needs NVIDIA's runtime can catch it, and the runtime is not fetched here, as in
a clean clone: not run, and not counted as caught or as a survivor).
Exit code 0 only if every mutation that ran was caught.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = [sys.executable, str(ROOT / "tools" / "build.py")]

PATCH = "src/vk/device_patch.cpp"
SEQ = "src/reflex/frame_sequencer.cpp"
STATS = "src/reflex/latency_stats.cpp"
SETTINGS = "src/core/settings.cpp"
NAME = "src/hook/loader_name.cpp"
IAT = "src/hook/iat_patch.cpp"
JITTER = "src/dlss/jitter.cpp"
REFLEX = "src/reflex/reflex_ll2.cpp"
LL2 = "src/reflex/ll2_patches.cpp"
DISPATCH = "src/vk/dispatch.cpp"
SINGLETON = "src/godot/latency_upscaling.cpp"
BOOT = "src/godot/bootstrap.cpp"
ENTRY = "src/register_types.cpp"
UPSCALER = "src/godot/upscaler.cpp"
REF_GLSL = "src/godot/reference_upscaler_glsl.h"
INTERCEPTOR = "src/vk/marker_interceptor.cpp"
NATIVE = "src/upscale/native_reference.cpp"
CUT = "src/upscale/camera_cut.cpp"
PROJECT_ID = "src/dlss/project_id.cpp"
FILL = "src/godot/velocity_fill.cpp"
RUNTIME_GD = "addons/latency_upscaling/nvidia_runtime.gd"
FETCH = "tools/fetch_nvidia_sdk.py"
CAMERA = "src/upscale/camera_constants.h"
LIMITER = "src/reflex/frame_limiter.h"

# (name, file, original text, mutated text, suite: "unit", "export" (tests/run_export.py) or a
# tests/run_all.py --only word)
MUTATIONS = [
    # --- pure modules, caught by the C++ unit tests ---
    ("patch: timeline struct not prepended", PATCH,
     "\t\t*prepend_flag = true;\n", "\t\t*prepend_flag = false;\n", "unit"),
    ("patch: in-place edits not restored", PATCH,
     "\t\t*edit.field = edit.old_value;\n", "\t\t(void)edit;\n", "unit"),
    ("patch: duplicate extensions", PATCH,
     "\t\tif (!present) {\n\t\t\tadded_.push_back(wanted);", "\t\tif (true) {\n\t\t\tadded_.push_back(wanted);", "unit"),
    ("patch: Vulkan 1.2 struct ignored", PATCH,
     "\t\t// both be in a chain, so an existing 1.2 structure is the one to edit.\n\t\tif (auto *v12 = mutable_in_chain<VkPhysicalDeviceVulkan12Features>(chain,\n\t\t\t\t\tVK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)) {",
     "\t\t// both be in a chain, so an existing 1.2 structure is the one to edit.\n\t\tif (auto *v12 = mutable_in_chain<VkPhysicalDeviceVulkan12Features>(chain,\n\t\t\t\t\tVK_STRUCTURE_TYPE_MAX_ENUM)) {", "unit"),
    ("sequencer: present IDs may repeat", SEQ,
     "render_id_ <= last_presented_", "render_id_ < last_presented_", "unit"),
    ("sequencer: skipped draw leaves simulation open", SEQ,
     "\tif (sim_id_ != 0) {\n\t\temit(sim_id_, Marker::SimulationEnd);\n\t\tsim_id_ = 0;\n\t\tflash_pending_ = false;",
     "\tif (sim_id_ != 0) {\n\t\tsim_id_ = 0;\n\t\tflash_pending_ = false;", "unit"),
    ("sequencer: RENDERSUBMIT_END sent twice", SEQ,
     "\t\temit(render_id_, Marker::RenderSubmitEnd);\n\t\trender_end_sent_ = true;\n\t}\n\temit(render_id_, Marker::PresentStart);",
     "\t\temit(render_id_, Marker::RenderSubmitEnd);\n\t}\n\temit(render_id_, Marker::PresentStart);", "unit"),
    ("sequencer: flash after SIMULATION_END", SEQ,
     "\tif (flash_pending_) {\n\t\temit(id, Marker::TriggerFlash);\n\t\tflash_pending_ = false;\n\t}\n\temit(id, Marker::SimulationEnd);",
     "\temit(id, Marker::SimulationEnd);\n\tif (flash_pending_) {\n\t\temit(id, Marker::TriggerFlash);\n\t\tflash_pending_ = false;\n\t}", "unit"),
    ("stats: frames in flight counted", STATS,
     "r.gpu_render_end_us != 0 && r.gpu_render_end_us >= r.sim_start_us", "r.gpu_render_end_us >= 0", "unit"),
    ("settings: any frame-rate limit accepted", SETTINGS,
     "\treturn fps_limit == 0.0 || (fps_limit >= MIN_FPS_LIMIT && fps_limit <= MAX_FPS_LIMIT);", "\treturn true;", "unit"),
    ("settings: later layers do not win", SETTINGS,
     "\tfor (const SettingsLayer &layer : layers) {", "\tfor (const SettingsLayer &layer : std::vector<SettingsLayer>(layers.rbegin(), layers.rend())) {", "unit"),
    ("loader name: directory not stripped", NAME,
     "\t\t\tbase = p + 1;\n", "\t\t\t(void)p;\n", "unit"),
    ("iat: restore does nothing", IAT,
     "\t\twrite_pointer(slot.slot, slot.original);\n", "\t\t(void)slot;\n", "unit"),
    ("jitter: pixels not halved", JITTER,
     "\tout.x = halton(index, 2) * 0.5f;", "\tout.x = halton(index, 2);", "unit"),
    ("settings: environment override values not parsed", SETTINGS,
     "\t\t\tnumber = std::strtod(value.c_str(), &parse_end);", "\t\t\tnumber = 0.0;", "unit"),
    # Invisible on the reference driver at run time (sleep and reports work without them), so the
    # structures are guarded by unit tests.
    ("ll2: swapchain without latency mode", LL2,
     "\tlatency_.latencyModeEnable = VK_TRUE;", "\tlatency_.latencyModeEnable = VK_FALSE;", "unit"),
    ("ll2: submissions not tagged", LL2,
     "\t\tcopies_[i].pNext = &tags[i];\n", "", "unit"),
    ("ll2: present ID not attached", LL2,
     "\tinfo_.pNext = &id_info_;\n", "", "unit"),
    # --- engine level, caught by the Godot suites ---
    ("reflex: extension not requested", REFLEX,
     "\trequest.add_extension(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);\n", "", "reflex"),
    ("reflex: sleep never called", SINGLETON,
     "\tconst bool slept = device->sleep();\n", "\tconst bool slept = false;\n", "reflex"),
    ("reflex: SIMULATION_END never sent", SINGLETON,
     "\tconst uint64_t frame_id = sequencer.end_simulation();", "\tconst uint64_t frame_id = 0;", "reflex"),
    ("reflex: present ID repeated (validation layer)", LL2,
     "\tids[index] = present_id;", "\tids[index] = 1;", "validation"),
    # --- the reviewer's round-1/round-2 mutations, verbatim (dlss_review/r2/extra_mutations.py) ---
    ("R1 every window's swapchain gets latency mode (fake driver)", REFLEX,
     "\t\tif (tracked_surface_ != VK_NULL_HANDLE && info->surface != tracked_surface_) {", "\t\tif (false) {", "unit"),
    ("R1 every window's swapchain gets latency mode (second native window)", REFLEX,
     "\t\tif (tracked_surface_ != VK_NULL_HANDLE && info->surface != tracked_surface_) {", "\t\tif (false) {", "reflex"),
    ("R1 proxy returns hooks for names the loader lacks", DISPATCH,
     "\tif (real == nullptr) {\n\t\treturn nullptr; // keep the loader's \"not available\" answers\n\t}\n", "", "unit"),
    ("R1 swapchain retry reuses the retired oldSwapchain", REFLEX,
     "\t\tretry.oldSwapchain = VK_NULL_HANDLE;\n", "", "unit"),
    ("R1 no unpatched vkCreateDevice retry", DISPATCH,
     "\t\t\tlog::warning(\"%s\", note.c_str());\n\t\t\tresult = L.next.CreateDevice(physical_device, info, allocator, device);",
     "\t\t\tlog::warning(\"%s\", note.c_str());", "fallback"),
    ("R2 sleep takes the swapchain lock exclusive again (fake driver)", REFLEX,
     "\t\t// has no other writer.\n\t\tstd::shared_lock lock(swapchain_mutex_);",
     "\t\t// has no other writer.\n\t\tstd::unique_lock lock(swapchain_mutex_);", "unit"),
    ("R2 local devices patched like the main device", DISPATCH,
     "\t\tis_main = !L.main_device_created;", "\t\tis_main = true;", "reflex"),
    # --- own ---
    ("lock: present-lock waits never counted", REFLEX,
     "\t\thot_.present_lock_waits_over_1ms.fetch_add(1, std::memory_order_relaxed);\n", "", "unit"),
    ("sleep: reported sleep time excludes vkLatencySleepNV", REFLEX,
     "	const double slept_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sleep_start).count();",
     "	const double slept_ms = 0.0;", "unit"),
    ("retry: swapchain not retried without latency mode", REFLEX,
     "\t\tresult = next(device, &retry, allocator, swapchain);\n",
     "\t\t(void)retry; // retry removed\n", "fallback"),
    ("tracking: main-window surface guard inverted", REFLEX,
     "\t\tif (tracked_surface_ != VK_NULL_HANDLE && info->surface != tracked_surface_) {",
     "\t\tif (tracked_surface_ != VK_NULL_HANDLE && info->surface == tracked_surface_) {", "reflex"),
    ("loader: pass-through returns null instead of the real loader", DISPATCH,
     "\t\t\treturn real; // pure pass-through: the host owns this reference to the real loader\n",
     "\t\t\treturn nullptr;\n", "fallback"),
    ("safety: version check removed", BOOT,
     "} else if (major != 4 || minor != 7) {", "} else if (false) {", "fallback"),
    ("safety: late load not dormant", ENTRY,
     "\tif (lu::boot_state().late_load) {", "\tif (false) {", "late load"),
    # --- Phase 2: the FSR2 slot and its conventions (tests/upscaler_tests.gd) ---
    ("upscale: jitter sign X inverted", UPSCALER,
     "constexpr float JITTER_SIGN_X = 1.0f;", "constexpr float JITTER_SIGN_X = -1.0f;", "upscaler"),
    ("upscale: motion vectors ignored", REF_GLSL,
     "\tvec2 velocity = texture(velocity_tex, uv).xy * params.motion_sign;",
     "\tvec2 velocity = texture(velocity_tex, uv).xy * 0.0;", "upscaler"),
    ("upscale: takeover leaves Godot's FSR2 in place", UPSCALER,
     "\t\tconfig->set_scaling_3d_mode(RenderingServer::VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL);",
     "\t\tconfig->set_scaling_3d_mode(RenderingServer::VIEWPORT_SCALING_3D_MODE_FSR2);", "upscaler"),
    # --- Phase 2: command-buffer interception (marker dispatch replaced by the native recording) ---
    ("interceptor: marker dispatch also runs (fake driver)", INTERCEPTOR,
     "\tsubstituted_.fetch_add(1, std::memory_order_relaxed);\n}",
     "\tsubstituted_.fetch_add(1, std::memory_order_relaxed);\n\tnext_.dispatch(command_buffer, x, y, z);\n}", "unit"),
    ("interceptor: marker dispatch also runs (image test)", INTERCEPTOR,
     "\tsubstituted_.fetch_add(1, std::memory_order_relaxed);\n}",
     "\tsubstituted_.fetch_add(1, std::memory_order_relaxed);\n\tnext_.dispatch(command_buffer, x, y, z);\n}", "upscaler"),
    ("interceptor: host state not re-bound", INTERCEPTOR,
     "\trestore(command_buffer, state);\n\t{\n", "\t{\n", "unit"),
    ("interceptor: state not re-bound before a declined dispatch (review r4)", INTERCEPTOR,
     "\trestore(command_buffer, state);\n\t{\n",
     "\tif (recorded) {\n\t\trestore(command_buffer, state);\n\t}\n\t{\n", "unit"),
    ("interceptor: dynamic offsets dropped on re-bind", INTERCEPTOR,
     "\t\t\t\tstatic_cast<uint32_t>(bind.dynamic_offsets.size()),", "\t\t\t\t0u,", "unit"),
    ("interceptor: marker still tracked after another compute pipeline", INTERCEPTOR,
     "\t\tif (tracked_.erase(command_buffer) != 0) {", "\t\tif (false) {", "unit"),
    ("native: sampled images declared GENERAL (fake device)", NATIVE,
     "infos[i].imageLayout = sampled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;",
     "infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;", "unit"),
    ("native: sampled images declared GENERAL (validation layer)", NATIVE,
     "infos[i].imageLayout = sampled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;",
     "infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;", "validation"),
    ("native: job id not sent with the marker", UPSCALER,
     "\t\tparams.job = job_counter_;", "\t\tparams.job = 0;", "upscaler"),
    ("native: command hooks not enabled before the instance", "src/godot/bootstrap.cpp",
     "\t\tvk::enable_command_interception();\n\t\tvk::register_feature(&upscale_feature);", "\t\tvk::register_feature(&upscale_feature);", "upscaler"),
    # --- Phase 2: DLSS plumbing that runs without an RTX GPU ---
    ("dlss: NGX extensions not checked", "src/dlss/dlss_feature.cpp",
     "\t\tif (!offers(caps, hidden_extensions, name)) {", "\t\tif (false) {", "unit"),
    ("dlss: old drivers accepted", "src/dlss/dlss_feature.cpp",
     "driver.major < MIN_DRIVER_MAJOR ||", "false &&", "unit"),
    ("dlss: recorder evaluates without the job", "src/dlss/dlss_recorder.cpp",
     "\tif (job == 0 || slot.job != job || provider_ == nullptr ||", "\tif (provider_ == nullptr ||", "unit"),
    ("dlss: a failed evaluation drops the marker dispatch", "src/dlss/dlss_recorder.cpp",
     "\t\tstats_.last_error = error;\n\t\treset_owed_ = true;\n\t\treturn false;",
     "\t\tstats_.last_error = error;\n\t\treset_owed_ = true;\n\t\treturn true;", "unit"),
    ("device patch: private data not prepended", PATCH,
     "\t\t\trequest_bit(nullptr, &prepend_private_data);", "\t\t\t(void)prepend_private_data;", "unit"),
    ("device patch: queues always from the first capable family", PATCH,
     "\t\t\tif (best < 0 || extra < best_extra) {", "\t\t\tif (best < 0) {", "unit"),
    ("device patch: host queue priorities dropped", PATCH,
     "\t\t\t\tpriorities.assign(info.pQueuePriorities, info.pQueuePriorities + info.queueCount); // the host's own",
     "\t\t\t\tpriorities.assign(info.queueCount, 0.5f);", "unit"),
    ("streamline chain: private data not requested", "src/dlss/streamline.cpp",
     "\trequest.features.private_data = true;\n\treturn true;", "\treturn true;", "unit"),
    # --- Phase 2 gate, review r4: camera cuts, sky motion, licence record, minors ---
    ("cut: a turn is never a cut", CUT,
     "\tif (thresholds.max_angle_degrees > 0.0 && rotation_angle_degrees(previous, current) > thresholds.max_angle_degrees) {",
     "\tif (false) {", "unit"),
    ("cut: a camera switch is not a cut", CUT,
     "\tif (camera_switched) {\n\t\treturn CutReason::CameraSwitch;", "\tif (false) {\n\t\treturn CutReason::CameraSwitch;", "unit"),
    ("cut: the distance threshold is inclusive", CUT,
     "> thresholds.max_distance) {", ">= thresholds.max_distance) {", "unit"),
    ("cut: a mirrored basis counts as a rotation", CUT,
     "|| mirrored_a != mirrored_b) {", ") {", "unit"),
    ("settings: a cut angle over 180 accepted", SETTINGS,
     "value < 0.0 || value > 180.0) {", "value < 0.0) {", "unit"),
    ("project id: the RFC 9562 variant not set", PROJECT_ID,
     "\tb[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80); // variant 10xx (RFC 9562)\n", "", "unit"),
    ("project id: trailing characters accepted", PROJECT_ID,
     "\treturn pos == id.size();", "\treturn true;", "unit"),
    ("cuts: a camera switch keeps the history", UPSCALER,
     "snap.camera_serial != view.camera_serial, snap.cut_thresholds);", "false, snap.cut_thresholds);", "upscaler"),
    ("cuts: the new camera is only tracked after its first frame", UPSCALER,
     "\tif (Window *root = tree != nullptr ? tree->get_root() : nullptr) {\n\t\ttrack_camera(root, false); // update() verifies the effect list once per iteration\n\t}",
     "\t(void)tree;", "upscaler"),
    ("cuts: reset_dlss_history() ignored", "src/godot/upscaler.h",
     "\tvoid reset_history() { request_reset(ResetReason::Api, -1); }", "\tvoid reset_history() {}", "upscaler"),
    ("fill: the sky keeps Godot's zero motion", FILL,
     "\tif (depth == 0.0 || params.mode == 1u) {", "\tif (params.mode == 1u) {", "upscaler"),
    ("fill: the previous camera is not used", UPSCALER,
     "\tconst bool use_previous = view.have_previous_camera && !view.reset;", "\tconst bool use_previous = false;", "upscaler"),
    ("fill: the jitter stays in the projection", UPSCALER,
     "\tframe.projection = without_jitter(scene->get_cam_projection(), ndc_x, ndc_y);",
     "\tframe.projection = scene->get_cam_projection();", "upscaler"),
    ("fill: previous -> current instead of current -> previous", FILL,
     "previous.xy / previous.w * 0.5 + 0.5 - uv", "uv - (previous.xy / previous.w * 0.5 + 0.5)", "upscaler"),
    ("signature: an unsigned interposer is loaded", "src/dlss/streamline.cpp",
     "\tif (!verify_nvidia_signature(interposer)) {", "\tif (false) {", "fallback"),
    ("project id: one fixed ID for every project", BOOT,
     "\t\tg_state.dlss_project_id = dlss::project_id_from_digest(digest.ptr());",
     "\t\tg_state.dlss_project_id = \"0a1c5b38-6e3f-4d7a-9c21-4b8e5f2d7a90\";", "fallback"),
    ("licence: a text that is not the pinned file is shown", RUNTIME_GD,
     "\tif actual != expected:\n\t\treturn \"the text is not", "\tif false:\n\t\treturn \"the text is not", "nvidia runtime"),
    ("licence: an acceptance without who is recorded", RUNTIME_GD,
     "\tif str(acceptance.get(\"accepted_by\", \"\")).strip_edges() == \"\" or", "\tif false and", "nvidia runtime"),
    ("licence: the fetch tool records itself as accepting", FETCH,
     "        \"accepted_by\": acceptance[\"accepted_by\"],", "        \"accepted_by\": \"command line (--accept-nvidia-licences)\",",
     "nvidia runtime"),
    ("licence: --show-licences prints a text that is not the pinned file", FETCH,
     "        if actual != expected:\n            raise ValueError(f\"the text at", "        if False:\n            raise ValueError(f\"the text at",
     "nvidia runtime"),
    ("export: no warning when the plugin is off", "addons/latency_upscaling/nvidia_runtime_export_check.gd",
     "\tif reason != \"\":\n\t\tpush_warning(", "\tif false:\n\t\tpush_warning(", "export"),
    # --- review r5: the reviewer's surviving probes, and the tests added for them ---
    ("cuts: the settings' thresholds are not applied (review r5)", SINGLETON,
     "\tUpscaler::get().set_cut_thresholds(upscale::CutThresholds{ s.dlss_cut_angle_degrees, s.dlss_cut_distance });",
     "\t(void)0;", "upscaler"),
    ("cuts: the upscaler's frame_pre_draw handler not connected (review r5)", SINGLETON,
     "\t\trs->connect(\"frame_pre_draw\", callable_mp(this, &LatencyUpscaling::on_upscaler_pre_draw));", "\t\t(void)rs;",
     "upscaler"),
    ("fill: the uniform set is not rebuilt after a re-configuration (review r5)", FILL,
     "\tif (!uniform_set_.is_valid() || !rd->uniform_set_is_valid(uniform_set_)) {", "\tif (!uniform_set_.is_valid()) {",
     "upscaler"),
    ("fill: the texture is not created again after a re-configuration (review r5)", FILL,
     "\tif (!filled.is_valid()) {", "\tif (!filled.is_valid() && !uniform_set_.is_valid()) {", "upscaler"),
    ("loader override: the host keeps the real loader", DISPATCH,
     "\t\t\t\tcomplete = from_override = fill_next(L.loader_override, next, commands, commands_complete);",
     "\t\t\t\tcomplete = from_override = false;", "validation"),
    # --- 1.0.0: Frame Generation's camera constants, the fallback frame limiter, the optical-flow drop ---
    ("camera constants: near and far swapped", CAMERA,
     "\tout.z_near = 1.0f + an != 0.0f ? bn / (1.0f + an) : 0.0f;\n\tconst float z_far = an > 0.0f ? bn / an : CAMERA_FAR_UNBOUNDED;",
     "\tout.z_near = an > 0.0f ? bn / an : 0.0f;\n\tconst float z_far = 1.0f + an != 0.0f ? bn / (1.0f + an) : CAMERA_FAR_UNBOUNDED;",
     "unit"),
    ("frame limiter: a wait is added to a frame the Reflex sleep paced", LIMITER,
     "\tif (reflex_slept || interval_us == 0 || last_frame_start_us == 0) {",
     "\tif (interval_us == 0 || last_frame_start_us == 0) {", "unit"),
    ("device patch: the optical-flow drop ignores the graphics bit", PATCH,
     " || (properties.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 ||\n\t\t\t\t\tproperties.queueCount != 1) {",
     " ||\n\t\t\t\t\tproperties.queueCount != 1) {", "unit"),
]


# Mutations only a check with NVIDIA's runtime installed (addons/latency_upscaling/bin/nvidia/) can
# catch: the Streamline pass-through validation run and the export test's runtime checks.
NEEDS_RUNTIME = {
    "export: no warning when the plugin is off",
    "loader override: the host keeps the real loader",
}
RUNTIME = ROOT / "addons" / "latency_upscaling" / "bin" / "nvidia" / "sl.interposer.dll"


# Mutations deliberately not run: no test can observe them; the reason is documented and they are
# listed so the report stays honest (docs/ARCHITECTURE.md, "Test coverage of the layer").
REVIEW_ONLY = [
    ("R1 surface destruction not forwarded", REFLEX, "\t\tdevice->forget_surface(surface);",
     "a single-window Godot game never destroys and re-creates its main surface mid-session"),
]


def build(target: str) -> bool:
    proc = subprocess.run(BUILD + [target, "-j", "1"], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return proc.returncode == 0


def suite_fails(suite: str) -> bool:
    if suite == "unit":
        proc = subprocess.run([str(ROOT / "build" / "unit_tests" / "unit_tests.exe")], capture_output=True, text=True)
    elif suite == "export":
        proc = subprocess.run([sys.executable, str(ROOT / "tests" / "run_export.py")], cwd=ROOT,
                              capture_output=True, text=True, encoding="utf-8", errors="replace")
    else:
        proc = subprocess.run([sys.executable, str(ROOT / "tests" / "run_all.py"), "--only", suite], cwd=ROOT,
                              capture_output=True, text=True, encoding="utf-8", errors="replace")
    return proc.returncode != 0


def read(path: Path) -> str:
    with open(path, encoding="utf-8", newline="") as f:  # no newline translation: restore byte-exact
        return f.read()


def write(path: Path, text: str) -> None:
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def run(name: str, rel: str, old: str, new: str, suite: str) -> str:
    path = ROOT / rel
    original = read(path)
    if original.count(old) != 1:
        return "STALE"
    try:
        write(path, original.replace(old, new))
        if not build("tests" if suite == "unit" else "debug"):
            return "INVALID"
        return "CAUGHT" if suite_fails(suite) else "SURVIVED"
    finally:
        write(path, original)


def main(argv: list[str]) -> int:
    words = [a for a in argv if not a.startswith("-")]
    selected = [m for m in MUTATIONS if not words or any(w in m[0] for w in words)]
    if "--check" in argv:  # only verify that every mutation still applies, without building
        stale = [m[0] for m in selected if read(ROOT / m[1]).count(m[2]) != 1]
        for name in stale:
            print(f"STALE     {name}")
        print(f"{len(selected) - len(stale)}/{len(selected)} mutations apply")
        return 1 if stale else 0
    for name, rel, old, reason in REVIEW_ONLY:
        if not words or any(w in name for w in words):
            present = read(ROOT / rel).count(old) == 1
            print(f"{'REVIEW' if present else 'STALE':<9} {name}  (not run: {reason})")
    outcomes = []
    try:
        for name, rel, old, new, suite in selected:
            if name in NEEDS_RUNTIME and not RUNTIME.exists():
                outcome = "NEEDS RUNTIME"
                print(f"{outcome:<9} {name}  [{suite}]  (not run: NVIDIA's runtime is not fetched here)", flush=True)
                outcomes.append(outcome)
                continue
            outcome = run(name, rel, old, new, suite)
            outcomes.append(outcome)
            print(f"{outcome:<9} {name}  [{suite}]", flush=True)
    finally:
        # Leave clean binaries behind whatever happened above.
        restored = build("tests") and build("debug")
        print("binaries rebuilt from clean sources" if restored else "WARNING: rebuilding clean binaries failed")
    caught = outcomes.count("CAUGHT")
    need_runtime = outcomes.count("NEEDS RUNTIME")
    ran = len(outcomes) - need_runtime
    print(f"\nmutations: {caught} caught, {ran - caught} not caught"
          + (f", {need_runtime} need the NVIDIA runtime (not run)" if need_runtime else ""))
    return 0 if caught == ran and restored else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
