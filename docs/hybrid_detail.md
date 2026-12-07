# Experiment: 50 MP hybrid detail (DCG 12.5 MP merge + 50 MP detail injection)

Working notes for the branch `experiment/50mp-details-dcg-12.5mp`. **Status: full pipeline
works on the device.** Read this before changing anything in the hybrid path.

The experiment answers one question: can a 50 MP still get the noise of a 12.5 MP ten-frame
DCG merge while keeping its own resolute detail? The answer is yes, on the Xiaomi 17 Ultra,
but the merge is different work than the existing full-size burst, so the path is separate
from it and opt-in through its own lens.

## The idea

A 50 MP still is one frame: sharp, but noisy, and the sensor switches to mode 1 for that one
frame only. The DCG preview stream (mode 6) is already running at 4080x3072 at 16 fps and
those frames are far cleaner per-pixel. So:

1. Freeze N binned DCG frames from the viewfinder ring (the same ring every other lens uses).
2. Take one full-size 50 MP frame and bin a copy of it 2x to the ring's geometry.
3. Merge the DCG frames **plus the binned base** at 12.5 MP with HDR+ Quality.
4. Inject the base's high frequencies back onto the merged result at 50 MP.

The binned base is in the merge as the reference frame, so the merge is registered to the 50 MP
still rather than to an arbitrary DCG frame, and step 4 only has to move high frequencies that
the merge already agrees with at cell scale.

Result: 50 MP DNG/JPEG, DCG-level low-frequency noise, 50 MP detail. Not a pixel-perfect 50 MP
merge — the detail above the 12.5 MP cell grid comes from a single frame, which is what the
alpha gate exists to control.

## Pipeline, stage by stage

### 1. Preview ring on a full-size lens

`configureFullSize` used to set `fullSizeOnly_` and return, so a 50 MP lens had no binned
preview frames. It now allocates the viewfinder ring at the binned preview geometry exactly like
any other lens, and the realtime pipeline keeps its RAW copies whenever the active profile route
has a full-size photo stream (`multiframeEnabled` decided from the route, not the live stream).

Cost: ~830 MB of GPU memory at the normal 12.5 MP capacity. That is the price of having a
normal ring on a full-size lens.

### 2. The trigger: `profileUsesDcgPreview()`

`SessionStillCapture` sends a lens to `prepareHybridBurst` when the route has a full-size
capture **and** `profileUsesDcgPreview()`. That function only looks for a `current_mode` key with
value 6 in **Request** scope. The lens *name* is irrelevant — any lens carrying that key takes the
hybrid path, and a lens without it always takes the plain full-size path.

This is why the hybrid configuration lives in its own profile (`3.2x 50DCG`) instead of on
`3.2x 50MP`. `3.2x 50MP` is back to the plain single-mode 50 MP still with
`mergeFrameLimit` 30; `3.2x 50DCG` is that plus the mode-6 request key and `mergeFrameLimit` 1.
Its raw stream also pins static levels 1024/16383, because DCG frames report black 1024 with a
10-bit white level and would otherwise render the preview white (the photo stream keeps the
lens's dynamic levels).

### 3. Burst assembly: `SessionEngine::prepareHybridBurst`

- `supportWanted = min(maxFrames, kMaxBurstFrames - 1)`, `maxFrames` from the multiframe
  tuning (Settings → Multiframe), never a constant. Fewer than 2 support frames → 0 (no burst).
- `freezeSupportFrames(supportWanted)` takes the ring snapshot. The **reference** ends up being
  the base frame, not the newest ring frame.
- One full-size frame through `waitBurstFrame` (extracted from `prepareFullSizeBurst`, so the
  wait/match half is shared and the lease handling is unchanged).
- The base's packed RAW16 is copied to the host once (needed for the detail stage later), then
  binned **on the GPU** (`ReducedRaw`, `photoReduced` context) with `waitReady` + `takeOutput`:
  no readback, the binned image stays a `VkImage` owned by `FrozenBurst::recoveryImages`.
- The full-size packed pixels are kept in `FrozenBurst::hybridBasePacked` (+ `hybridBaseMetadata`)
  until the merge finishes. ~100 MB resident through the merge.
- `hybridSupport = true` makes `MultiframeCaptureCoordinator` force
  `kMergeAlgorithmHdrPlusQuality`: the DCG frames and the base have different exposures, so the
  equal-exposure Rexture must not be used.
- Budget: `support + base <= kMaxBurstFrames (30)`, trimming support first, then base.
  On the 17U default: `HYBRID_BURST support=17 base=1 total=18 cap=30 requested=17`.

### 4. Merge

Unchanged merge, run at the binned geometry with `base` as the reference frame. Its output is
**not RGB**: `hdrp_finalize.comp` writes the site's own normalized CFA value into every channel
(`vec4(v, v, v, 1)`). Every consumer of the hybrid merge has to rebuild per-channel values and
luma from 2x2 merged cells — do not sample it as a demosaiced image.

### 5. Detail injection: `hybrid_detail/HybridDetailGpu`

```
out = bilinear_cell(merged channel) + gain * alpha * hp
alpha = pow( exp(-(motion/tau)^2) * hpVar / (hpVar + floor), alphaPower )
hp    = base_luma - gaussian(base_luma, sigma)
```

Five compute passes on the CFA grid (one 50 MP value per sensor site), strip-tiled so a 50 MP
result never needs a second full-size image:

| Pass | Shader | Work |
|---|---|---|
| 1 | `hybrid_detail_motion.comp` | cell-grid motion gate (merged luma vs binned base green) |
| 2 | `hybrid_detail_hp.comp` | optional light bilateral denoise, then Gaussian high-pass of base luma |
| 3 | `hybrid_detail_blur.comp` | two separable blur passes (motion map) |
| 4 | `hybrid_detail_stats.comp` | histogram → `floor = floorFactor * median(hpVar)`, `tau = motion p75` |
| 5 | `hybrid_detail_apply.comp` | output strips, `kStripRows = 512`, read back per strip |

Geometry: a merged pixel covers a 2x2 base block, a merged 2x2 cell covers a 4x4 base block.
The motion gate is computed at that cell grid (3.1 MP at 50 MP) and averages the block's eight
green samples. A Gaussian low-pass is used, **never a guided filter** — the prototype showed the
guided variant dragging the base's noise into the result.

Defaults (`HybridDetailGpu::Params`): `sigma` 2.0, `alphaPower` 0.7, `detailGain` 1.5,
`floorFactor` 0.1, `denoiseRange` 0.02, `motionPercentile` 0.75, `denoiseBase` on.

### 6. Outputs

- **Base DNG** is written from `hybridBasePacked` at the full 8160x6144 geometry
  (`MULTIFRAME_BASE_FULL`), not from the merge arena.
- **Merged DNG** is the detail-injected CFA in widened 16-bit codes (black/white multiplied by
  `sixteenBitCodeScale(white)` so white maps to 65535). Its colour and low-frequency noise come
  from the merge, so the base profile's noise model is scaled by the burst averaging
  (`mergedNoiseVarianceScale`); HDR+ Quality is an exposure-weighted mean and has a closed form.
- **JPEG** is developed from that same injected CFA (`hybridJpegFrame` → `SingleFrameCaptureDevelop`)
  with the burst's tonemap and noise metadata.
- If the injection fails it throws, is caught, and the plain 12.5 MP merge outputs stay in place
  (`MULTIFRAME_HYBRID_DETAIL_FAIL`).

## Kill switch and gain override

```sh
adb shell setprop debug.rawr.hybrid_detail 0        # plain 12.5 MP merge, no injection
adb shell setprop debug.rawr.hybrid_detail_gain 2.0 # gain override, default 1.5, valid 0..4
```

Both are read per capture in `hybridDetailPlanFor()`. A non-finite or out-of-range gain falls
back to the default; `0` is a valid A/B value. The decision itself is a pure function
(`HybridDetailPlan.h`) with no Vulkan and no Android, pinned by `hybrid_detail_plan_test`.

Note the kill switch turns off the **injection**, not the hybrid burst: the capture still runs
the DCG+base merge and the base DNG still comes from `hybridBasePacked`. Turning off the *lens*
is what reverts to the legacy path, and with `debug.rawr.hybrid_detail=0` the base DNG goes back
to 12.5 MP because the base is then read from the merge arena.

## Files

| Path | Role |
|---|---|
| `app/src/main/cpp/camera/profiles/xiaomi_17_ultra.json` | `3.2x 50DCG` lens (mode-6 request key, `mergeFrameLimit` 1); `3.2x 50MP` restored |
| `app/src/main/cpp/session/SessionEngine.cpp` | `prepareHybridBurst`: freeze + full-size wait + GPU bin |
| `app/src/main/cpp/session/SessionStillCapture.cpp` | chooses the hybrid path from `profileUsesDcgPreview()` |
| `app/src/main/cpp/camera/NativeCameraController.cpp` | `profileUsesDcgPreview()` |
| `app/src/main/cpp/capture/multiframe/MultiframeCaptureCoordinator.cpp` | ring allocation, HDR+ Quality for hybrid |
| `app/src/main/cpp/capture/multiframe/FrozenBurst.h` | `hybridSupport`, `hybridBasePacked`, `hybridBaseMetadata` |
| `app/src/main/cpp/capture/multiframe/hybrid_detail/` | `HybridDetailGpu`, `HybridDetailPlan.h`, 5 shaders |
| `app/src/main/cpp/capture/multiframe/mfsr/MfsrCaptureJob.cpp` | base DNG, injection call, hybrid JPEG, DNG widening |
| `tools/dcg_merge_prototype.py` | stage-1..2 reference (bin, align, weighted merge, guided upsample) |
| `tools/hybrid_detail_prototype.py` | stage-3 reference, the arithmetic the GPU stage must match |
| `tests/native/hybrid_detail_plan_test.cpp` | the injection decision (host, no Vulkan) |
| `tests/native/hybrid_detail_check.cpp` | the GPU stage against the CPU prototype (needs a Vulkan device) |

## Testing on the device

Two lenses to compare, both under the 3.2x button:

```sh
# expected: HYBRID_BURST, HYBRID_DETAIL, MULTIFRAME_HYBRID_DETAIL, source=hybrid detail=1, hybrid_jpeg
./scripts/ui seq "app" "tap 'capture_lens_3.2x 50MP'" "wait capture_lens_3.2x 50DCG_variant" \
                 "tap capture_lens_3.2x 50DCG_variant" "tap capture_shutter"

# expected: MULTIFRAME_STRIPS, source=r32f detail=0, strip_jpeg, and ZERO HYBRID_DETAIL lines
./scripts/ui seq "app" "tap 'capture_lens_3.2x 50MP'" "wait capture_lens_3.2x 50MP_variant" \
                 "tap capture_lens_3.2x 50MP_variant" "tap capture_shutter"
```

Single quotes around a selector with a space are required: `seq` runs each step through
`shlex.split`, so `tap capture_lens_3.2x 50MP` becomes two arguments and fails with
`not found: capture_lens_3.2x`.

The lens row auto-closes 3 s after the last interaction, and `scripts/ui tap` dumps the hierarchy
before tapping, so on a slow dump the sheet is gone by the time the tap lands. If a variant tap
does nothing, use raw `adb shell input tap <x> <y>` twice: once for the group, once for the
variant (~700 ms apart). The variant row scrolls sideways, so read the coordinates from a dump
each time instead of assuming fixed ones.

Log lines to grep:

```sh
adb logcat -d -s RawrCamNative:* | rg 'HYBRID_BURST|HYBRID_DETAIL|MULTIFRAME_HYBRID_DETAIL|MULTIFRAME_BASE_FULL|MULTIFRAME_DNG_16BIT|MULTIFRAME_CFA_JPEG|BURST_DNG_DONE'
```

Host tests:

```sh
ctest --test-dir tmp/host-gcc13 -R 'hybrid_detail|builtin_route_golden|camera_profile'
./tmp/host-gcc13/hybrid_detail_check <base.dng>        # one arg: synthetic identity merge
./tmp/host-gcc13/hybrid_detail_check <base.dng> <merged.dng>  # two args: a real pair
```

`hybrid_detail_check` with two arguments needs a **50 MP base and a 12.5 MP merge** (it asserts
`base == 2 * merged`). That pair no longer exists in a shipped capture: the base DNG is 50 MP and
the merged DNG is 50 MP too. Use the one-argument identity mode (it bins the base itself) or an
older capture from before the base DNG went full size. Do not "fix" the assertion — it is what
verifies the geometry mapping.

`builtin_route_golden_test` compares every built-in lens against
`tests/fixtures/camera/builtin_routes.txt`. Adding a lens changes the fixture; regenerate it only
when the route change is intended:

```sh
./tmp/host-gcc13/builtin_route_golden_test --write tests/fixtures/camera/builtin_routes.txt
```

## Measured on the 17U

`3.2x 50DCG`, default tuning, the session that validated this branch:

```
HYBRID_BURST support=17 base=1 total=18 cap=30 requested=17
HYBRID_DETAIL alpha mean=0.654 p10=0.038 p90=0.903 hpMedian=3.405e-06 tau=0.0292 motionMean=0.0204
HYBRID_DETAIL ms motion+hp+blur=262.6 stats=28.5 apply=152.2
MULTIFRAME_HYBRID_DETAIL gain=1.50 raw=8160x6144 merged=4080x3072 ms=1149.4
MULTIFRAME_DNG_16BIT scale=64.062 white=65535 source=hybrid detail=1
MULTIFRAME_CFA_JPEG tag=hybrid_jpeg success=1 totalMs=5805.8
BURST_DNG_DONE <.dng>     writeMs=591.7    (50 MP base, 8160x6144)
BURST_DNG_DONE <_MF18.dng> writeMs=1537.3   (50 MP injected, 8160x6144)
```

The injection costs ~1.1 s of GPU wall time on top of the merge; the whole shot lands around
12-13 s with the 17-frame burst.

Plain `3.2x 50MP` on the same build, same scene:

```
MULTIFRAME_STRIPS count=2 totalMs=17312.8
MULTIFRAME_DNG_16BIT scale=64.062 white=65535 source=r32f detail=0
MULTIFRAME_CFA_JPEG tag=strip_jpeg success=1
```

Zero `HYBRID_DETAIL` lines. The 200 MP lenses (`4.3x 200>50`, `200 SF`) were re-shot and stayed on
the strip path: `planHybridDetail()` refuses a strip merge because the merged CFA only exists on
the host as stitched strips.

Prototype numbers from the first captures (static phone): alpha mean 0.54 (p10 0.06, p90 0.87),
result Laplacian variance 6.8e-5 against 4.6e-4 for the base and 1.5e-5 for a plain bilinear
upsample. That ratio is the acceptance target: above a plain upsample, below the single frame.

## Gotchas hit while building this

- **The 12.5 MP JPEG block must not run after the hybrid JPEG exists.** That block ends with
  `std::move(mergedJpeg)`, which moves `outputFd` out of the object; the hybrid render then called
  the writer with `fd=-1` → `JPEG_UHDR_REJECTED` → `hybrid_jpeg_writer_start_rejected`. The guard
  is `if (jpegRequested && !hybridJpegFrame)`. The single-shot path *falls back* to plain JPEG on
  that error while the hybrid path *reports failure*, which is what made the asymmetry visible.
- **Merge output is CFA, not RGB** (see stage 4). Sampling it as RGB silently gives a grey,
  checkerboard-free image that looks plausible and is wrong.
- **Readback in front of the shutter is too slow.** A probe that read all 17 ring frames to host
  took ~1948 ms (one GPU copy + fence per frame). Hence: keep the ring on the GPU and upload only
  the binned base.
- **The base geometry for the DNGs comes from `hybridBaseMetadata`**, not from the merge arena's
  `ctx.rawWidth/rawHeight` — the merge runs at 4080x3072 while the outputs are 8160x6144.
- **A hybrid burst must merge as HDR+ Quality.** With different exposures, Rexture produces
  visible seams on moving content.

## Open questions / next steps

- Calibrate `detailGain` properly. 1.5 is a starting point from the prototype, not a measured
  optimum; there is no objective target for "as resolute as the base, as clean as the merge".
- The alpha gate uses `tau = motion p75` and `floor = 0.1 * median(hpVar)` for every scene.
  Scenes with a small moving subject probably want a different percentile than fully static ones.
- The hybrid base is the *sharpest* frame near the press, not necessarily the reference the merge
  would pick on its own. `pressWindowBase` handles the full-size burst; the hybrid path takes the
  single allowed frame.
- Memory: the 50 MP base (100 MB) is resident through the merge, and after Step 3 two DNGs at
  50 MP are written per shot (~44 MB base, ~79 MB merged). Both could be trimmed if a device
  rejects the allocation.
- 50 MP *streaming* (full-size as the viewfinder stream) still has no working AF on this HAL, so
  the hybrid path always works from a binned preview.
