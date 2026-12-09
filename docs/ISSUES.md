# Known issues

## 1. Reflex shows no latency reduction on the RTX 5080 (open)

**Symptom.** With the addon on an RTX 5080 (driver 591.86), `get_reflex_status()` is `active` and
every mode (Off / On / On + Boost) reaches the driver (`reflex_mode` follows), but the measured
latency `sim_start -> gpu_end` (`get_latency_stats().sim_start_to_gpu_end_ms`, from
`vkGetLatencyTimingsNV`) is the same in all three modes: about **23 ms**, over two rounds of 360
frames each. Reflex On is expected to lower latency when the GPU is the bottleneck; here it does
not.

**Where the data comes from.** The game Hollow Front (`E:\crater-zombie-fps`), an exported release
build with this addon, run through `tools/rtx_dlss_test.py` (which drives `tools/rtx_remote.py`),
Havana's boulevard, the Ultra graphics tier so the GPU is the bottleneck (GPU ~5.6 ms of ~5.9 ms
frames), V-Sync off, 2026-09-26:

| Reflex | latency sim->gpu-end (ms, median) | p95 | frame interval (ms) |
|---|---|---|---|
| Off | 23.3 | 26.6 | 5.93 |
| On | 23.4 | 24.4 | 5.89 |
| On + Boost | 23.5 | 24.4 | 5.97 |

(Round two agreed within 0.3 ms.) The reference GTX 1080 (README "Reflex results") DID show a gain
there: 50 -> 41 ms (-18 %), and its own breakdown found the dominant interval to be
**present_end -> gpu_start, ~27 ms, cause not established** (README's note). The RTX numbers are
consistent with that same gap dominating and swamping any Reflex sleep, but the stage breakdown was
not captured on the RTX in these runs.

**Caveat — the measurement must be redone at a window no larger than the screen.** These RTX runs
used a 3440x1440 window on a 2560x1080 screen. A window larger than the display can be clamped or
composited in ways that distort present/scanout timing, so these numbers are not a clean basis for
a conclusion. A re-measure at <= the screen (1920x1080 or 2560x1080 borderless), recording the
Reflex sleep time and the full stage breakdown (simulation / render submit / present /
present_end->gpu_start / gpu render), is the next step. The probe (`crater-zombie-fps`
`tools/rtx_dlss_probe.gd`, `_reflex`) now records `reflex_sleep_ms`, `present_end_to_gpu_start_ms`
and `breakdown_ms` for exactly this. As of 2026-10-01 that run is pending: the RTX PC's preflight
reported a game running, so no window was opened.

**What it suggests so far.** Not established. The leading hypothesis from the GTX 1080 — a large,
unexplained present_end -> gpu_start wait that the Reflex sleep does not remove — would, if it also
holds on RTX, explain the flat latency: the sleep has nothing to shave because the frame is not
waiting where Reflex acts. Whether that gap is DWM composition (windowed), the swapchain present
mode, or the render graph's wait before each frame (`rendering_device_driver_vulkan.cpp` on the
GTX 1080) needs the breakdown above, plus a comparison of windowed vs. the game's borderless
fullscreen path, and ideally a run with V-Sync and VRR off confirmed on that monitor.

**Both machines sit at about four frames.** The GTX 1080 measured about 50 ms at 12.5 ms frames
with Reflex Off (4.0 frames; 3.2 with Reflex On), the RTX 5080 about 23 ms at 5.9 ms frames (about
4 frames) in every mode. A latency that scales with the frame time rather than being a fixed
number of milliseconds points at frames queued between the present call and the GPU, not at a
fixed wait.

**Hypotheses (none tested yet).**

1. Frames queue between `vkQueuePresentKHR` returning and the GPU starting them (the
   present_end -> gpu_start interval of the GTX 1080 breakdown), and the Reflex sleep on this path
   does not shorten that queue.
2. With DLSS enabled, Streamline's interposer sits in the present chain of the RTX runs (the
   GTX 1080 runs had none), and it changes the present timing or the way the driver attributes
   frames.
3. The driver does not sleep at all in those runs (the sleep is skipped, suspended or timing out),
   so On equals Off.
4. The window larger than the screen (the caveat above) distorted the result.

**Measurement plan, possible since 1.0.0.** `get_latency_stats()` now carries what the earlier
runs lacked, so one run per mode answers most of this:

- `present_end_to_gpu_start_ms` per Reflex mode: hypothesis 1 predicts that it dominates
  `sim_start_to_gpu_end_ms` and does not move with the mode.
- `sim_start_to_gpu_end_median_ms` / `_p95_ms` / `_max_ms`: the distribution over the same frames
  as the mean, so a few outliers cannot hide a shift.
- `sleeps`, `sleeps_skipped`, `sleep_timeouts` (and `reflex_sleep_ms`, `reflex_sleep_enabled`):
  hypothesis 3. `sleeps` must advance by about one per frame, the other two must not advance.
- Repeat with `latency_upscaling/dlss/enabled=false`, so NVIDIA's runtime is not loaded and
  Streamline's interposer is not in the chain (Reflex then runs on the plain `VK_NV_low_latency2`
  path, as on the GTX 1080): hypothesis 2.
- A window no larger than the screen, VSync off, GPU-bound, at least two rounds per mode:
  hypothesis 4.

Nothing of this has been run; the plan only became possible with the new statistics.

**Not a blocker for the game integration.** Reflex is correct where it helps (the GTX 1080); on the
RTX 5080 it is active and harmless. The game's settings expose it as NVIDIA asks and leave it On by
default. This issue is about the addon's latency result, not the integration.

## 2. Frame Generation crashed at vkCreateDevice on the RTX 5080 (fixed, verified on the RTX 5080)

**Symptom.** Phase 3 RTX bring-up on an RTX 5080 (driver 591.86): with Frame Generation **off** the
addon is validation-clean and R1 passed (DLSS_G supported, `numFramesToGenerateMax = 5`, i.e. up to
6x). With Frame Generation **on** the engine crashed deterministically at Vulkan device creation,
*before* Streamline initialised — the validation layer caught a spec-invalid `VkDeviceCreateInfo` on
the Frame Generation optical-flow-queue path:

- `VUID-vkCreateDevice-ppEnabledExtensionNames-01387` — a required device-extension dependency was
  missing: `VK_NV_optical_flow` was enabled without its dependencies.
- `VUID-VkDeviceCreateInfo-queueFamilyIndex-02802` — two `VkDeviceQueueCreateInfo` for the same
  `(queueFamilyIndex, flags)`.
- `VUID-VkDeviceCreateInfo-pQueueCreateInfos-06755` — a family's `queueCount` exceeded its limit.

**True cause (5080 diagnostic).** It is a **collision**, not an interposer double-add:

- Godot 4.7's `RenderingDeviceDriverVulkan` **blanket-creates one queue in every queue family 0-5**,
  including the optical-flow family (family 5 = `TRANSFER | SPARSE | OPTICAL_FLOW_NV`, `queueCount`
  1). It even calls `vkGetDeviceQueue(family 5)` and holds the handle, but never submits real work
  there (it has no optical-flow rendering — it just creates one per family).
- In Frame Generation mode Streamline's interposer (sl.dlss_g) appends **its own** optical-flow queue
  for family 5 in its downstream `vkCreateDevice`. Now there are two family-5 entries — Godot's and
  the interposer's — and 2 > 1 available → `VUID-...-queueFamilyIndex-02802` /
  `VUID-...-pQueueCreateInfos-06755` → the invalid `VkDeviceCreateInfo` → 0xC0000005. NVIDIA's docs
  say the optical-flow family is meant to be exclusive to Streamline's queue; Godot's blanket
  creation violates that. Streamline config cannot fix it (`DLSSGQueueParallelismMode` is a runtime
  `slDLSSGSetOptions` field, after device creation).
- A separate `01387`: `VK_NV_low_latency2` (added by the interposer for sl.reflex, since the addon
  declines LL2 in Frame Generation mode) was missing its required `VK_KHR_present_id`.

**Fix (`src/vk/device_patch.cpp`, `src/vk/dispatch.cpp`, `src/dlss/streamline.cpp`, `src/reflex/reflex_ll2.cpp`).**
- **Drop the collision.** When Frame Generation is permitted, `Streamline::request_device` sets
  `DeviceRequest::drop_optical_flow_queue`, and `DeviceCreatePatch` **removes Godot's
  `VkDeviceQueueCreateInfo` for the optical-flow family** from the forwarded `pQueueCreateInfos`
  (found from the physical device's `VkQueueFamilyProperties`). After the interposer appends its own,
  there is exactly one family-5 entry (count 1) → valid. Strictly guarded: only when
  `fg_permitted`, Streamline is the backend, and the family exists; Frame Generation off → the
  forwarded list is unchanged (byte-identical).
- **Keep Godot's held handle valid.** The dispatch layer wraps `vkGetDeviceQueue`
  (`enable_optical_flow_queue_remap`, handed out only when Frame Generation wants it): a request for
  the dropped optical-flow family is remapped to index 0 — the one queue that exists there (the
  interposer's). Godot does not submit to it, so this is purely defensive; every other family and
  Frame Generation off is a pass-through.
- **present_id for sl.reflex.** `ReflexFeature::request_device` enables `VK_KHR_present_id` and chains
  `VkPhysicalDevicePresentIdFeaturesKHR` in Frame Generation mode (but not `VK_NV_low_latency2`, no
  `Ll2Device`), so the interposer's `VK_NV_low_latency2` has its dependency (fixes 01387).
- `DeviceCreatePatch::add_queues` keeps the defensive dedupe-by-`(queueFamilyIndex, flags)` and
  `queueCount`-cap hardening. (The addon does not add `VK_NV_optical_flow`; the interposer enables it
  itself for its queue.)

**Also fixed alongside.** `get_max_frame_generation_multiplier()` was hardcoded to the
architecture guess (Blackwell = 4). When Frame Generation is available at runtime it now derives
from `slDLSSGGetState().numFramesToGenerateMax` (`numFramesToGenerateMax + 1`, so 5 -> 6x), falling
back to the architecture guess when the runtime value is not available. The dev-box behaviour
(unavailable -> 1) is unchanged.

**Status.** Collision fix in place and unit-tested: `device_patch` drops Godot's optical-flow-family
queue when `drop_optical_flow_queue` is set and reports the family; the dispatch layer remaps
`vkGetDeviceQueue` for it; `ReflexFeature` enables present_id (not LL2) in Frame Generation mode. The
generic dedupe/cap hardening still holds. Build + full suite green on the GTX 1080 with Frame
Generation off (pass-through byte-identical, validation clean). The fix's runtime path is RTX-only
(the interposer must be present), so the RTX windowed Frame-Generation-on probe is to be re-run — this
should finally let `vkCreateDevice` succeed with Frame Generation on.

**Verified (RTX 5080, driver 591.86, v0.3.0 FG milestone).** The windowed Frame-Generation-on run
succeeds: the device creates cleanly, Frame Generation is active (up to 6x), Reflex runs through
`sl.reflex`, DLSS Super Resolution stays intact, UI recomposition engages, and there is **no crash
and no device loss**. On the non-FG GTX 1080 the pass-through is byte-identical to Frame Generation
off. The crash is fixed; what remains is the low-severity validation-layer polish in issue 3 below.

## 3. Validation-layer messages under Frame Generation on the RTX 5080 (open, low severity)

**Symptom.** With Frame Generation **on** on an RTX 5080 (driver 591.86), a validation-layer run
reports a small, stable set of messages inside the Frame Generation path. They are **not** crash- or
device-level: the device creates cleanly, Frame Generation generates, DLSS Super Resolution and the
UI recomposition work, and there is no device loss (issue 2). They do **not** appear with Frame
Generation off (that path is validation-clean), and they were present **before** the HUD-less / UI
recomposition fix and are unchanged by it — so they are **independent of the HUD path**, not caused
by the HUD-less / UI-layer tagging.

The messages, and where each resource comes from:

- **`vkCmdDispatch` `VUID-vkCmdDispatch-magFilter-04553`** — a sampler with `magFilter = LINEAR` is
  used to sample an `R8G8_UINT` image (a motion / ID buffer) in a compute dispatch, and integer
  formats are not linearly filterable; alongside it a **storage-image format mismatch** is flagged
  (an image view as `R16G16B16A16_UNORM` over an `R16G16B16A16_SFLOAT` resource).
  - *Attribution.* The addon's own tagged motion vectors are the filled velocity copy, created as
    `R16G16B16A16_SFLOAT` (`src/godot/velocity_fill.cpp`, `src/godot/upscaler.cpp`), **not**
    `R8G8_UINT`, and the addon runs no compute dispatch that samples an `R8G8_UINT` buffer with a
    LINEAR sampler (its reference-upscaler dispatch samples the colour; DLSS-G replaces the marker
    dispatch with its own evaluation). The `R8G8_UINT` buffer and the dispatch are therefore
    **internal to NVIDIA's Streamline / DLSS-G** (`sl.dlss_g`) and **not fixable here**; the stated
    fix (a NEAREST sampler, or a filterable format) would be inside NVIDIA's code.
  - The storage-image format mismatch is the one item that **might** be touchable from the plugin
    side: the addon reports each tagged resource's `nativeFormat` from Godot's data format
    (`src/dlss/streamline.cpp`), so if DLSS-G builds its storage view from that, matching the format
    the addon reports could resolve it. Whether the mismatched view is the addon's reported format or
    a DLSS-G-internal view is **not established** from a static read; it needs a validation run that
    captures the offending `VkImageView`'s object chain. Treated as uncertain, not yet actionable.
- **`vkCmdCopyImage` `VUID-vkCmdCopyImage-aspect-06663`** paired with **`VkImageMemoryBarrier`
  `VUID-VkImageMemoryBarrier-oldLayout-01213`** — a copy target was created without
  `VK_IMAGE_USAGE_TRANSFER_DST_BIT` (so the copy region's aspect and the image's old layout do not
  validate for a transfer destination).
  - *Attribution.* The addon's **own** Super Resolution output already carries
    `VK_IMAGE_USAGE_TRANSFER_DST_BIT` (created with `TEXTURE_USAGE_CAN_COPY_TO_BIT`,
    `src/godot/upscaler.cpp`, added earlier to satisfy `VUID-vkCmdClearColorImage-image-00002`), so
    the faulting copy target is **not** the addon's SR output. Because these messages are present
    without the HUD path, the copy target is **internal to DLSS-G's Frame Generation present path**
    (NVIDIA's `sl.dlss_g` / the interposer) rather than a game-provided HUD-less / UI layer, and is
    therefore **not fixable here**. (Were it ever traced to a game-provided `SubViewport` texture, the
    fix would be game-side — create that texture with copy-to usage — still not the addon's.)

**Review result (1.0.0, by reading the code; no new RTX run).** The addon reports every tagged
image's true `VkFormat`: `nativeFormat` is the format of the RenderingDevice texture behind the
image (`src/dlss/streamline.cpp`, from `evaluate_image` in `src/godot/upscaler.cpp`), not a guess.
A wrongly reported `nativeFormat` is therefore ruled out as the cause of the storage-image format
mismatch; the mismatched view is built inside DLSS-G.

**Two experiments, not tried.** Both are cheap to try on an RTX GPU under the validation layer,
and neither is known to help:

1. Hand DLSS-G the motion vectors as an `RG16F` copy instead of the `RGBA16F` velocity copy, in
   case its `R16G16B16A16_UNORM` storage view is derived from the four-channel format.
2. Add `VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT` to the swapchain's
   `imageUsage` when Frame Generation is permitted, in case the copy target of
   `vkCmdCopyImage-06663` / `VkImageMemoryBarrier-01213` is a swapchain image.

**Severity and status.** Low, and open in 1.0.0. No crash, no device loss, no wrong output beyond
the documented present-only HUD ghosting; Frame Generation off is validation-clean (all as of the
0.3.0 runs). The rest of the messages are attributed to NVIDIA's Streamline / DLSS-G. A validation
run that captures the offending object handles is the next step to confirm the attribution.

## 4. RTX re-verification of 1.0.0 pending (open)

The development machine has a GTX 1080: Reflex really runs there, DLSS and Frame Generation do not.
The following changes of 1.0.0 are covered by unit tests of their decision logic and by code
review, and have **not** been run on an RTX GPU since 0.3.0:

- the present markers for `sl.pcl` in Frame Generation mode (`SlPresentHooks`);
- the startup permit depending on the runtime files (and on DLSS and the Forward+ renderer);
- `eOff` sent when upscaling stops (`flush_frame_generation_off`);
- the corrected camera constants (near, far, field of view, aspect; unit camera axes);
- the history reset carried over a frame DLSS did not evaluate (`carried_resets`);
- the `DLSSGStatus` texts;
- the HUD-less / UI images resolved only while Frame Generation is requested;
- the cached optimal render size (`slDLSSGetOptimalSettings` asked once per size and mode);
- the refusal under a separate render thread;
- the Quadro classification (no Quadro was ever available; unit-tested names only).

Also unverified on RTX, because they change what an active DLSS run reports: "active" only while
frames are upscaled, the give-back paths, and Reflex mode Off applied as On under Frame Generation.

**What to run on the RTX PC** (the commands of README "Demo and tests"; windowed runs need the
owner's agreement, `tools/rtx_remote.py`), and what to look for:

| Run | Look for |
|---|---|
| `python tools/rtx_remote.py session dlss_tests --window-ok -- --script res://tests/dlss_tests.gd` | all checks pass as with 0.3.0 (26 of 26 then); the status is "active (...)" during the image tests; `dlss_frames.carried_resets` stays 0 in a run without failed evaluations; the optimal render sizes per mode are the ones of 0.3.0 (README "DLSS results") |
| `python tools/rtx_remote.py session dlss_bench --window-ok -- --script res://tests/dlss_bench.gd -- --size=1920x1080` | GPU times in the range of the 0.3.0 table; no regression from the cached optimal size |
| Frame Generation windowed probe: `python tools/rtx_remote.py session fg_on --window-ok --env "GODOT_LATENCY_UPSCALING_SETTINGS=fg/enabled=1;fg/mode=1;dlss/quality=1" --env GODOT_LATENCY_UPSCALING_VERBOSE=1 -- --script res://tests/upscaler_run.gd -- --frames=300` | `LU_STATUS`: `frame_generation.permitted`, `available` and `active` true, `status` "active (Nx, ...)"; `reflex.active` true through `sl.reflex`; no `Unable to find 'common' constants` and no "common constants" warning in the Streamline log (the camera constants); no device loss |
| the same with `reflex/mode=0` added | `reflex.requested_mode` 0, `mode_raised_for_frame_generation` true while Frame Generation is active, Frame Generation still active (not "off: Reflex is not active"); with `fg/mode` switched to Off at run time (`frame_generation = 0`): `mode_raised_for_frame_generation` false and Reflex really off |
| the same with `--render-thread separate` | status "unavailable: Frame Generation needs the default render thread model"; DLSS Super Resolution and Reflex still work |
| the same with the four Frame Generation DLLs moved out of `bin/nvidia/` | status "unavailable: the NVIDIA Frame Generation runtime files are missing: ..."; `permitted` false; Reflex active on the `VK_NV_low_latency2` path (`VK_NV_low_latency2` among the device extensions the addon added) |
| a probe that reads `get_latency_stats()` under Frame Generation | `present_ms` non-zero (PRESENT_START / PRESENT_END reach `sl.pcl`), `sleeps` advancing, `sleep_timeouts` 0 |
| a probe that removes the current `Camera3D` for a second and restores it (a 2D menu) | the Frame Generation status goes to "off: needs a DLSS or DLAA upscaler ..." and `is_frame_generation_active()` to false, then back to "active (...)"; `frame_generation_status_changed` fires for both |
| validation layer: `python tools/rtx_remote.py deploy --validation-layer`, then the Frame Generation probe above with `--validation` and `-- --verbose` | no message beyond the set of issue 3; in particular none from the present path that 0.3.0 did not show (the present hook changes nothing in the present info) |

The last three rows before the validation run need a probe script that is not in the repository:
`tests/upscaler_run.gd` prints `get_status()` only, and the `tests/fg_probe.gd` named in
`docs/RTX_WINDOWED_RUNS.md` (0.3.0 runs) is not tracked. Until these runs are done and logged in
`docs/RTX_WINDOWED_RUNS.md`, no document may state that a 1.0.0 change was verified on an RTX GPU.

## 5. Known limits (open)

- **Frame Generation permitted, Streamline fails to load: no Reflex in that run.** A permitted
  Frame Generation keeps `VK_NV_low_latency2` out of the device, because Reflex is to run through
  `sl.reflex`. The permit checks that the runtime's files exist, but the runtime can still fail
  afterwards (the interposer's signature, `slInit`, Streamline's own GPU verdict, plugin functions
  that do not resolve). Then that run has neither Frame Generation nor Reflex; the status and a
  warning say so ("permitted, but the NVIDIA runtime could not be loaded ...: no Frame Generation
  and no Reflex in this run").
- **Separate render thread with Frame Generation permitted.** Frame Generation is refused there,
  but the permit was decided at startup, so Reflex still runs through `sl.reflex`, with frame
  tokens advanced on the main thread and read by the render thread.
- **`slFreeResources` is never called.** The function is resolved but not used: DLSS and DLSS-G
  resources are retained until shutdown (Frame Generation off is sent with
  `eRetainResourcesWhenOff`), also after DLSS is switched off at run time.
- **Stretched viewport: the first Auto decision uses the window size.** Until a frame was
  upscaled, the output size Auto decides with is the root window's size, not the render buffers'
  target size; with a stretch mode where the two differ, the first decision can be for the wrong
  size and is corrected with the first upscaled frame (if Auto means "off" for the window size,
  no frame is upscaled and it is not corrected). In the other direction (a window of 1080p or
  more around a smaller stretched viewport) that is one takeover and one give-back: the sampled
  target size is kept across the give-back and holds Auto off until the window's size changes.
  Godot has no public accessor for the root viewport's render-target size under a stretch mode
  (`Viewport::_get_size()` is internal, `get_visible_rect()` and the viewport texture's size are
  the 2D size), so the first decision cannot simply ask for it.
- **`SlPresentHooks` marks the first present of a frame only.** With several windows, the first
  `vkQueuePresentKHR` of a frame gets PRESENT_START / PRESENT_END, whichever window it is for;
  further presents of that frame get none. Frame Generation with more than one native window is
  untested.
