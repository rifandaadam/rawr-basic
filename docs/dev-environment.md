# Development environment (fresh machine)

Everything a new machine needs to build and test Rawr Basic, without reading
the build scripts. The pinned versions below are the ones the project actually
uses; the "source of the pin" column says where each comes from if you want to
confirm it.

## 1. What you need, and why

| Tool | Version / pin | Needed for | Source of the pin |
|---|---|---|---|
| JDK | **17** | Gradle + Kotlin (toolchain 17) | `app/build.gradle.kts` (`jvmToolchain(17)`, `compileOptions` 17) |
| Gradle | **8.11.1** (wrapper) | build | `gradle/wrapper/gradle-wrapper.properties` |
| Android Gradle Plugin | **8.10.1** | build | `build.gradle.kts` |
| Kotlin / Compose compiler | **2.2.21** | build | `build.gradle.kts` |
| Android SDK platform | **android-36** | `compileSdk` 36 | `app/build.gradle.kts` |
| Android build-tools | **36.0.0** | packaging | `app/build.gradle.kts` |
| Android NDK | **29.0.14206865** | native libs (arm64-v8a) | `app/build.gradle.kts` (`ndkVersion`) |
| SDK CMake | **3.31.6** | native build | `app/build.gradle.kts` (`externalNativeBuild.cmake.version`) |
| `uv` | latest | native build helper **and** host Python tools | `README.md`, `docs/build.md` |
| C++20 compiler (gcc/clang) | gcc 13+ / clang 16+ | host tests | `tests/CMakeLists.txt` |
| CMake (system) | **≥ 3.24** | host tests | `tests/CMakeLists.txt` |
| Ninja | any | host test generator | `tests/README.md` |
| Vulkan headers + loader | 1.x | host GPU tests | `tests/CMakeLists.txt` (`find_package(Vulkan REQUIRED)`) |
| Vulkan implementation | real GPU, or **Mesa lavapipe** (headless Linux) / **MoltenVK** (macOS) | GPU tests | `tests/README.md` |
| `glslc` (shaderc) | any | compiles `.comp` shaders to SPIR-V | `tests/CMakeLists.txt` (`find_program(GLSLC REQUIRED)`) |
| FFmpeg + `ffprobe` + dev headers | 6+ | `mov_muxer`, `hevc_*`, container tests | `tests/CMakeLists.txt`, `tests/README.md` |
| `git`, `curl`, `unzip`, `ca-certificates` | any | tooling / Android SDK unpack | — |
| `gh` | any | optional: open PRs | — |
| `ccache` | any | optional: faster native rebuilds | — |

Environment variables / files:
- `ANDROID_HOME` (or an untracked `local.properties` with `sdk.dir=...`).
- `JAVA_HOME` pointing at **JDK 17** (a machine with only JDK 21 will fail the
  Kotlin toolchain unless a 17 is installed).
- `uv` on `PATH` — the **Android native build needs it**, not just the tests.
- `$HOME/.local/bin` on `PATH` for locally installed `uv`/`gh`; SDK
  `platform-tools` on `PATH` for `adb`.

First builds need network access (Maven artifacts, pinned libadrenotools
sources, and `uv` fetching the host-test Python packages on first run).

## 2. Linux / WSL (Ubuntu 22.04+)

For an **Acode / Alpine Linux aarch64** machine (kernel Android, no apt, x86_64-only
SDK binaries) see [acode-alpine-setup.md](acode-alpine-setup.md) instead.

One-shot (Debian/Ubuntu, as root — this installs apt packages, `uv`, Mesa
lavapipe and, unless `ANDROID_SDK_ROOT` is set, an Android SDK under
`/opt/android-sdk`):

```sh
sudo ANDROID_SDK_ROOT="$HOME/Android/Sdk" bash scripts/setup-dev.sh
```

Then point the project at the SDK (git-ignored):

```sh
printf 'sdk.dir=%s\n' "${ANDROID_SDK_ROOT:-/opt/android-sdk}" > local.properties
```

Manual equivalent for the system packages:

```sh
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build pkg-config ccache git curl ca-certificates unzip xz-utils \
  openjdk-17-jdk-headless python3 python3-venv \
  libvulkan-dev vulkan-tools glslang-tools mesa-vulkan-drivers \
  ffmpeg libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev libavdevice-dev \
  libexif-dev zlib1g-dev libzstd-dev liblzma-dev libbz2-dev
sudo apt-get install -y --no-install-recommends glslc || true
curl -LsSf https://astral.sh/uv/install.sh | sudo env UV_INSTALL_DIR=/usr/local/bin UV_NO_MODIFY_PATH=1 sh
```

Android SDK from the command line (if not using Android Studio):

```sh
SDK="$HOME/Android/Sdk"; VER=13114758   # commandline-tools build; bump if retired
mkdir -p "$SDK/cmdline-tools"
curl -LsSf -o cmdtools.zip "https://dl.google.com/android/repository/commandlinetools-linux-${VER}_latest.zip"
unzip -q cmdtools.zip -d "$SDK/cmdline-tools"
mv "$SDK/cmdline-tools/cmdline-tools" "$SDK/cmdline-tools/latest"
export ANDROID_HOME="$SDK" ANDROID_SDK_ROOT="$SDK"
yes | "$SDK/cmdline-tools/latest/bin/sdkmanager" --licenses
"$SDK/cmdline-tools/latest/bin/sdkmanager" \
  "platform-tools" "platforms;android-36" "build-tools;36.0.0" "ndk;29.0.14206865" "cmake;3.31.6"
```

WSL note: build inside WSL, not from Windows. Windows `gradlew.bat` cannot use
a `\\wsl.localhost\...` UNC working directory, so it silently falls back to
`C:\Windows`. If the repo lives on the Windows side, use a normal drive path
(e.g. `C:\dev\rawr-basic`) there instead.

## 3. macOS

```sh
brew install openjdk@17 cmake ninja ffmpeg uv vulkan-headers vulkan-loader molten-vk
# export JAVA_HOME to the brew openjdk@17 prefix; install the Android SDK via
# Android Studio's SDK Manager (platform 36, build-tools 36.0.0, NDK 29.0.14206865, CMake 3.31.6)
```

MoltenVK is the Vulkan implementation the host GPU tests use on macOS (see
`docs/build.md`). Shaders for the **Android** build compile with the NDK's own
`glslc.exe`/`glslc`.

## 4. Windows

- Install **JDK 17** and **Android Studio**; in SDK Manager install platform
  **36**, build-tools **36.0.0**, NDK **29.0.14206865**, CMake **3.31.6**.
- Set `JAVA_HOME` and `ANDROID_HOME` (or `local.properties` with `sdk.dir`).
- The Android app builds fine from a normal drive path with `gradlew.bat`.
  Do **not** use a WSL UNC path as the project directory (see the WSL note).
- The host CMake tests are optional on Windows (they need MSVC + Vulkan SDK +
  FFmpeg dev libraries); the app build does not need them.

## 5. Verify the setup

Run from the repo root and expect the results shown (counts drift as tests are
added; the point is "all pass"):

```sh
# Host C++/GPU tests (needs Ninja, glslc, Vulkan, FFmpeg, uv)
cmake -S tests -B tmp/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build tmp/host-tests --parallel 4
ctest --test-dir tmp/host-tests --output-on-failure          # ~94 tests

# Android build + JVM tests + lint
./gradlew --no-daemon :app:assembleDebug                      # app/build/outputs/apk/debug/app-debug.apk
./gradlew --no-daemon :app:testDebugUnitTest                  # ~610 tests
./gradlew --no-daemon :app:lintDebug
```

## 6. Common problems

- **`SDK location not found`** — set `ANDROID_HOME` or `local.properties`
  (`sdk.dir=...`, git-ignored).
- **Gradle "No matching toolchain / JDK 17 not found"** — only a newer JDK is
  installed; install JDK 17 and point `JAVA_HOME` at it.
- **Vulkan tests fail "no device"** — install `mesa-vulkan-drivers` (lavapipe)
  on headless Linux, or MoltenVK on macOS; a real GPU driver also works.
- **`glslc: not found`** — install `glslc` (shaderc); it compiles the compute
  shaders during the host build.
- **`uv` not found during the native build** — install `uv` and put it on
  `PATH`; the Android native build invokes it.
- **FFmpeg/`ffprobe` missing** — the `mov_muxer`, `hevc_*` and container tests
  need the binaries and the dev headers.

## 7. Reference machine (what was verified)

Ubuntu 26.04 (WSL2), x86_64, all of the above installed as root and green:

- gcc/g++ 15.2, cmake 4.2.3 (host) + SDK cmake 3.31.6, ninja 1.13.2, glslc
  (shaderc 2026.1), ccache
- OpenJDK 17.0.21, Gradle wrapper 8.11.1, AGP 8.10.1, Kotlin 2.2.21
- Android SDK: NDK 29.0.14206865, platforms;android-36, build-tools;36.0.0,
  platform-tools (adb)
- Vulkan loader 1.4.341 + Mesa lavapipe (software ICD, headless)
- FFmpeg 8.0.1 + libav* dev headers
- `uv` 0.14.0 (/usr/local/bin), Python 3.14

Verified results: host suite **94/94**, `assembleDebug` produces a ~65 MB
`app-debug.apk`, JVM unit tests **610/610**, `lintDebug` clean.
