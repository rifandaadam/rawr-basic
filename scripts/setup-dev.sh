#!/usr/bin/env bash
# Installs the Linux/WSL build+test toolchain for Rawr Basic (Debian/Ubuntu).
# See docs/dev-environment.md for the full explanation and per-OS notes.
#
#   sudo ANDROID_SDK_ROOT="$HOME/Android/Sdk" bash scripts/setup-dev.sh
#
# Idempotent: re-running only fills in what is missing. Installs apt packages,
# `uv`, Mesa's software Vulkan (headless GPU tests) and, unless the SDK manager
# is already present, the Android SDK packages pinned by the project.
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "Run as root: sudo ANDROID_SDK_ROOT=\"\$HOME/Android/Sdk\" bash scripts/setup-dev.sh" >&2
  exit 1
fi

SDK="${ANDROID_SDK_ROOT:-/opt/android-sdk}"
CMDTOOLS_VER="${CMDTOOLS_VER:-13114758}"   # commandline-tools build number; bump if retired

echo "== apt packages =="
apt-get update
apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build pkg-config ccache git curl ca-certificates unzip xz-utils \
  openjdk-17-jdk-headless python3 python3-venv \
  libvulkan-dev vulkan-tools glslang-tools mesa-vulkan-drivers \
  ffmpeg libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev libavdevice-dev \
  libexif-dev zlib1g-dev libzstd-dev liblzma-dev libbz2-dev
apt-get install -y --no-install-recommends glslc || echo "WARN: glslc unavailable; host shader build will fail"

echo "== uv (needed by the native Android build and host tests) =="
if ! command -v uv >/dev/null 2>&1; then
  curl -LsSf https://astral.sh/uv/install.sh | env UV_INSTALL_DIR=/usr/local/bin UV_NO_MODIFY_PATH=1 sh
fi

echo "== Android SDK -> $SDK =="
SM="$SDK/cmdline-tools/latest/bin/sdkmanager"
if [ ! -x "$SM" ]; then
  mkdir -p "$SDK/cmdline-tools"
  tmp="$(mktemp -d)"
  curl -LsSf -o "$tmp/cmdtools.zip" \
    "https://dl.google.com/android/repository/commandlinetools-linux-${CMDTOOLS_VER}_latest.zip"
  unzip -q "$tmp/cmdtools.zip" -d "$SDK/cmdline-tools"
  rm -rf "$SDK/cmdline-tools/latest"
  mv "$SDK/cmdline-tools/cmdline-tools" "$SDK/cmdline-tools/latest"
  rm -rf "$tmp"
fi
export ANDROID_HOME="$SDK" ANDROID_SDK_ROOT="$SDK"
yes | "$SM" --sdk_root="$SDK" --licenses >/dev/null 2>&1 || true
"$SM" --sdk_root="$SDK" \
  "platform-tools" "platforms;android-36" "build-tools;36.0.0" \
  "ndk;29.0.14206865" "cmake;3.31.6"

echo
echo "Done. Point the project at the SDK (git-ignored):"
echo "  printf 'sdk.dir=%s\\n' \"$SDK\" > local.properties"
echo "Then verify: cmake -S tests -B tmp/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug && cmake --build tmp/host-tests --parallel 4 && ctest --test-dir tmp/host-tests --output-on-failure"
echo "And: ./gradlew --no-daemon :app:assembleDebug"
