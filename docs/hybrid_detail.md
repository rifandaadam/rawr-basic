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

## Chroma noise: why the binned base as reference keeps it

**Symptom.** The merge should average 17 clean DCG frames onto the binned 50 MP base and leave
chroma noise at DCG level. It does that for luma, but chroma stays visibly noisy, and the noise
tracks the base frame, not the DCG burst. The merge arithmetic is correct; the *choice of
reference* is what keeps the base's chroma noise in the output.

**The merge is anchor-based, not a symmetric average.** It stores only the difference of each
companion *from the reference*:

- `native/multiframe/merge_hdrplus/shaders/hdrq_merge.comp:174`
  `outFt += spectrumScale * (1 - weight) * (aligned - ref)`
- `native/multiframe/merge_hdrplus/shaders/hdrq_backward_dft.comp`
  `dRe = frames * refFt + ft`, then `/(frames * 64 * scale)`

So output ≈ `ref + (1/N) * sum((1 - w_i) * (aligned_i - ref))`. The reference term is `1`, **not
`1/N`**: a companion only dilutes its own noisy bin, it cannot dilute the reference's. Where the
weight saturates, `(1 - w)` is 0, the companion is discarded and the bin is *exactly* the
reference pixel.

**Where the weight saturates.** `hdrq_merge.comp:156`
`w = d^2 / (d^2 + magnitudeNorm * motionNorm * 16 * 18 * sigma^2)`, with `kWienerNoise = 16`
(`native/multiframe/pipeline/src/HdrPlusRecorder.cpp:235`). A large difference `d` between the
base and a DCG frame drives `w -> 1` and rejects the companion.

Chroma is the weakest signal in the burst: the R and B sites have the lowest SNR, so on the 50 MP
base their per-pixel noise is largest. The DCG frames are clean but at DCG exposure, so at a
chroma site the difference `d` between base and DCG is dominated by the base's own chroma noise.
That is the largest `d` in the image, so `w` saturates first exactly where the base is noisiest.
The 17 DCG frames get rejected in the chroma bins and the base's chroma survives at its own
noise level. Luma has a smaller `d` (pixels are more correlated between the two exposures), so
`w` stays low, companions blend, and luma looks clean. That asymmetry *is* the symptom.

**Two things stop the noise model from rescuing it:**

- The burst noise fit is collapsed to one scalar across the four CFA sites.
  `native/multiframe/pipeline/src/AndroidBurstCoordinator.cpp:697-701` sets
  `alpha = .25 * (slopeBySite[0] + ... + [3])` (and likewise `beta`), and `hdrq_merge.comp:138`
  derives one `sigma^2` per tile from the reference RMS and applies it to every channel. If the
  chroma sites are noisier than that mean, `w` is under-estimated there and saturates sooner.
- The hybrid path has **no chroma denoise at all**. `nativeRgb` is only true for Rexture
  (`MfsrCaptureJob.cpp:215`, `tuning.mergeAlgorithm == kMergeAlgorithmRexture`), so the hybrid
  HDR+ Quality merge goes through `outputAdapter.preparePackedCfa`
  (`MfsrCaptureJob.cpp:948`), not `prepareRgb`/`SiteChromaParams`. Nothing smooths chroma after
  the merge.

**Is the base the wrong reference?** For noise, yes — but swapping it alone is a trap. With a DCG
frame as reference the merge lives in that frame's coordinates and its chroma is clean, so the
base becomes a noisy *companion* that the gate correctly rejects. The catch: the detail injection
(stage 5) maps base↔merged by geometry, not by the alignment shift the merge computed. With a
handheld base displaced relative to the DCG reference, the injection would not know that shift
and would halo / double edges. Making the base a companion needs the alignment shift fed into the
injection; that is the work behind option D below.

**Options, cheapest first:**

- **A. Denoise the base's chroma before the merge.** Chroma at 12.5 MP is low frequency, so a
  light denoise on the binned base is enough. That shrinks `d` at the chroma sites, the
  companions blend, and chroma comes from the DCG burst. Geometry unchanged, merge unchanged.
- **B. Per-channel noise instead of a scalar.** Pass `slopeBySite[j]`/`offsetBySite[j]` straight
  into `hdrq_merge` (its RGBA channels already match the site order set by `hdrq_to_rgba`). If
  the hypothesis holds, this alone drops `w` at the chroma sites and blends the base at `1/18`.
  Small change, directly measurable.
- **C. Split luma and chroma.** Merge the base-as-reference for luma, take chroma from a
  DCG-as-reference merge. Cleanest result, most work.
- **D. DCG as reference + feed the alignment shift into the injection.** Best quality, most code.
- **E. Make the merge symmetric** (weight the reference too, possibly pinned). Structural change
  to `hdrq_merge` / `hdrq_backward_dft`.

**Recommendation / next experiment.** First decide whether this is calibration or structure:
temporarily swap the reference to one DCG frame and leave everything else alone, then look at
chroma. Chroma clean immediately ⇒ structural, prioritise **B** then **A**. Chroma still dirty ⇒
the problem is the noise model or alignment, not the reference choice. **B** is the first
implementation: it is a few lines, changes no geometry, and its effect is visible in the
`estimatedNoise` log and in the DNG's chroma.

### Option B, implemented

The noise model is now per CFA site end to end instead of a scalar mean:

- `AndroidBurstCoordinator.cpp` (in `runHdrPlusFrequency`) passes `slopeBySite` / `offsetBySite`
  through instead of `0.25 * sum(...)`. `setNoise` in `HdrPlusRecorder.h` takes
  `std::array<float, 4>` for each.
- `hdrq_mismatch.comp` and `hdrq_merge.comp` declare `vec4 noiseSlope; vec4 noiseOffset;`. The
  arithmetic was already `vec4` (`p.noiseSlope * max(signal - black, 0) + p.noiseOffset`), so only
  the declaration type changed; both shaders' RGBA channels are the 2x2 cell's sites, which is the
  order the burst fit uses (`noise_estimate.comp` writes sites 0..3 as `(x&1, y>>1)`).
- Push constants are mirrored in `HdrPlusRecorder.cpp` (`float noiseSlope[4]`). In
  `hdrq_merge.comp` the two `vec4`s sit first so the C++ struct needs no padding assumptions
  (`FreqMergePc` = 72 B); `MismatchPc` keeps its leading `ivec2`s and is 68 B, which the existing
  `hdrplus_energy_gate_vulkan_test` exercises through the real shader.
- New log line `MULTIFRAME_NOISE_SITES slope=.../.../.../... offset=.../.../.../...`, printed only
  when the burst fit succeeded, so the per-site spread is visible on device.
- `hdrplus_energy_gate_vulkan_test` gained a case that pins the behaviour: 4x the variance on all
  four sites must halve the displacement statistic (measured 1.01 → 0.50), and a *skewed* noise
  vector (4x on site 0 only) must read differently from the same mean applied uniformly
  (measured 0.89 vs 0.76). A shader that collapsed the `vec4` to one scalar would make those two
  runs identical.

Build with the pipeline tests on (they are off by default):

```sh
cmake -S native/multiframe/pipeline -B tmp/pipeline-check -G Ninja \
      -DCMAKE_BUILD_TYPE=Debug -DRAW_GPU_PIPELINE_BUILD_TESTS=ON
cmake --build tmp/pipeline-check -j"$(nproc)"
(cd tmp/pipeline-check && ctest --output-on-failure)
```

**Caveat this exposed — the burst fit mixes exposures on the hybrid path.** `estimateNoiseFromBurst`
(`AndroidBurstCoordinator.cpp:363`) fits from the reference and the *next index* frame
(`ref + 1`), with no exposure normalization: `noise_estimate.comp` only divides by each frame's own
black/white. On the hybrid path the reference is the binned base (dynamic levels, mode 1) and every
neighbour is a DCG frame, so the "difference of two independent frames" it models is really
*signal difference + noise*, i.e. it over-reads variance where the two exposures disagree. That
inflates the fitted slope/offset per site — which is the safe direction for rejection here, but it
means these numbers are not a clean sensor profile, and the `hybrid_detail.md` stage-6 statement
"its low-frequency noise comes from the merge" inherits that error. Also note
`MfsrCaptureJob.cpp:1150+` is the *other* consumer of this fit (JPEG chroma denoise), so any fix
changes that path too. The honest follow-up is a same-exposure fit for the merge (use two DCG
frames, or normalize the pair before the fit), while the base stays the reference.

### Option B measured on the 17U

One `3.2x 50DCG` shot, default tuning, 29 support frames + base:

```
HYBRID_BURST requested=29 profileLimit=1
HYBRID_BURST support=29 base=1 total=30 cap=30 requested=29
MULTIFRAME_MERGE_TIMING frames=30 noiseBurst=1 slope=0.000420944 offset=3.11079e-06
MULTIFRAME_NOISE_SITES slope=0.0006108/0.0002716/0.0002721/0.0005293
                       offset=3.775e-06/2.183e-06/2.166e-06/4.319e-06
HYBRID_DETAIL alpha mean=0.671 p10=0.368 p90=0.899
MULTIFRAME_HYBRID_DETAIL gain=1.50 raw=8160x6144 merged=4080x3072
MULTIFRAME_CFA_JPEG tag=hybrid_jpeg success=1
```

Sites are RGGB (`hdrq_to_rgba` order), so site 0/3 are the chroma sites:

| Site | slope | vs green |
|---|---|---|
| R | 6.108e-4 | **2.25x** |
| G1 | 2.716e-4 | 1.00x |
| G2 | 2.721e-4 | 1.00x |
| B | 5.293e-4 | **1.95x** |

This is the hypothesis confirmed numerically: the chroma sites are ~2x noisier than the greens.
The scalar that was passed before this change is the plain mean of the four, `4.209e-4`, so the
chroma variance was under-estimated by ~45% and `w = d^2 / (d^2 + 16 * 18 * sigma^2)` saturated
too high exactly where the reference is noisiest. Per site, `sigma^2` at the chroma sites is now
correct, so `w` drops and the DCG companions blend at `1/30` instead of being rejected.

**What this proves and what it does not.** It proves the merge now *receives* the right per-site
noise model, and that the build runs the whole hybrid path end to end. It does **not** yet prove
the output chroma is cleaner: that capture wrote JPEG only (the output format was JPEG) and the
device dropped off adb before a DNG shot could be taken. The remaining check is a DNG capture and
a flat-patch chroma variance comparison against a build without this change (`git stash`).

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
- **Chroma noise comes from the base, not the burst** — see "Chroma noise: why the binned base as
  reference keeps it". The anchor-based merge (reference weight is `1`, not `1/N`) plus the base
  being the noisiest chroma source means the DCG companions are rejected precisely in the chroma
  bins. Option **B** (per-site noise, see "Option B, implemented") is in the tree and measured:
  the chroma sites really are ~2x noisier than the greens, which the old scalar mean hid. Still
  open: a DNG capture to confirm the output chroma is cleaner, then option **A** (base-chroma
  denoise) if it is not. The structural fix remains a DCG reference plus the alignment shift fed
  into the injection (option **D**).
- **The hybrid burst fit mixes exposures.** `estimateNoiseFromBurst` compares the reference with
  `ref + 1` and does not normalize exposure, so on this path it compares the mode-1 base with a
  DCG frame. The per-site ratios are meaningful, the absolute profile is not. Fix by fitting on
  two DCG frames (or normalizing the pair) while the base stays the reference — and remember
  `MfsrCaptureJob.cpp:1150+` also consumes this fit for the JPEG chroma denoise.
- The hybrid base is the *sharpest* frame near the press, not necessarily the reference the merge
  would pick on its own. `pressWindowBase` handles the full-size burst; the hybrid path takes the
  single allowed frame. This is also why the base currently *is* the reference; that choice is
  what the chroma investigation above questions.
- Memory: the 50 MP base (100 MB) is resident through the merge, and after Step 3 two DNGs at
  50 MP are written per shot (~44 MB base, ~79 MB merged). Both could be trimmed if a device
  rejects the allocation.
- 50 MP *streaming* (full-size as the viewfinder stream) still has no working AF on this HAL, so
  the hybrid path always works from a binned preview.
