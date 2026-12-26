# raw_hotpx

Raw hot-pixel suppression for Bayer CFAs, run on normalized sensor values
(black subtracted, range normalized) before lens shading, demosaic and denoise.

Algorithm: vkdt `hotpx` after PR #329. A photosite is replaced by the trimmed
mean of its own colour in the 3x3 blocks of 2x2 CFA cells around it when it
stands more than `sigma` noise deviations above it. It is kept when at least two
photosites around it (5x5 window) are raised too, one of another colour: real
lights spill into other colours through the lens, defects do not.

Parameters:

- `noise`: flat noise standard deviation relative to the black..white range,
  used when no noise profile is available (vkdt default 0.012).
- `sigma`: outlier threshold in noise deviations (vkdt default 4).
- `raised` is an internal constant (vkdt default 4); the channel mask covers
  all colours.

Noise model: per colour class (R, G, B), variance `= a * x + b` on normalized
`x`, built from Camera2 `SENSOR_NOISE_PROFILE` / DNG `NoiseProfile`. Without a
valid profile the scalar `noise` is used.

Files:

- `native/shader_common/shaders/raw_hotpx.glsl` — shared GLSL block routine
  (included by `sensor_clip_pack.comp` and the standalone `raw_hotpx.comp`).
- `include/raw_hotpx/HotPixel.h` — Params/Profile, `suppressCpu`, and the
  standalone `HotPixelProcessor` (r16ui raw -> r16ui raw).
- `src/HotPixelCpu.cpp` — CPU reference (Renderer DNG tile path and tests).
- `src/HotPixelVulkan.cpp` — standalone Vulkan pass (multiframe pipeline).
- `tests/raw_hotpx_vulkan_test.cpp` — GPU/CPU parity and validation cases.

The stage map in `native/README.md` lists where the pass runs.
