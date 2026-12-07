<p align="center">
  <img src="docs/assets/rawr-logo.png" alt="Rawr logo" width="200">
</p>

# Rawr Basic

> **Rawr Basic - an independent Rawr build for the Xiaomi 17 Ultra.**
> Based on Rawr 0.5.1 by Fidocia Wima Adityawarman (GPL-3.0-only, see `NOTICE` and `LICENSE`):
> [github.com/adityawarmanfw/rawr](https://github.com/adityawarmanfw/rawr)
>
> Most of what this build adds on top of Ed's Rawr comes from **Rawr 17U by Paulo Goncalves
> ([@utalpt](https://github.com/utalpt))**, the Xiaomi 17 Ultra fork these sources grew out of. Paulo does not
> maintain this repository; the credits for that work are below.
>
> It follows Ed's `main` directly and carries no history from any other fork. Not affiliated with or endorsed
> by the original author.
>
> The release build installs as `com.rawr.basic` ("Rawr Basic") and the debug build as
> `com.rawr.basic.debug` ("Rawr Basic Debug"), so it sits next to an installed Rawr and the two builds are easy
> to tell apart in the launcher. The Renderer is named after its build as well ("Rawr Basic Renderer",
> "Rawr Basic Debug Renderer") in the share and open-with list. The code namespace stays
> `com.rawr.camera`, which keeps upstream's Kotlin on its own paths and merges clean.

## Credits

This repository is maintained by [@rifandaadam](https://github.com/rifandaadam). The code in it is the work of
several hands, and most of what makes the 17 Ultra build differ from Ed's Rawr started in Rawr 17U:

- **Fidocia Wima Adityawarman ([@adityawarmanfw](https://github.com/adityawarmanfw))** - Rawr itself, the base
  this build tracks (`adit/main`).
- **Paulo Goncalves ([@utalpt](https://github.com/utalpt))** - **Rawr 17U**, the Xiaomi 17 Ultra fork these
  sources were taken from (GPL-3.0-only, see `NOTICE`). Its work is what this tree still carries apart from
  Ed's `main`, including the capture screen, the film sheet and the look sheet, the top sheet and the scope
  cards, settings search with its build-time index, the language pack and its import/export, the Java Camera2
  backend and the 50 MP stills with `50>25` binning, the 4K60 GPU video path, and the changes from the
  contributors folded in below.
- **the-marox** - the Xiaomi 15 work (GLES bridge for RAW16/RAW10, ToF focus, flicker-sensed AE, the
  Gyroflow log, the HEVC encoder prewarm), and PR #16 for the 14 mm 50 MP on the CPU upload.
- **apos-fandango** - ideas from the Rawr X14U fork behind the ALL PARAMS film tab and the per-photo look
  recipe, as credited in those sources.
- **@agabey_42** and **@arcticstellar** - the Turkish and Bengali translations.
- **Mateusz**, **PredatorWoah**, **Matthew**, **Pawel Warchol** - further fixes folded in along the way.

Paulo's own fork carries features this tree no longer has, dropped here on purpose: 200 MP stills, the LOFIC
lens, the Photography Kit grip and Watch Remote. Do not look for them in this build. `legacy/xiaomi-17u`
keeps the history, and [`CHANGELOG.md`](CHANGELOG.md) records what each change was.

## Download

Builds come from CI rather than from a release page:

- **Debug build** runs on every push to `main`. Grab `rawr-debug-<sha>` from the run's artifacts
  (Actions > Debug build > Artifacts). The APK installs as `com.rawr.basic.debug` with the launcher
  name "Rawr Basic Debug".
- **Release** is built from a `v<Ed's version>-basic.<N>` tag (for example `v0.5.1-basic.1`); it needs the
  signing secrets described in [build and signing](docs/build.md). The APK installs as `com.rawr.basic`
  with the launcher name "Rawr Basic".
- Lens setup (50 MP, vendor keys, merge limits) ships inside the APK. After restoring an older backup or
  editing lenses, use **Settings > Lenses > Reset to device default** (bottom of the list).
- Optional settings preset: [`presets/RawrBasic-recommended.zip`](presets/RawrBasic-recommended.zip), imported
  with **Settings > System > About > Backup > Import Backup**. Settings only, no lens profiles.

## What this build carries

- **Rawr, as Ed ships it**: the capture screen, film simulation with its look sheet and presets, the
  Renderer (DNG import, look editing, export), video recording with the GPU pipeline, white balance by
  pick, settings search, the languages and the themes. Every entry lives in [CHANGELOG.md](CHANGELOG.md).
- **Ed's `main` up to #170** (26 Nov 2026): quad remosaic for the on-chip-lens sensors (#166, #169),
  Rexturation no longer drawing dotted lines along clipped and steep edges (#168), and the shading-aware
  denoise of multiframe chroma (#170).
- **The Xiaomi 17 Ultra's 50 MP RAW stills**: the vendor stream use case is set from Rawr's own Java
  Camera2 backend, so a lens can expose a full-size still the NDK cannot ask for. See
  [How 50 MP is reached](#how-50-mp-is-reached) and [`docs/xiaomi-17u-50mp.md`](docs/xiaomi-17u-50mp.md).
- **Its own application ids**, so it installs beside Rawr and the two can be compared on one phone:
  `com.rawr.basic`, `com.rawr.basic.debug`, `com.rawr.basic.benchmark`. The shortcuts and the
  `scripts/ui` / `tools/phone-performance` package names follow them.

## How 50 MP is reached

Xiaomi's HAL only delivers full-size frames to an output created with the vendor stream use case `0x80103`
(not listed in `availableStreamUseCases`). The NDK can set neither the use case nor the session operating
mode, so these lenses run on Rawr's Java Camera2 backend, which sets both through `OutputConfiguration`
and `SessionConfiguration` (any lens with a use case or operating mode uses it automatically). The rest is
configuration, from the lens profile:

| | Viewfinder | Still stream | Notes |
|---|---|---|---|
| 50 MP (main, UW) | 4096x3072 binned | 8192x6144 | `current_mode` 0 and `xiaomi.remosaic.enabled` 1, scope **Still** only |
| 50 MP (tele) | 4080x3072 binned | 8160x6144 | `current_mode` 1, scope **Still** only |

The full-size output needs a CPU + RenderScript reader (usage `0x100003`) so Xiaomi's cameraserver accepts
the unadvertised size. The session also needs a small companion output (without it every request fails) and
the still request carries the full-size and companion outputs only; adding the binned RAW stalls the HAL.
Details, logs and the failed attempts are in [`docs/xiaomi-17u-50mp.md`](docs/xiaomi-17u-50mp.md).

The experimental hybrid path — a 12.5 MP DCG merge with the 50 MP still's detail injected back, on
its own `3.2x 50DCG` lens — is documented in [`docs/hybrid_detail.md`](docs/hybrid_detail.md).

An Android RAW based camera application with GPU image processing, film simulation, JPEG/DNG
capture, video recording, and DNG renderer.

Requires RAW camera access and compatible Vulkan hardware. General device compatibility is not yet
established.

## Following Ed's Rawr

`adit` points at Ed's repository, `origin` at this one. Upstream changes merge straight in:

```sh
git fetch adit
git merge adit/main
```

Because the code namespace is upstream's, only the files Ed touched change; this build's own work
(the application ids, the shortcut targets, the adb package names) stays where it is.

## Build

Use JDK 17, an Android SDK, and `uv` on `PATH` (the native build needs it, `~/.local/bin` is enough).
Install the pinned components:

```sh
sdkmanager 'platforms;android-36' 'build-tools;36.0.0' 'ndk;29.0.14206865' 'cmake;3.31.6'
export ANDROID_HOME=/path/to/android-sdk
./gradlew :app:assembleDebug
```

Debug APK: `app/build/outputs/apk/debug/app-debug.apk`. Install explicitly with `adb install -r <apk>`.
The debug application ID is `com.rawr.basic.debug`; release uses `com.rawr.basic`.

See [build and signing](docs/build.md), [native architecture](app/src/main/cpp/ARCHITECTURE.md),
and [native modules](native/README.md).

## Checks

```sh
./gradlew :app:testDebugUnitTest :app:testReleaseUnitTest :app:lintDebug :app:lintRelease
cmake -S tests -B tmp/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build tmp/host-tests --parallel 4
ctest --test-dir tmp/host-tests --output-on-failure
uv run --no-project tools/release/repository_hygiene.py
```

See [host tests](tests/README.md) for dependencies and sanitizers, and
[offline replay](docs/replay.md) for the retained MoltenVK tools and limitations.

## License

See [LICENSE](LICENSE), [NOTICE](NOTICE), and [third-party notices](THIRD_PARTY_NOTICES.md).
