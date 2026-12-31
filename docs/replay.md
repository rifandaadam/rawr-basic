# Offline replay

`uv run --no-project tools/replay.py --help` is the single launcher for the existing host
Vulkan tools. On macOS these use MoltenVK. Install a Vulkan SDK/loader, CMake,
Ninja, and `uv`; the launcher also finds shader tools from the configured
Android SDK. Builds and Python environments stay under `tmp/`.

```sh
uv run --no-project tools/replay.py dng input.dng tmp/render
uv run --no-project tools/replay.py burst --output-dir tmp/merge --dump-linear input.rzsl
uv run --no-project tools/replay.py burst --output-dir tmp/merge --dump-linear path/to/dng-burst
uv run --no-project tools/replay.py packed --input input.rgba16f --config input.txt --output-dir tmp/render
```

**These remain diagnostic stages, not a complete app-equivalent pipeline.**
The DNG helper currently requires RAWR provenance, RGGB, DualRcdVng4, neutral
tone controls, and no film simulation. The burst tool accepts RZSL or a
name-sorted DNG directory and exports merge intermediates. Packed replay has
separate render controls and experimental film presets.

Packed replay also supports `--rcd` for the production RCD demosaicer, using
the packed CFA input. It cannot be combined with quadfix or RGB input modes.
The DNG wrapper still validates DualRcdVng4 recipes; `--rcd` is a packed-runner
override for controlled comparisons.

Packed replay accepts `--technical-lut-dwg path/to/look.cube` to replace the
RAWR NTRL render with a technical LUT at full intensity. Input is converted
to DaVinci Wide Gamut / DaVinci Intermediate. Output uses **Use directly**:
the LUT must produce display-ready values treated as encoded sRGB, with no
additional output color-space conversion. This option cannot be combined with
`--film`. It does not change highlight recovery or its compression; use
`--app-coloropp --app-compression 0` to retain Inpaint Opposed reconstruction
while bypassing its separate SDR compression during a comparison.

The intended replacement is one production-backed replay pipeline: single DNG,
RZSL burst, or explicit DNG burst/batch; a versioned recipe plus parameter
overrides; the app's processing stages and output encoding. It must reject
unsupported settings explicitly rather than silently substitute defaults.

For HDR+ performance comparisons, burst replay supports `--repeat N` to reuse the
coordinator and decoded frames, and `--dump-cfa` to export the full-precision
normalized Bayer output as `.cfa.f32`.

## Hybrid Rexture bundles

A burst from a Hybrid Rexture lens (1x/3.2x/4.3x 50DCG: full-size detail merge plus a
DCG ring merge) dumps one `.rzsl` holding both bursts: the ring (donor) frames at the
preview geometry, then the full-size frames at 2x that geometry. Every frame's metadata
carries `rawrHybridRole` (`donor` or `full`); the donor frames also carry
`rawrHybridBaseIndex` (which full frame is the base), `rawrHybridFullCount`,
`rawrRawHotPx`, `rawrRextureDetailRestore` and `rawrRextureMovingRestore`. A capture
whose full-size frames could not be encoded carries `rawrHybridIncomplete` on every
donor frame and replays as the donor burst alone (with a warning).

The burst tool detects the mixed geometry and runs the app's hybrid pipeline in one
command: the binned base as the donor merge's alignment anchor (`rawr::raw_ingress
BayerBinner`, the same reduction `SessionEngine::prepareHybridBurst` uses), Merge B
(donor Rexture, both restore stages off), Merge A (full-size Rexture, both restore
stages on), the chroma transfer (`ChromaTransferGpu`), the DCG-prior luma denoise
(`LumaDenoiseGpu`), the optional hybrid luma-from-demosaic step (`--hybrid-luma-demosaic
1`, AMaZE on the hybrid CFA; app default on) and the 16-bit CFA projection.

```sh
uv run --no-project tools/replay.py burst --output-dir tmp/hybrid --dump-linear \
  --export-merged-dng tmp/hybrid/merged.dng burst.rzsl
```

For A/B debugging, `--hybrid-no-transfer` projects Merge A alone (no donor chroma),
`--hybrid-no-luma` skips the luma denoise, and `--dump-donor` also writes the donor
(Merge B) linear RGB. `--hybrid-detail-restore 0|1` and `--hybrid-moving-restore 0|1`
override Merge A's Rexture restore stages (both default on), `--hybrid-luma-band0 F`
sets Merge A's rx_even band-0 luma target (default 0.03, 0 = off), and
`--hybrid-luma-demosaic 0|1` enables the hybrid luma-from-demosaic step (default off in
the replay tool so older runs repeat; the app defaults it on, `debug.rawr.hybrid_demosaic=0`
turns it off). The full-size merge runs whole-frame; a 50 MP Rexture arena is ~3.4 GB, so
host runs need that much free RAM.

The hybrid full-size merge runs with `Config::lumaBand0Target` (rx_even's grain evening
with a lower luma target for band 0, 1 px): the route skips the demosaic, so the
pixel-scale luma alternation the Rexture per-site kernel leaves shows as a checkerboard
at high zoom. rx_even's default target (0.25) leaves an 11-frame merge (`m ~ 0.09`)
untouched; the lower target evens the 1 px luma band by its energy (noise scaled by
sqrt(T / m), detail kept, no 2 x 2 structure). The standard Rexture route and the hybrid
donor keep 0 (`debug.rawr.hybrid_luma_band0=0` on the device turns it off for A/B).

`luma_demosaic_swap.comp` (`LumaDemosaicGpu`) finishes the checkerboard: the hybrid RGB
is projected to CFA by `preparePackedCfa` (unity LSC, the session CFA), demosaiced with
the shot's algorithm (AMaZE / RCD / Dual), and only the demosaic **luma** is taken —
`dst = src + (Y_dem - Y_src)`, the hybrid donor chroma stays. Demosaic of a CFA
projection turns the 2 px luma alternation into colour differences, so keeping the
hybrid chroma discards that speckle. Measured on the 14:14 50 MP hybrid bundle (512 x 512
crops, band0 0.03):

| region | metric | before | after luma demosaic |
|---|---|---|---|
| flat | `Y` 2x2 parity (rms) | 0.000264 | 0.000177 (-33%) |
| texture | `Y` 2x2 parity (rms) | 0.001904 | 0.001602 (-16%) |
| flat | `Y` gradient | 0.00097 | 0.00086 |
| texture | `Y` gradient | 0.00582 | 0.00558 |
| both | chroma `R-G` parity | 0.000017 / 0.000735 | unchanged |

Whole-frame flat/edge parity: global 0.000270 -> 0.000203, flat 0.000169 -> 0.000116,
edge 0.001229 -> 0.001056. The capture-sharpening full-RGB path (`CS_FLAG_FULL_RGB`) is
unchanged: the render input is still full RGB at every pixel.

### Replay parity notes

- Replay is deterministic on the host: two runs of the same bundle produce a
  byte-identical `merged.dng`.
- The host replay uses the app's SPIR-V verbatim. `chroma_transfer`, `luma_denoise`
  and `raw_zsl_codec_decode` must be compiled with the app's flags (plain `glslc`, no
  `-O`/`--target-env`); the multiframe merge shaders keep `-O --target-env=vulkan1.1`
  as in the app CMake.
- Against production on the same capture the replay is not bit-identical: ~0.10% mean
  absolute difference (corr 0.99996, 92% of samples within 16 codes, no seam/column
  signature, per-channel gain within 0.03%). The residual is GPU float codegen
  (FMA fusion/reassociation, rsqrt precision) between the device driver and llvmpipe,
  amplified through Rexture's block matching and noise gates; the RZSL input itself is
  lossless.
- `ChromaTransferGpu::record` binds the descriptor set again before the full-size apply
  pass: the coring passes rebind set 0 with the core layout, and a stale set on the
  apply pipeline crashes lavapipe.
