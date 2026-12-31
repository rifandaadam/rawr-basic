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

### 2. The trigger: the lens profile's merge route

`SessionStillCapture` sends a lens to `prepareHybridBurst` when the route has a full-size capture
**and** `profileUsesHybridMergeRoute()`. That reads `LensRoute::stillMergeRoute`, an explicit field
in the lens profile:

```json
"photo": { "width": 8160, "height": 6144, "mergeRoute": "hybridDcg" }
```

It used to look for a `current_mode` key with value 6 in **Request** scope. That was a vendor tag:
a different vendor never matches, and a lens that carries the key for another reason silently took
the hybrid path. The field is `standard` (default) or `hybridDcg`; `CameraProfileJson` rejects any
other value.

Two consequences of the field being explicit:

- A hybrid route needs **no** `mergeFrameLimit`. Its burst is support frames plus exactly one
  full-size base, so `fullSizeBurstLimit` is reported as 0 (unlimited) for it; stating `1` there
  would read as "single photos only" and disable the burst — which is exactly what happened until
  the route field existed.
- The merge menu follows the route. A lens whose route forces a merge shows only that merge and
  disables the choice (`StillMergeRoute::forcedMerge`, `MultiframeSettings.kt`), so a hybrid lens
  offers HDR+ Quality and nothing else. Adding another hybrid route means adding an enum value and
  its `forcedMerge`.

`3.2x 50DCG` is the hybrid profile; `3.2x 50MP` stays `standard` with `mergeFrameLimit` 30. The
hybrid raw stream also pins static levels 1024/16383, because DCG frames report black 1024 with a
10-bit white level and would otherwise render the preview white (the photo stream keeps the lens's
dynamic levels).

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
| `app/src/main/cpp/session/SessionStillCapture.cpp` | chooses the hybrid path from `profileUsesHybridMergeRoute()` |
| `app/src/main/cpp/camera/NativeCameraController.cpp` | `profileUsesHybridMergeRoute()` |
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

**The burst fit mixed exposures on the hybrid path — fixed by pair registration.** The old
`estimateNoiseFromBurst` fitted from the reference and the *next index* frame (`ref + 1`) with no
normalization at all: `noise_estimate.comp` divided only by each frame's own black/white. On this
path the reference is the binned base (mode 1) and every neighbour is a DCG frame, so the
"difference of two independent frames" was really *signal difference + noise* and the variance was
over-read wherever the two curves disagreed.

Two corrections now sit in front of the fit, both in `noise_estimate.comp` via push constants:

1. **Exposure gain, per site, from metadata** (`exposureGain`, the same ratio the merge applies to
   its companions). This covers AE drift and a plain exposure difference, and costs nothing extra.
2. **Photometric registration of the residual**, measured from the blocks themselves
   (`fitPairAffine`, `BurstNoiseEstimate.cpp`). It regresses the neighbour's block mean on the
   reference's, using one median anchor per brightness bin, so texture and moving edges do not
   steer it. A gain outside 0.5–2 is rejected as "not a curve difference". The first pass of
   `noise_estimate.comp` runs with the exposure gain only; the host then fits the residual affine
   and, if it is not the identity, runs the pass a second time with `neighbourGain =
   exposure * residual.gain`, `neighbourOffset = residual.offset`. Same-mode bursts fit an identity
   and keep the single pass, so the normal ZSL and Rexture paths are unchanged.

This is what catches the DCG knee: mode 6 is not an exposure ratio of mode 1, so no single gain
from metadata can line them up, but the pair's own blocks can.

`tests/native/burst_noise_fit_test.cpp` pins it on a synthetic pair on different curves
(`b = 1.35 * a + 0.01`, 2% within-block texture): the variance fit reads **+43.8%** high with no
registration and **-0.2%** after it. The test's target is the fit's own definition — the mean of
the two frames' variance in the reference's units, `0.5 * (vA + vB / gain^2)` — which is also
what `hdrq_merge` weights against.

Still true and worth knowing: the *absolute* numbers now describe the pair honestly, but they are
still a two-frame estimate of a 30-frame burst, and `MfsrCaptureJob.cpp:1150+` consumes the same
fit for the JPEG chroma denoise, so this change moves that path too (in the right direction: the
denoise was over-strong while the fit was inflated).

**Reading the device numbers.** Two new lines make the state visible per shot:

```
MULTIFRAME_NOISE_SITES slope=R/G1/G2/B offset=...
MULTIFRAME_NOISE_PAIR registered=0|1 gain=R/G1/G2/B offset=...
```

Two caveats when comparing runs, both of which cost time to learn:

- **Absolute slope is brightness-dependent.** A higher ISO or a brighter scene raises every site,
  so a run whose mean slope went up did not necessarily get worse. Compare the *ratio* of chroma
  to green within one shot, and better, read the per-site numbers from the same scene at the same
  ISO.
- **`MULTIFRAME_MERGE_TIMING slope=` is still the plain mean of the four sites** (an existing log,
  left alone), so it hides exactly the chroma/green split this work is about. Read
  `MULTIFRAME_NOISE_SITES`.

Measured so far (29 support + base, `3.2x 50DCG`): pre-registration R/G1/G2/B slope was
`0.000611/0.000272/0.000272/0.000529` (chroma 2.25x and 1.95x green); after the per-site model and
registration, a different scene read `0.000961/0.000687/0.000680/0.000977` — chroma 1.40x and
1.44x green. Different scene and ISO, so the levels are not comparable, but the chroma-to-green
ratio halving is the expected signature: the term registration removes was concentrated in the
chroma sites. `registered=1` in `MULTIFRAME_NOISE_PAIR` is what confirms the second pass ran.

### Chroma noise in the output files (DNG + JPEG capture)

A `3.2x 50DCG` shot with DNG + JPEG wrote both DNGs, so the result can be measured instead of
argued about. Method: read the *CFA plane* (`rawpy.raw_image`, no demosaic), split the four sites,
and take the standard deviation of the quietest 5% of 16x16 blocks (texture would otherwise count
as noise). The merged DNG is widened 16-bit (`scale=64.062`), so divide it by that to sit in the
base's 10-bit units.

Raw numbers (sigma, mean), merged already divided by 64.06:

| | base sigma | base mean | merged sigma | merged mean |
|---|---|---|---|---|
| R | 6.531 | 130.6 | 3.001 | 130.9 |
| G | 3.823 | 162.3 | 2.705 | 162.2 |
| B | 5.505 | 110.4 | 2.747 | 110.2 |

The means lining up after the scale (130.9/162.2/110.2 against 130.6/162.3/110.4) is the check
that the comparison is apples to apples at all: the widening is consistent and both files carry the
same signal.

**Do not compare absolute sigma across sites** — each site carries a different mean, so a bigger
sigma on R than on G says nothing. Normalize by the shot-noise expectation `sigma / sqrt(mean)`,
which is scale-free:

```
base   (single 50 MP frame)   R/G 1.90   B/G 1.75
merged (hybrid, 30 frames)    R/G 1.23   B/G 1.23
```

That is the deliverable. Excess chroma relative to luma drops from 1.90x to 1.23x, and the merged
R and B agree exactly (1.23/1.23), which is what a correct per-site model should produce. Absolute
reduction, same units: chroma 6.531 -> 3.001 (2.18x) and 5.505 -> 2.747 (2.00x), luma 3.823 ->
2.705 (1.41x). Luma gains less because the detail injection puts a single frame's high frequencies
back on top, which is the whole design.

`MULTIFRAME_NOISE_PAIR registered=1 gain=3.95/3.93/3.92/3.94` on the same shot: the residual gain
is again uniform across the four sites, i.e. it found a curve difference, not texture, and the
four sites agree that it is the same global transform.

**Caveat.** There is no A/B against the pre-registration build on the *same scene*, so these
numbers prove the current output is good, not that registration is what made it good. The
`registered=1` line plus the synthetic test (bias +43.8% → -0.2%) are the evidence for the
mechanism; a same-scene A/B would nail it.

Re-measure any time with:

```sh
uv run tmp/ui/chroma_check.py <merged.dng> [<base.dng>]
```

### The real blocker: the base's code space (found by `effectiveFrames`)

Everything above reduced chroma *within* a merge that was barely merging anything. The gate
diagnostic showed why, and it was not the noise model at all:

```
before: effectiveFrames=1.00   z mean=328.9  min=7.4   gated=49664/49664 (100%)
after : effectiveFrames=18.33  z mean=2.33   min=0.56  gated=43770/49664 (88%)
```

`hdrp_prepare.comp` works in **raw code units** and has no white level; it only rebases black
(`blackDelta`) and applies `gain`. The binned base, however, passes through `applyReducedRawMetadata`
which multiplies black and white by 4, so the reference sits at white **4092** / black **256** while
every DCG companion reports white **16383** / black **1024**. `hdrq_mismatch` therefore measured a
uniform ~4x *fractional* difference on top of the real one, `z` saturated in every tile, every
companion was rejected, and the merge degenerated to the reference frame (`effectiveFrames` 1.00).
`mismatch mean=0.12` looked healthy only because `hdrq_mismatch_norm` forces that mean; `z` is
computed before that normalization.

Two failed attempts before this one, worth not repeating: multiplying the companions by the fitted
registration gain (4x) or its inverse (0.25x) both left `effectiveFrames` at 1.00, because a scale on
the whole frame cannot fix a *range* mismatch. The fix is to normalize each companion's
black-subtracted range onto the reference's (`gains[i] *= refRange / range`, in
`runHdrPlusFrequency`'s `setExposureNormalization` block).

A control run at the same time, same build: a `1x Normal` burst reported `effectiveFrames=28.05` of
29 — the merge and the gate were never broken; only the hybrid pairing was.

Diagnostics that made this findable, both cheap and behind properties:

```
adb shell setprop debug.rawr.hdrp_gate_stats 1   # MULTIFRAME_GATE_STATS: z/mismatch over the tiles
MULTIFRAME_COMPANION_GAIN first=<gain> ref=<i> frames=<n> effectiveFrames=<f>
```

**Watch out:** the first version of this read `gains[i]` *after* `std::move(gains)` and crashed with
SIGSEGV in `runHdrPlusFrequency`. Read diagnostics before moving a vector into a recorder.

### Chroma now

Same measurement, shot after the fix (`effectiveFrames=4.34`, 24 frames):

| | base (1 frame) | before fix | after fix |
|---|---|---|---|
| R/G, shot-noise normalized | 1.85 | 1.23 | **1.09** |
| B/G, shot-noise normalized | 1.57 | 1.23 | **1.09** |
| absolute R sigma | 3.895 | 3.001 | **1.338** |
| absolute B sigma | 3.072 | 2.747 | **1.246** |

In base code units the merged chroma is now 2.9x below the single frame (R) and 2.5x (B), and it sits
at the same level as green (1.09x both) instead of standing out. That is the "equal to a DCG merge"
target: chroma is no longer visible as colour noise above luma.

**Caveat, unchanged in spirit:** these are different scenes at different ISO, so compare the
normalized ratios, not the levels. The `effectiveFrames` jump and the z collapse are the hard
evidence; the chroma numbers are the consequence.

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
- **The hybrid burst fit used to mix exposures; it is now registered.** `estimateNoiseFromBurst`
  compares the reference with `ref + 1`, which on this path is a mode-1 base against a mode-6
  companion. It now applies the metadata exposure gain and then a fitted residual affine (see
  "fixed by pair registration"), so the per-site numbers describe the pair instead of the curve
  difference. On the pre-fix build the same shot read slope `0.000421` (mean) against `0.000272`
  for green; expect the chroma slopes to drop now that the signal part is gone. Re-measure on
  device before trusting any absolute number.
- The hybrid base is the *sharpest* frame near the press, not necessarily the reference the merge
  would pick on its own. `pressWindowBase` handles the full-size burst; the hybrid path takes the
  single allowed frame. This is also why the base currently *is* the reference; that choice is
  what the chroma investigation above questions.
- Memory: the 50 MP base (100 MB) is resident through the merge, and after Step 3 two DNGs at
  50 MP are written per shot (~44 MB base, ~79 MB merged). Both could be trimmed if a device
  rejects the allocation.
- 50 MP *streaming* (full-size as the viewfinder stream) still has no working AF on this HAL, so
  the hybrid path always works from a binned preview.

## Plan: multi-frame full-res detail (rewritten after the limiter work)

> **Status:** the capture side and the N-frame injection are implemented (see "Implemented: N full-res frames, and
> what it measured"). What remains is aligning the full-res frames before their high-passes are averaged; without
> it N > 1 removes the dots but also the detail. The rest of this section is the plan as written, kept for context.

### Why this is the next step

Two Rexture-style limits are now in the injection and they are not enough:

- **step bound** (`|step| <= 0.12 * value + 2 * noiseSd`, `noiseSd` from the burst's fitted noise
  profile at 18 % gray) and **support gate** (`* (1 + frames merged) / frameCount` per merge tile)
  are live and safe on device — no `VK_ERROR_UNKNOWN`, no crash;
- measured on the 17U between the build with only the step bound (`145714`) and the build with
  both (`150247`), `dotty` was unchanged (2.01e-07 → 2.08e-07) and `detail` moved only with the
  scene (7.56e-05 → 8.91e-05). The support gate is inert on a static scene (share mean 0.971,
  min 0.056, max 1.000) because the gate rejects almost nothing there.

So the limiters bound the *amplitude* of the injected high-pass but cannot change *what* is being
injected. The dots survive because **hp comes from a single full-res frame**. Its own high-frequency
noise is added to a merge that is several frames cleaner, and at a gain of 1.5 that noise is
comparable to real detail. Rexturation does not do this: it fits detail over *all* companions and
lets the support of many frames decide each step. The fix is therefore structural — more than one
full-res frame — not a stronger clamp on the one frame we have.

### Implemented: N full-res frames, and what it measured

The capture side and the injection now run N full-res frames end to end:

- `mergeFrameLimit` in the lens profile is the full-res count (`1` = the old single base); the 50DCG lens ships
  `3`. `NativeCameraController` no longer forces `0` for the hybrid route.
- `prepareHybridBurst` requests N frames, copies each to packed RAW16, scores them with `bayerSharpness` and
  `pickFullSizeBase`, and keeps every frame in `FrozenBurst::hybridFullFrames` with `hybridBaseIndex`. Support
  frames are exactly `maxFrames` (the `-1` is gone); totals are additive and only `maxBurstBytes` still bounds the
  journal path.
- The injection image is a `uimage2DArray` with one layer per frame. `hybrid_detail_hp.comp` accumulates each
  layer's high-pass and stores their mean; `hybrid_detail_motion.comp` takes the **largest** per-layer
  `|merged - base|`, so a pixel that moved in any frame reads as motion.

Device result (17U, 3 frames, `HYBRID_BURST support=17 fullRes=3 total=20`): no `VK_ERROR_UNKNOWN`, no crash,
DNG written; `motion+hp+blur` rose to ~630 ms (≈3× the one-frame ~210 ms), as expected.

`tmp/ui/sharpness_check.py`, same shot, injected DNG vs **its own** 50 MP base:

| run | full-res frames | base detail | injected detail | injected `dotty` |
|---|---|---|---|---|
| `153739` | 3 | 7.45e-04 | 5.89e-05 | **2.23e-10** |
| `150247` | 1 | 5.56e-04 | 8.91e-05 | 2.08e-07 |

So the dots are gone (`dotty` fell ~900×). The `detail` ratio also fell, but that number cannot be read as detail
loss: `detail` (Laplacian variance) rises with noise as well as with structure, and the base at 1/17 s ISO 560 has
plenty of its own noise (base `dotty` 1.3e-06 .. 2.7e-06 against the injected 2e-10). The base's variance is
inflated by that noise, so a clean injection will always read lower on this metric even if no structure was lost.
The honest check here is the user's eye on a 100 % crop.

What the numbers did show is real: the full-res frames are not aligned, and averaging their high-passes unaligned
cancels high frequencies. The first attempt at alignment also had a bug worth recording — the per-tile shift was
stored as an *index* into the ±k search grid, and layer 0's index `0` decoded to `(-k,-k)` instead of `(0,0)`, so
the base itself was sampled k pixels off and detail collapsed further. The decode is now explicit and layer 0 always
uses `(0,0)`.

### Alignment (implemented)

`hybrid_detail_hp.comp` registers every non-base layer to the base per tile before using its high-pass: over a
±`kSearch` px window it picks the integer shift whose raw luma best matches the base's (`matchCost`, sampled every
other pixel), stores it in shared memory, and samples that layer's denoised luma and Gaussian at the shifted
coordinate. Layer 0 is the base and uses no shift, so its own detail is never softened. The motion pass compares only
the base layer, so an inter-frame shift is not counted as scene motion.

Still open: `kSearch` is ±3 base px (small, conservative). Hand-held motion at 1/17 s can exceed that, and matching
on a low-contrast tile can pick a wrong shift; a larger window needs a bigger shared-memory halo (and ideally a
regularisation term). Device result at N=3: no crash, DNG written, `dotty` ~1e-07. Whether detail now reads natural
is for the user to judge.

### The detail fit replaces the gain (implemented)

The arbitrary `detailGain = 1.5` is gone. The injection no longer scales a high-pass; it solves for a detail field the
way Rexturation's `rx_fit.comp` does:

```
b = mean(aligned full-res luma) - merged luma            (hybrid_detail_hp.comp)
A z = b,  A = (1 - lambda) I + lambda * G                (hybrid_detail_solve.comp)
z <- z + omega / diag(A) * (b - A z)                     (2 over-relaxed Jacobi steps)
out = merged + alpha * z * support,  |step| <= 0.12*value + 2*noiseSd
```

- `b` uses the merged image as the guide, so it is the structure the merge lost rather than the base's own high-pass.
- `lambda` in [0, 1) replaces the gain: 0 passes the residual through, larger values emphasise its high frequencies.
  `omega = 1.0`, `delta = 0.05`. Runtime override: `debug.rawr.hybrid_detail_lambda` (default 0.5).
- The step bound and support gate stay as they were. The solve adds one full-res scratch image (binding 10) and two
  submissions; `apply` itself got cheaper (~49 ms against ~120 ms at N=1).

Measured on the 17U at N=3 (`HYBRID_BURST support=17 fullRes=3`, `lambda=0.50 frames=3`): no crash, DNG written.
`tmp/ui/sharpness_check.py`, injected vs its own base: detail ratio **0.29** (was 0.16 at N=1 and 0.05–0.08 when the
unaligned frames were averaged), `dotty` **1.49e-07**. The `detail` metric still counts the base's own noise, so this
is supporting evidence, not proof — the final check is visual.

### What changes vs today

| | today | plan |
|---|---|---|
| support (DCG 12.5 MP) frames | `maxFrames`, one clamp `-1` for the base | `maxFrames`, **no** `-1` |
| full-res (50 MP) frames | exactly **1** (`captureFullSize(tag, 1u, …)`) | **N** = lens profile `mergeFrameLimit` |
| base | that one frame, and it is also the merge reference | sharpest full-res frame, `referenceIndex` = its index (`pickFullSizeBase`) |
| detail source | hp of the one frame | weighted hp of **all N** full-res frames |
| full-res storage | host RAM (`hybridBasePacked`, ~100 MB) | **GPU-native `VkImage`**, one per frame (option b) |

`1` is the special case that reproduces today's behaviour exactly, so `mergeFrameLimit: 1` must keep
working while N is developed.

### Settings and profile semantics

- **Support frame count** stays `maxFrames` from the multiframe tuning (Settings → Multiframe).
  It controls the 12.5 MP DCG support burst only.
- **Full-res frame count** is `mergeFrameLimit` in the lens profile (`LensRoute`), currently reused
  for the standard full-size burst. For the hybrid route it means "N full-res frames", `1` = today.
  Add it back to the 50DCG profile with a sane default and document it in the lens editor.
- The route still forces **HDR+ Quality** and multiframe on; nothing about that changes.

### Limits: what to remove, what to keep

Per the tuning decisions, for the hybrid route only:

- **Remove** `kHybridBurstCap` (`SessionStillCapture.cpp:215`). It duplicates `maxFrames` and only
  confuses the non-hybrid path; it is dead/misleading there.
- **Remove** the `- 1u` in `supportWanted` (`SessionEngine.cpp:783`) and the `supportWanted < 2`
  early return's role as a total-budget guard. The base no longer eats a slot.
- **Do not** clamp N to 1–4 (an earlier idea). N comes from the profile, however large the user makes
  it.
- **Keep** `maxBurstBytes = kMaxBurstFrames * 1 GiB` (`CaptureJob.cpp:367`). It is disk-budget
  validation for the journal path, not a GPU budget, and the hybrid path does not use the journal.
- The journal's `frames > 30` / frame > 1 GiB guard (`CaptureJob.cpp:509`) is **irrelevant** for the
  hybrid route once frames are GPU-native; it must not be used to cap N.
- **Reverse** the forced `0` for the hybrid route in
  `NativeCameraController.cpp:1193`
  (`fullSizeBurstLimit = route.stillMergeRoute == StillMergeRoute::HybridDcg ? 0u : route.mergeFrameLimit`).
  That forced `0` was a workaround for `mergeFrameLimit == 1` killing the burst; with N it must pass
  `route.mergeFrameLimit` for both routes.
- Structural caps that still apply: `hp::kMaxFrequencyFrames = 64` (merge scratch slots) and the
  HAL queue-depth validation (`NativeCameraController.cpp:499`, `:703`). If N overflows either,
  **fail with a message naming N**, never silently clamp.

### Storage: N full-res frames on the GPU (option b)

Do **not** copy N × 100 MB to host RAM. Each extracted full-size frame becomes a GPU `VkImage`
(RAW16, same extent as the current base) owned by the burst, and:

- is binned on the GPU to 12.5 MP for the merge (reuse `ReducedRaw` / `photoReduced`);
- stays resident as the full-res source for the detail stage;
- is released together with the burst, not per stage.

The single `hybridBasePacked` host copy goes away; only the chosen base's pixels are ever read back,
and only if the DNG writer still needs them (it writes the base DNG from `hybridBasePacked` — with
N frames, either keep the base's copy alone or write the base DNG from its GPU image).

### Capture flow

1. `prepareHybridBurst(maxFrames)` freezes `maxFrames` support frames (unchanged, minus the `-1`).
2. `captureFullSize(tag, N, true, false)` requests **N** full-size frames.
3. `waitBurstFrame(tag, N, …)` collects them; each frame's AHB is imported / copied to a GPU image
   (no host packed copy). Score each for sharpness with the same metric
   `prepareFullSizeBurst` uses.
4. `referenceIndex = pickFullSizeBase(scores, timestampsNs)` (`FullSizeBaseFrame.h:56`); that frame
   is the base. It must be the **reference** for the merge, which is the current one-frame
   behaviour extended to N.
5. All N full-res frames are binned; the binned base plus the support frames form the merge set.

### Merge and base selection

- Merge stays HDR+ Quality at the binned geometry, now with the binned full-res frames as references
  / companions rather than only one base.
- The merge reference must be the chosen base, not `frames.back()`. Today the hybrid path relies on
  the one frame being both base and reference; with N the two are decoupled, so the frame list handed
  to the merge must carry the base at `referenceIndex`. **This is the one change most likely to alter
  merge output** (shift, gate, `effectiveFrames`); measure before and after (see Metrics).

### Detail injection from all N frames

Replace the single-frame high-pass with an accumulation over the full-res frames, Rexturation-style
(`rx_accumulate.comp` / `hp_comp` are the references; detail there comes from all companions, not one
frame):

```
for f in full-res frames:
    hp_f   = luma_f - gaussian(luma_f, sigma)
    w_f    = per-pixel agreement of frame f with the base (min over the frame pair)
alpha      = pow( min_f(w_f)^2 * hpVar / (hpVar + floor), alphaPower )
hp         = sum_f(w_f * hp_f) / sum_f(w_f)
out        = bilinear_cell(merged) + gain * alpha * hp
```

- `alpha` uses the **minimum** motion weight across frames, so a pixel that moved in any one frame
  is trusted less, not more.
- The HP passes (`hybrid_detail_hp`), the stats histogram (`hybrid_detail_stats`) and the motion map
  become N-fold: keep a per-frame HP image and accumulate. Strip-tiling in `hybrid_detail_apply`
  stays; it must iterate frames per strip.
- The step bound and support gate stay exactly as they are — they are the safety net, and their
  meaning does not change with N.
- `detailGain = 1.5` was tuned for one frame's noise. With N frames the accumulated hp is *cleaner*,
  so the same gain should read more detailed, not more dotty. **Do not change `detailGain` until
  N >= 2 is measured**; the earlier A/B was never approved.

### Full-res frames live in a journal (implemented)

The hybrid burst used to keep every full-size frame in RAM (`hybridFullFrames`, N x ~100 MB) through the whole merge,
and the injection uploaded them as an N-layer array image. That was too heavy. They now go to an `AcquiredRawJournal`
on disk, exactly like the plain full-size burst:

- `prepareHybridBurst` appends each frame as it arrives, reusing one copy buffer, so peak host memory is one frame. If
  the journal cannot be created the burst falls back to RAM (the old, heavy behaviour) rather than failing.
- `HybridDetailGpu` takes a `FrameSource` (count + a `read(index, dst)` callback) instead of frame pointers. The base
  goes into array layer 0 once and stays there as the registration target; each companion is read from the journal,
  copied over layer 1, and accumulated by `hybrid_detail_hp.comp` (one dispatch per frame, cleared first). The image is
  two layers instead of N, and the staging buffer is one frame instead of N.
- `hybrid_detail_solve.comp` turns the accumulated luma into the residual, so no pass needs the whole burst resident.

Verified on the 17U: `HYBRID_BURST_PREPARED ... storage=journal`, the journal directory is empty afterwards, and the
output matches the previous build (R/G 1.017, B/G 0.835, detail 0.16x base).

### Constraints learned the hard way (do not regress)

These cost a day of debugging; a later change must not undo them.

- **The detail push block must stay 84 bytes.** Growing it (104 was tried) makes the Adreno driver
  refuse the compute pipeline with `VkResult=-13` (`VK_ERROR_UNKNOWN`) at creation, before any
  descriptor is touched. New per-run values go to the `SupportInfo` uniform block (binding 9) and
  the support map to binding 8, not the push block.
- **Descriptor pool sizes are explicit.** 6 storage images, 3 storage buffers, 1 uniform buffer.
  Adding a binding without growing the pool crashes inside `vkUpdateDescriptorSets`, not at creation.
- **Fill buffers before `bindDescriptors`.** Deriving a descriptor range from `params_` made the
  range depend on state written later; `uploadSupport()` now runs first and the range uses
  `supportWidth_`/`supportHeight_`.
- **Support tile geometry is `q >> 5`.** One merge tile is 8 RGBA cells = 16 merged CFA px = 32 base
  CFA px; the merged grid is half the base and an RGBA cell is 2×2 of that. `q >> 4` is wrong.
- **Support per tile is `(1 + frames merged) / frameCount`.** It is the merge's own accumulator that
  already fed `effectiveFrames`; keep it in `BurstRunResult` and pass it through `Params`.
- **No silent clamping anywhere.** If N exceeds a real limit (frequency slots, HAL queue, GPU
  allocation), fail and name N, suggesting a lower setting.

### Failure behaviour

- Memory or HAL allocation failure: fail the capture with a clear message naming N, and let the user
  lower `mergeFrameLimit` / `maxFrames`. Do not quietly reduce N.
- Injection failure keeps today's behaviour: it throws, is caught, and the 12.5 MP merge outputs stay
  (`MULTIFRAME_HYBRID_DETAIL_FAIL`).

### Tasks

1. `NativeCameraController.cpp:1193` — pass `route.mergeFrameLimit` for the hybrid route (revert the
   forced `0`).
2. `SessionEngine.cpp:783-810` — drop the `-1`, request `N` from `captureFullSize`, collect N frames,
   keep them as GPU images, score and `pickFullSizeBase`.
3. `SessionStillCapture.cpp:215` — remove `kHybridBurstCap` and the total-budget trim it drives.
4. `FrozenBurst` / burst struct — replace `hybridBasePacked` (single) with a list of full-res GPU
   frames (+ per-frame binned image, + the base index). Update `MfsrCaptureJob` consumers.
5. `MfsrCaptureJob.cpp` — merge the binned set with the base as `referenceIndex`; feed all full-res
   frames to the injection.
6. `hybrid_detail_*.comp` — N-frame hp accumulation and min-weight alpha; keep step bound and support
   gate.
7. `HybridDetailGpu` / `Params` — take a frame list instead of one packed buffer; keep push at 84 B.
8. Lens profile / editor — `mergeFrameLimit` = N full-res frames, documented; `1` = legacy.
9. `docs/hybrid_detail.md` — record the measured results when done.

### Metrics and acceptance

- **Chroma must not move**: channel difference `R−G`, `B−G` on flat patches, same scripts
  (`tmp/ui/chroma_check.py`, `compare_chroma.py`). It is already at the practical floor
  (R/G = B/G = 1.09).
- **Detail/dotty**: `tmp/ui/sharpness_check.py` on the injected DNG, compared at N = 1, 2, 3. Detail
  should rise and `dotty` must not rise with it.
- **Merge integrity**: log `effectiveFrames`, gate stats and `MULTIFRAME_COMPANION_GAIN` before and
  after the `referenceIndex` change; the merge output must not regress.
- **Visual**: the real acceptance is the user's eye on a 100 % crop — dots gone, detail natural.

### Risks / open questions

- **`referenceIndex` is the untested part.** Decoupling base from reference is the change that can
  move merge output; run the existing DNG measurements on the same scene before and after.
- **Alignment of the N full-res frames.** v1 relies on the min motion weight to reject misregistered
  pixels rather than aligning full-res frames; if dots persist at N = 2, add per-frame alignment
  (the merge already has the shift machinery, reuse it rather than inventing a second one).
- **GPU memory**: N × (~100 MB RAW16 + ~50 MB luma) is real. The user manages memory by choosing N;
  the code only fails cleanly when the allocation does not fit.
- **Cost**: N × (bin + HP + stats) grows the detail stage roughly linearly; today the whole injection
  is ~0.9-1.3 s at N = 1 (`MULTIFRAME_HYBRID_DETAIL ms=…`).

## Plan B: reverse route — merge 50 MP with Rexture, take chroma from the Rexture DCG merge

Direction reversed after the DCG route kept bleeding chroma and produced halos/double layers. Instead of injecting
full-res detail into a 12.5 MP merge, merge the 50 MP frames (detail) and take the chroma from a separate, very clean
12.5 MP DCG merge. Chroma is donated, not injected; nothing is added back into luma.

```
Merge A (50 MP, Rexture):
    base  = sharpest 50 MP frame
    comps = the other 50 MP frames
    detailRestore = ON, movingRestore = ON     -> CFA50: maximum detail, chroma still noisy

Merge B (12.5 MP, Rexture):
    the DCG ring frames only (native 12.5 MP, no binned base, no full-res frames)
    detailRestore = OFF, movingRestore = OFF   -> CFAdcg: clean chroma donor

Chroma transfer (new pass):
    Y    = CFA50 luma per site (own channel exact, the other two from its 2x2 cell)
    r,b  = R/Y and B/Y of CFAdcg at its 2x2-cell resolution (2040x1536)
    R = Y*r ; B = Y*b ; G = (Y - 0.299R - 0.114B)/0.587, written into each site's own channel
```

The old `hybrid_detail` stage is **removed** from this route (not kept as a fallback). Rexture for the standard mode
must not change: the hybrid route gets its own Rexture wiring, the standard merge keeps the current one.

### Why ratios, not differences

`r = R/Y` and `b = B/Y` are exposure-invariant, so no gain is needed. Gains from metadata were proven wrong
(0.25 and 4.0 both wrong; the correct value was 1.0). A difference `R - Y` would need a matched gain; a ratio does not.

### Measured (Gate 1: grid phase)

50 MP merge vs DCG merge, same scene, high-passed green planes cross-correlated:
peak at **(dx=0, dy=-1) DCG px**, ncc 0.661; at (0,0) 0.614. The grids are phase-aligned; the 1 px residual is
hand motion between two separate captures, not a grid offset. So `DCG(x,y) -> 50MP(2x..2x+1, 2y..2y+1)` is valid.

### Measured (single-capture pair, both Rexture + Rexturation)

`RAWR_20261209_122239_945_MF7.dng` (50 MP) and `RAWR_20261209_122227_810_MF7.dng` (12.5 MP DCG), same scene:

| | chroma R·B (rel. green) | chroma abs | green abs | detail/base | dotty |
|---|---|---|---|---|---|
| 12.5 MP DCG | 0.54 · 0.49 | 31.7 · 30.0 | 61.6 | 0.568 | 2.26e-07 |
| 50 MP | 0.94 · 0.88 | 51.4 · 48.1 | 54.5 | 0.623 | 1.73e-07 |

The DCG donor's chroma is **1.57x cleaner in absolute terms** and 1.74x cleaner relative to its own luma. 50 MP keeps
more detail even with Rexturation on (0.623 vs 0.568). Exposure is not identical (ISO 320 vs 355, aePostGain 1.0665 vs
1.0), so the exposure-invariant chroma/green ratio is the basis for the claim, not the absolute sigma.

### Measured (Gate 2: chroma transfer prototype, numpy, `tmp/ui/gate2_*.py`)

Prototype applies the transfer above with a bilinear upsample of the donor chromaticity.

| | chroma/green |
|---|---|
| 50 MP before | 0.87x |
| 50 MP after transfer | **0.59x** |
| 12.5 MP DCG donor | 0.54x |

Per-CFA-phase means after the transfer: R 0.992x, G 1.003x, B 0.993x — colour and brightness preserved within 1 %.
Luma high-pass variance ratio 0.988, green 0.992, luma mean identical — detail is kept.

Two defects the prototype exposes, both to fix in the real pass:

1. **4x4 grid blockiness**: chroma steps on the cell boundaries are 1.13-1.18x the off-grid steps. The donor's chroma
   resolution is 2040x1536 while the 50 MP cell grid is 4080x3072, so a plain bilinear upsample leaves visible steps.
   A luma-guided joint-bilateral upsample removes them in principle but the simple version tested here did not (1.13x
   both) and slightly sharpened edges (1.07-1.14x on real luma edges) — needs a better guided filter, or transfer at
   cell resolution and upsample the *resulting* chroma with edge awareness.
2. **Some colour-edge softening**: on real luma edges (top 1 % gradient) chroma step R 0.85x, B 0.97x. Mild, but it is
   the cost of donor resolution 2x coarser; acceptable only if the eye does not see it.

### Open decisions (settled)

- `detailRestore` in Merge A: **ON** (measured 0.623x detail with it on; keep the existing step bound).
- Old `hybrid_detail` stage in this route: **removed**, not a fallback.
- Merge B: **DCG ring frames only** (no binned base, no full-res frames).
- Standard-mode Rexture: **unchanged**; the hybrid route gets separate wiring.

### Next step

Implement the chroma transfer as a real pass after Merge A/B, at cell resolution, with an edge-aware upsample that does
not leave 4x4 steps. Re-measure with `tmp/ui/gate2_*.py` equivalents on the real DNG before judging by eye.

### Gate 2 result — B-spline reconstruction is the fix (prototype verified)

The 4x4 blockiness reported earlier was in the *reconstruction kernel*, not in the combination with luma. Measured on the
upsampled chroma plane alone (control: the piecewise-constant donor reads exactly 1.00):

| kernel | blockiness (50 MP cell grid) |
|---|---|
| bilinear | 1.21 |
| Catmull-Rom cubic | 1.33 (overshoots at the cell kinks) |
| Gaussian-preblurred donor, sigma 1.0 cell | 1.11 |
| **cubic B-spline (C2, no overshoot)** | **1.00** |

Chosen: **cubic B-spline** (`tmp/ui/gate2_kernel.py::bspline_weights`, applied separably). It is C2 and non-negative, so
it cannot ring at the donor-cell boundaries the way Catmull-Rom does.

Final consolidated run (`tmp/ui/gate2_report.py`) on the single-capture Rexture pair:

| metric | before | after (B-spline) |
|---|---|---|
| chroma R/G · B/G | 0.87 · 0.88 | **0.51 · 0.57** |
| chroma absolute | 1.0e-3 | 6e-4 |
| blockiness | 0.86 | **1.00** |
| luma detail (high-pass var) | 3.62e-6 | 3.57e-6 (**0.986x**) |
| luma mean | 0.089119 | 0.089117 |
| phase means R · G · B | 1.0 | 0.992 · 1.003 · 0.993 |
| colour-edge chroma step (real edges) | 1.0 | R 0.83 · B 0.95 |

Every gate is met: chroma roughly halves (to the donor's own 0.54/0.49), the 4x4 grid is gone, luma detail and brightness
are preserved within 1.5 %, and colour edges lose at most 17 % of their step height — the inherent cost of a donor whose
chroma resolution is 2x coarser, and the one thing left to judge by eye on a real DNG.

The shader implementation should reconstruct the donor chromaticity with this same separable cubic B-spline (4 taps per
axis), not bilinear.

### Gate 3: classic guided filter beats the B-spline (prototype verified)

Sources, confirmed by reading the code: `Dhr-Lqq/DeepGuidedFilter` is an exact fork of the official
`wuhuikai/DeepGuidedFilter`. That repo *does* contain the classic, non-learnable guided filter
(`GuidedFilteringLayer/GuidedFilter_PyTorch/guided_filter_pytorch/guided_filter.py`, class `GuidedFilter`), but in PyTorch.
The authoritative references are **He, Sun & Tang, "Guided Image Filtering", TPAMI 2013** (the filter) and
**Kopf et al., "Joint Bilateral Upsampling", TOG 2007**; the 2018 paper itself is the *trainable* FCN layer, which does not
apply here (no network to train, deterministic pipeline). The equations were re-implemented in numpy
(`tmp/ui/gate3_guided.py`) from He 2013, not ported from the PyTorch module.

The one deliberate deviation from the repo: its `FastGuidedFilter` up-samples the coefficients `a, b` with bilinear
`F.interpolate`, which we measured to leave 4x4 steps. Here the coefficients are up-sampled with the cubic B-spline.
Guides are normalised by their own mean so the two captures' exposure difference does not enter the linear model.

Result on the single-capture Rexture pair (`tmp/ui/gate3_control.py`), all measured identically:

| method | chroma/G | blockiness | edge R | edge B |
|---|---|---|---|---|
| B-spline (previous best) | 0.54 | 1.00 | 0.83 | 0.95 |
| box-blur r=1 + B-spline (control) | 0.50 | 0.95 | 0.82 | 0.93 |
| **guided filter r=1** | **0.43** | **0.94** | **0.88** | **1.03** |
| guided filter r=2 | 0.39 | 0.94 | 0.88 | 1.00 |

The control matters: a plain box-blur gets chroma down to 0.50 but *degrades* edges (0.82). The guided filter gets chroma
lower still (0.43) while *sharpening* edges (0.88 / 1.03). That is the piecewise-smoothing behaviour the theory promises,
and it is why the guided filter is not just "more blur".

Halo check: an amplified |guided − B-spline| difference showed no seam along edges (mean 1.7e-4, p99.9 1.7e-3), and the
signed-residual sign-flip rate at strong edges is 0.53 — indistinguishable from chance, i.e. no systematic halo. A local
linear model fitted *across* an edge is the classic halo source; here it does not materialise at r=1.

Joint bilateral (Kopf 2007) was also tried and is **not** the answer: even after fixing a gather-indexing bug it either
smooths too much or, at tight range sigma, produces large edge artifacts (edge R > 1.5). It is dropped.

Decision: use the **guided filter r=1, eps=1e-4**, coefficients up-sampled with the cubic B-spline. It dominates the
B-spline on every metric. chroma/G 0.43 is *below* the donor's own 0.54 because the filter smooths flat chroma hard while
keeping edges — measured, not assumed.

### The pass, precisely (do not confuse the filter with the upsampler)

The apply step is the **guided filter's local linear model**, evaluated at full resolution. The B-spline is only the
upsampler for the two coefficients; it never touches chroma directly.

Donor resolution is the DCG 2x2-cell grid (2040x1536). Full resolution is the 50 MP pixel grid (8160x6144).

```
1. FIT, at donor resolution, per chroma channel c in {r=R/Y, b=B/Y}:
     I  = normalised donor luma            (mean 1)
     p  = donor chroma channel             (r or b)
     mu_I   = box_mean(I,   r=1)
     mu_p   = box_mean(p,   r=1)
     cov    = box_mean(I*p, r=1) - mu_I*mu_p
     var    = box_mean(I*I, r=1) - mu_I*mu_I
     a      = cov / (var + eps)            (eps = 1e-4)
     b      = mu_p - a*mu_I
     a_s    = box_mean(a,   r=1)           (standard guided-filter coefficient smoothing)
     b_s    = box_mean(b,   r=1)
   Box means are integral-image (O(1) per pixel), two of them (for a and b, both derived from the same mean/cov passes).

2. UPSAMPLE, coefficients only, to the 50 MP grid:
     a_h = cubic_bspline(a_s, 4x)
     b_h = cubic_bspline(b_s, 4x)

3. APPLY, guided-filter linear model at full resolution:
     chroma_h = a_h * luma50_normalised + b_h
   This is the guided filter output. No B-spline is applied to chroma_h itself.

4. RECONSTRUCT CFA, per site (unchanged from Plan B):
     R = Y50 * r_h ,  B = Y50 * b_h ,  G = (Y50 - 0.299R - 0.114B)/0.587
     written into the site's own channel.
```

So: guided filter = steps 1 and 3. B-spline = step 2 only. If a future reader sees "B-spline" in this plan, it refers to
the coefficient upsampling, never to the chroma reconstruction.

### Correction after reading the actual merge output (supersedes the CFA steps above)

The steps above described the transfer on a CFA grid reconstructed from a raw Bayer plane. That was wrong for this
route: `project_cfa_u16.comp` shows the merge output is **RGB RGBA16F**, and it picks `rgb[channelForSite(q)]` per site
to build the DNG. So the transfer works on RGB directly, and no black/white level enters it — both merges are already
normalized by their own levels.

Corrected pass (`ChromaTransferGpu` + `chroma_transfer_{cell_donor,cell_full,fit,apply}.comp`):

```
cell_donor : donor RGB (4080x3072) -> cell (2040x1536): R,G,B = 2x2 mean, Yd = 0.299R+0.587G+0.114B
cell_full  : full  RGB (8160x6144) -> cell (2040x1536): Yf = 4x4 mean luma        (same sensor area as a donor cell)
fit        : r = R/Yd, b = B/Yd; guided filter a,b over a 3x3 cell window; store a pre-scaled by Yd/Yf
apply      : at full res, Y = luma; a_up,b_up = cubic B-spline (4 taps/axis) of the cell coefficients;
             r_h = a_up*Y + b_r_up, b_h = a_b_up*Y + b_b_up; R = Y*r_h, B = Y*b_h, G = (Y-0.299R-0.114B)/0.587
             -> output RGBA16F RGB, consumed by the existing CFA projection unchanged
```

Why `a` is pre-scaled by `Yd/Yf`: the coefficients are fitted against the donor luma and applied against the full
luma, and the two captures need not share an exposure. Per-cell `Yd/Yf` is the local gain, so no global mean and no
metadata gain is needed — `a*Yd` and `(a*Yd/Yf)*Yf` are equal by construction.

Status: shaders compile with `glslc --target-env=vulkan1.1`; the C++ module mirrors `HybridDetailGpu`'s Vulkan
conventions but has **not** been through an Android build yet, and nothing is wired into the capture job (that is
Stage C).

### Implemented and measured on device (Hybrid Rexture Route)

The route is built and working end to end. What was added, as it now stands:

- **Route**: `StillMergeRoute::HybridRexture` ("Hybrid Rexture Route"), pinned to Rexture. A route that forces a merge
  now runs the burst even when the Multiframe switch is off (`StillCaptureCoordinator`).
- **Merge A**: Rexture over the uploaded full-size frames at 50 MP, `detailRestore` and `movingRestore` on.
- **Merge B (donor)**: Rexture over the DCG ring frames only, both restore stages off.
- **Chroma transfer**: guided filter at the donor cell grid, coefficients upsampled with a cubic B-spline, applied at
  50 MP; output is RGB RGBA16F projected to the 16-bit CFA. `debug.rawr.chroma_transfer=0` projects Merge A alone.

Two problems the device testing exposed and the fixes that stuck:

1. **Doubled image (two layers) under motion.** The donor merge aligned to one of its own (pre-shutter) frames while the
   full-size merge was built around a post-shutter frame. Fixed with an **alignment-only reference**: the coordinator
   aligns the donor burst to the binned full-size base but never accumulates it (`setRextureAlignmentReference`), and
   `prepareHybridBurst` bins the base for that purpose. Measured chroma was already sub-pixel aligned against the base,
   so the residual was the pose difference, not a translation.
2. **Coloured dots at the border and in dark shadows.** The anchored donor leaves a border no companion covers
   (single-frame hot pixels), and donor hot pixels in dark explode the `R/Y`, `B/Y` ratio. Fixed by: gating to Merge A's
   chroma where the donor support is below a full frame or in the outer cells (`rx_support`), a trimmed-mean (drop min
   and max) local chroma in the fit so one hot cell cannot drag the value, a `+-0.6` clamp of the applied ratio around it,
   and a `+-0.5` clamp on the linear coefficient.

Measured on device, same scene, both 50 MP:

| | chroma R·B (rel. green) | chroma absolute |
|---|---|---|
| plain 50 MP Rexture | 1.15 · 1.05 | 111.7 |
| **Hybrid Rexture** | **0.67 · 0.36** | **48.5** |

Isolated dark chroma spikes (hot-pixel-like): **16** hybrid vs **18** plain, i.e. the transfer no longer adds dark
defects beyond the plain-merge floor. A normal capture takes ~10 s (donor merge + 50 MP merge + transfer + projection).

## Additive chroma transfer and multi-band Wiener luma denoise

- Chroma transfer apply now adds the donor's chroma difference (R−Y, G−Y, B−Y) on a cubic B-spline to the full merge's
  luma instead of multiplying luma by ratios; a luma noise spike in near-black thus stays neutral. The gated branch
  returns Merge A's RGB directly (the old ratio fallback collapsed G to ~0 there). On the dark shoe crop the 8-sigma
  chroma outliers went 15371 → 408, chroma high-pass MAD 0.00056 → 0.00040, colour cast unchanged (R/G 0.51, B/G 0.48).
- Chroma transfer edge guard: the chroma vector is scaled as a whole (`fit = min(1, Y / max(-chroma))`) instead of
  clamping per channel, and where the full pixel's luma disagrees with the donor cell luma (`mismatch = |Y − expectedY| /
  max(Y, expectedY)`, `smoothstep(edgeLo=0.25, edgeHi=0.55, mismatch)`) the transfer keeps Merge A's own chroma. The
  gate is noise-aware: the mismatch must also exceed `edgeSigLo=6..edgeSigHi=12` times the noise sigma of
  `Y − expectedY` (full-merge luma model `a·Y+b`, donor cell model, 4×4 full-cell mean and the donor ratio noise), so
  dark noisy areas do not fall back to Merge A's chroma. This removes the green fringe at the dark-cloth / white-paper
  contrast edge (caused by dark luma + bright-side donor chroma clipping R/B to 0 while G stayed positive) without
  re-importing chroma noise in dark flat areas. Debug: `debug.rawr.chroma_edge_lo`, `debug.rawr.chroma_edge_hi`,
  `debug.rawr.chroma_edge_sig_lo`, `debug.rawr.chroma_edge_sig_hi`.
- Chroma denoise: adaptive per-coefficient coring on the donor **cell grid** (2040×1536) before the B-spline/apply
  (`chroma_transfer_{whiten,down,core,up_add,unwhiten}.comp`). The two chroma axes are whitened using the per-channel
  donor noise model (Cholesky of `(R−G, B−G)` covariance), a 4-band Laplacian pyramid is built and each coefficient is
  cored with `gain = smoothstep(coreLow·σ_b, coreHigh·σ_b, |c|)` (defaults 1.0/2.0), then unwhitened with the donor
  cell luma kept unchanged. The noise model is calibrated from the Merge B dump (`tmp/m/hybrid_dump/merge_b.raw`):
  donor noise is spatially correlated (donor-pixel lag-1 ~0.15-0.2, cell-grid lag-1 0.14-0.31, band fractions match a
  separable AR(1) field with rho≈0.20: band0 0.81, band1 0.096, band2 0.023, band3 0.0057 vs white-noise
  0.894/0.055/0.011/0.003), so `computeChromaBandGains(rho)` simulates the AR(1) field through the pyramid kernels and
  a 2×2 cell average scales variance by `(1+rho)²/4` (0.36 vs 0.25 uncorrelated; measured px/cell variance ratio
  2.5-3.2). The post-merge demosaic also amplifies the R and B channel noise above the per-site burst-fit model
  (Merge B flat blocks: cell R/B sigma ~1.17-1.32× G relative to the model), so the R and B variance terms are scaled
  by 1.5 (G 1.0) before whitening/gating; debug overrides `debug.rawr.chroma_cal_r/_g/_b`. The fourth band cores the
  coarse 32-64 px chroma scale; the coarsest level L4 keeps the DC colour. Debug: `debug.rawr.chroma_core=0`,
  `debug.rawr.chroma_core_t1/_t2`, `debug.rawr.chroma_core_rho`.
- Luma: adaptive per-coefficient coring on Y50 with the DCG merge as a prior (`capture/multiframe/luma_denoise/`, GPU
  passes): GAT VST from the merge noise model, 3-level Laplacian pyramid (5-tap Gaussian down, bilinear up). For each
  band coefficient c: `T^2 = varN·(1−gamma)` with `gamma = E_DCG/(E_DCG+varN)`, `gain = smoothstep(tLow·T, tHigh·T, |c|)`
  (defaults tLow 0.6, tHigh 1.2). Coefficients above `tHigh·T` pass at 100% amplitude; noise below `tLow·T` is removed.
  `varN` is calculated at init by running white noise through the same pyramid kernels and scaling by the flat-field VST
  variance of the merge noise model — no k/lambda/alphaMin constants. Residual stays Y50; the commit moves each
  pixel's luma to `outY` and keeps the chroma vector `c - y` (scaling the whole vector by
  `fit = clamp(outY / deficit, 0, 1)` only when a channel would go below 0, so hue direction is kept; a per-channel
  `max(c, 0)` turned dark pixels green). Debug: `debug.rawr.luma_denoise=0`,
  `debug.rawr.luma_denoise_t1`, `debug.rawr.luma_denoise_t2`.
- Hybrid JPEG render: the DNG stays CFA (16-bit projection) for compatibility, but the in-app JPEG/preview now
  develops directly from the 50 MP hybrid RGB (after chroma transfer + luma coring) via
  `MultiframeOutputAdapter::prepareRgb` — the same path as Rexture native RGB — instead of projecting to CFA and
  demosaicing again. The CFA roundtrip sampled per-pixel luma noise at different R/G/B sites, turning it into
  pink/green speckle; rendering from RGB keeps luma noise achromatic with zero spatial smoothing/detail loss. Falls
  back to the old CFA JPEG path if the RGB prepare fails. Log: `MULTIFRAME_HYBRID_RGB ... prepMs=...`.
- Hybrid filenames and EXIF: the prepared hybrid Rexture burst exposes the actual kept full-res and DCG support frame
  counts (`preparedHybridFramePair`), and the merged DNG/JPEG are named `_MF<full-res>+<DCG>` (e.g. `_MF17+17`)
  instead of the requested single count (`_MF30`). Standard multiframe files keep `_MF<frames>`. EXIF reports the
  same order: `- Frames: 17 + 17 (17 full-res + 17 DCG)`.
- Prototype and measurements: `tmp/ui/multiband_wiener.py`, `tmp/ui/mw_synthetic2.py`, `tmp/ui/mw_sweep.py`. Bright scene
  (2026-12-17, hybrid vs 50 MP standard): pyramid band ratio hybrid/standard 0.76 / 0.92 / 0.99 (band0/1/2), green sigma
  37.9 vs 54.3, chroma 29.3 vs 47.4, colour means matched; 100% fabric crop equally sharp. The earlier linear-Wiener build
  had band2 0.91 and lapvar 0.27x. Dark crop (15:18 dumps): noise sigma 1.75e-4 vs DCG 4.38e-4 and raw Y50 5.98e-4.

## Hybrid exposure, runtime ISO-cap learner, and automatic level correction

- Hybrid lenses leave `image.exposure.isoMax` at 0; no profile cap/vendor-key inheritance is done.
- `streams.photo.fullResHigherIso` (Lens editor: below **Still merge route**) selects the full-res exposure mode:
  - **OFF (inherit):** the full-res burst copies the exact exposure pair applied by the viewfinder/DCG ring
    (reported ISO converted to request coordinate with `sensitivityReportedPerRequest`), regardless of the app's
    requested pair.
  - **ON (free):** `streams.photo.fullResExposureMode` (lens editor dropdown below the toggle) selects the policy:
    - `fastShutter`: rawr AE/manual solve up to the advertised/full-res maximum (e.g. 2560); full-res keeps that
      higher ISO/shorter shutter, and the repeating ring request clamps ISO to `viewfinderSensitivityMax` while
      extending shutter (up to the viewfinder shutter cap) to preserve ring EV.
    - `lowNoise`: rawr AE stays capped at the viewfinder ISO; the full-res pair starts at the noise-safe ISO floor
      (`sensitivityMin`/user minimum ISO), extends shutter from the same target EV up to the resolved low-noise
      longest shutter (profile `lowNoiseLongestShutterNs`; 0 = Longest Safe Limit from focal + OIS), and raises ISO
      only if the shutter reaches that limit (or the full-res exposure max).
    - `fastShutter`: the resolved minimum shutter speed (profile `fastMinShutterNs`; 0 = Minimum Safe Limit from focal)
      caps the full-res shutter and raises ISO up to the full-res max; rawr AE's shutter ceiling is clamped to it.
    - `balanced`: blends ISO and shutter 50/50 in log space between the low-noise pair and the fast-shutter pair at
      the same target EV; it uses both bounds. The DCG ring keeps its independent EV-preserving 200 ms viewfinder limit.
    Hybrid direct-RGB JPEG EXIF exposure/ISO follows the full-res base frame.
- Runtime cap learner: for Manual/rawr AE frames (`AE_MODE_OFF`), if the HAL applies a lower request-coordinate ISO
  than requested, `viewfinderSensitivityMax` is lowered to the applied value (and `sensitivityMax` too when
  `fullResHigherIso` is off). Rawr AE and repeating requests use `viewfinderSensitivityMax`; the UI/full-res range uses
  `sensitivityMax`. Learned caps are cached per camera/lens/profile + viewfinder vendor-key configuration in
  `<sensitivityStore>.caps`; logs `CAMERA_SENSITIVITY_CAP_LEARNED/CACHED`.
- Chroma transfer measures the real level ratio between Merge A and Merge B on the aligned cell grid
  (`chroma_transfer_level_probe.comp`) and uses it as `exposureGain` for donor chroma and for the donor luma prior in
  luma denoise (which also scales the donor noise model). Log: `MULTIFRAME_HYBRID_EXPOSURE_GAIN gain=... auto=1`;
  debug override `debug.rawr.hybrid_exposure_gain`.

## Next development stage

- **MTF slanted edge and bright-scene crops (hair, cloth, leaves)** for the luma denoise: needs a bright scene with the
  temporary Merge A/B dumps enabled (re-add the debug dump in `MfsrCaptureJob`, one shot, remove afterwards).
- Per-ISO/mode calibration of the noise variances (including the AR(1) rho of the donor chroma noise per ISO/mode),
  and the joint-bilateral baseline in the same evaluation script.
