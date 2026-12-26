# Instalasi Fresh Machine: Acode / Alpine Linux aarch64

Catatan lengkap setup dev environment Rawr Basic di mesin **Acode (Alpine Linux aarch64, kernel Android)**.
Dipakai untuk memulihkan mesin dari nol. Semua workaround ada **di luar repo** (tidak mengubah file tracked);
satu-satunya file di repo adalah `local.properties` (git-ignored) dan catatan ini sendiri.

Status verifikasi terakhir (commit `3f5108b9`):
- Host C++/GPU tests: **97/97 lulus**
- `:app:assembleDebug`: **SUCCESS** → `app/build/outputs/apk/debug/app-debug.apk` (~60 MB, 6 native lib arm64-v8a)
- `:app:testDebugUnitTest`: **610/610 lulus**
- `:app:lintDebug`: 44 error pre-existing di source (bukan masalah environment)

---

## 0. Kenali mesinnya dulu

```sh
uname -m            # aarch64
cat /etc/os-release # Alpine Linux 3.21
uname -a            # kernel Android (6.12.x-android16)
```

Konsekuensi penting:
- `scripts/setup-dev.sh` (apt/Debian) **tidak bisa dipakai** — pakai `apk`.
- Google hanya rilis SDK/NDK Linux **x86_64** (kecuali NDK r31-beta1 linux-arm64) → binary x86_64 dijalankan via
  `qemu-x86_64` + glibc sysroot. Tidak ada `binfmt_misc`/CAP_SYS_ADMIN, jadi harus lewat wrapper eksplisit.
- `HOME=/public`, tapi `user.home` Java = `/root` → **Gradle home di `/root/.gradle`**.
- Jangan pakai clang untuk host tests: `AePostGainCurve.h` tidak `#include <cstdint>`, clang gagal; GCC 14 dipakai
  dengan 2 flag workaround (lihat §2).

---

## 1. Clone repo

Direktori kerja sudah ada `.commandcode/` sehingga `git clone .` gagal; init + fetch manual:

```sh
cd "/public/rawr basic"
git init -b main
git remote add origin https://github.com/rifandaadam/rawr-basic.git
git fetch origin
git checkout -B main origin/main
```

---

## 2. Paket Alpine (`apk`)

```sh
apk update
apk add --no-cache \
  build-base cmake ninja-build pkgconf ccache git curl ca-certificates unzip xz bash \
  openjdk17-jdk python3 py3-pip uv \
  vulkan-loader vulkan-loader-dev vulkan-headers vulkan-tools \
  glslang shaderc mesa-vulkan-swrast \
  ffmpeg ffmpeg-dev libexif-dev zlib-dev zstd-dev xz-dev bzip2-dev \
  android-tools qemu-x86_64 gcompat ccache
```

Nama paket Alpine yang berbeda dari daftar Ubuntu di `docs/dev-environment.md`:
| Ubuntu | Alpine |
|---|---|
| `openjdk-17-jdk-headless` | `openjdk17-jdk` (tidak ada `-headless`) |
| `xz-utils` | `xz` |
| `libvulkan-dev` | `vulkan-loader-dev` + `vulkan-headers` |
| `glslc` | `shaderc` (menyediakan `/usr/bin/glslc`) |
| `mesa-vulkan-drivers` | `mesa-vulkan-swrast` (lavapipe) |

Catatan: paket `ninja-build` menaruh binary di `/usr/lib/ninja-build/bin/ninja`; wajib symlink:

```sh
ln -sf /usr/lib/ninja-build/bin/ninja /usr/local/bin/ninja
```

Versi terpasang saat ini: OpenJDK 17.0.18, cmake 3.31.1, ninja 1.12.1, uv 0.5.31, ffmpeg 6.1.2,
shaderc 2024.0, qemu-x86_64 9.1.2, gcompat 1.1.0.

(Opsional) `clang19 clang19-extra-tools` sempat dipasang untuk coba-coba, tidak dipakai.

---

## 3. Host tests (C++ / GPU headless)

GCC 14 Alpine lebih ketat dari CI (Ubuntu) dan `-Werror` aktif:
- `tests/native/renderer_bayer_bin_test.cpp:14` kena `-Werror=range-loop-construct`
- `app/src/main/cpp/color/AePostGainCurve.h` memakai `int32_t` tanpa `<cstdint>`

Workaround lewat flag CMake (kode repo **tidak** diubah):

```sh
cd "/public/rawr basic"
cmake -S tests -B tmp/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-Wno-error=range-loop-construct -include cstdint"
cmake --build tmp/host-tests --parallel 6
ctest --test-dir tmp/host-tests --output-on-failure
```
Hasil: **97/97 tests passed** (termasuk Vulkan tests via Mesa lavapipe).

---

## 4. glibc x86_64 sysroot (`/opt/x86_64-glibc`)

Dibutuhkan agar binary x86_64 (aapt2, zipalign, dll.) jalan di bawah `qemu-x86_64`.

```sh
mkdir -p /opt/x86_64-glibc /tmp/x86dl && cd /tmp/x86dl
curl -sLO https://deb.debian.org/debian/pool/main/g/glibc/libc6_2.36-9+deb12u14_amd64.deb
curl -sLO https://deb.debian.org/debian/pool/main/g/gcc-12/libgcc-s1_12.2.0-14+deb12u1_amd64.deb
for d in libc6_*.deb libgcc-s1_*.deb; do
  mkdir -p x && (cd x && ar x "../$d" && tar -xf data.tar.xz -C /opt/x86_64-glibc)
  rm -rf x
done
ln -sfn lib/x86_64-linux-gnu /opt/x86_64-glibc/lib64
```

Cek: `qemu-x86_64 -L /opt/x86_64-glibc <binary-x86_64> ...` (tanpa `-L` akan error
`Could not open '/lib64/ld-linux-x86-64.so.2'`).

---

## 5. Android SDK

1. **cmdline-tools** (berbasis Java → jalan native di JVM aarch64):

```sh
SDK=/opt/android-sdk
mkdir -p "$SDK/cmdline-tools" /tmp/dl && cd /tmp/dl
curl -LsSf -o cmdtools.zip https://dl.google.com/android/repository/commandlinetools-linux-13114758_latest.zip
unzip -q -o cmdtools.zip -d "$SDK/cmdline-tools"
mv "$SDK/cmdline-tools/cmdline-tools" "$SDK/cmdline-tools/latest"
```

2. **Paket SDK** (sebagian binary-nya x86_64, tapi sdkmanager sendiri aman di JVM):
```sh
export JAVA_HOME=/usr/lib/jvm/java-17-openjdk
export ANDROID_HOME=/opt/android-sdk ANDROID_SDK_ROOT=/opt/android-sdk
export PATH="$JAVA_HOME/bin:$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
yes | sdkmanager --licenses >/dev/null 2>&1 || true
sdkmanager "platform-tools" "platforms;android-36" "build-tools;36.0.0"
```
Hasil: `platform-tools`, `platforms/android-36`, `build-tools/36.0.0`.

3. **Wrapper qemu untuk build-tools x86_64**:
```sh
BT=/opt/android-sdk/build-tools/36.0.0
for f in aapt aapt2 aidl bcc_compat dexdump llvm-rs-cc split-select zipalign; do
  mv "$BT/$f" "$BT/$f.real"
  printf '#!/bin/sh\nexec /usr/bin/qemu-x86_64 -L /opt/x86_64-glibc "%s.real" "$@"\n' "$BT/$f" > "$BT/$f"
  chmod +x "$BT/$f"
done
```

4. **Override aapt2 milik AGP**: AGP mengunduh `aapt2-8.10.1-12782657-linux` (x86_64) ke cache Gradle
   saat build pertama (gagal di `processDebugResources`). Ambil binary itu dan bungkus:

```sh
mkdir -p /opt/sdk-x86-wrappers
A=$(find /root/.gradle/caches -path '*aapt2-8.10.1-12782657-linux/aapt2' | head -1)
cp "$A" /opt/sdk-x86-wrappers/aapt2.real
cat > /opt/sdk-x86-wrappers/aapt2 <<'EOF'
#!/bin/sh
exec /usr/bin/qemu-x86_64 -L /opt/x86_64-glibc /opt/sdk-x86-wrappers/aapt2.real "$@"
EOF
chmod +x /opt/sdk-x86-wrappers/aapt2
mkdir -p /root/.gradle
printf 'android.aapt2FromMavenOverride=/opt/sdk-x86-wrappers/aapt2\n' >> /root/.gradle/gradle.properties
```
   (Kalau cache Gradle terhapus, jalankan sekali `assembleDebug` untuk memunculkan artifact-nya lalu ulangi.)

5. **SDK CMake 3.31.6 (arm64, glibc → butuh `gcompat`)**:
```sh
curl -LsSf -o /tmp/cmake-arm64.tar.gz \
  https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-linux-aarch64.tar.gz
tar -xzf /tmp/cmake-arm64.tar.gz -C /tmp
rm -rf /opt/android-sdk/cmake/3.31.6 && mkdir -p /opt/android-sdk/cmake/3.31.6
cp -a /tmp/cmake-3.31.6-linux-aarch64/. /opt/android-sdk/cmake/3.31.6/
cp /usr/local/bin/ninja /opt/android-sdk/cmake/3.31.6/bin/ninja    # ninja native musl
cat > /opt/android-sdk/cmake/3.31.6/source.properties <<'EOF'
Pkg.Revision = 3.31.6
Pkg.Path = cmake;3.31.6
Pkg.Desc = CMake 3.31.6
EOF
```

6. **NDK**: satu-satunya build linux-arm64 resmi adalah r31-beta1, ditaruh di slot yang di-pin
   `app/build.gradle.kts` (`ndkVersion = 29.0.14206865`):

```sh
curl -LsSf -o /tmp/ndk-arm64.zip https://dl.google.com/android/repository/android-ndk-r31-beta1-linux-arm64.zip
unzip -q /tmp/ndk-arm64.zip -d /tmp
mkdir -p /opt/android-sdk/ndk
mv /tmp/android-ndk-r31-beta1 /opt/android-sdk/ndk/29.0.14206865
sed -i 's/^Pkg.Revision = .*/Pkg.Revision = 29.0.14206865/' /opt/android-sdk/ndk/29.0.14206865/source.properties

NDK=/opt/android-sdk/ndk/29.0.14206865
# AGP memanggil llvm-strip dari prebuilt/linux-x86_64
ln -sfn linux-arm64 "$NDK/toolchains/llvm/prebuilt/linux-x86_64"
# app/src/main/cpp/CMakeLists.txt hardcode host shader-tools/linux-x86_64/glslc
mkdir -p "$NDK/shader-tools/linux-x86_64"
ln -sf /usr/bin/glslc "$NDK/shader-tools/linux-x86_64/glslc"
```

---

## 6. Environment & konfigurasi Gradle

`/etc/profile.d/rawr-android.sh` (dimuat otomatis di login shell):
```sh
export JAVA_HOME=/usr/lib/jvm/java-17-openjdk
export ANDROID_HOME=/opt/android-sdk
export ANDROID_SDK_ROOT=/opt/android-sdk
export PATH="$JAVA_HOME/bin:$ANDROID_HOME/platform-tools:$ANDROID_HOME/cmdline-tools/latest/bin:/usr/local/bin:$PATH"
```

`/public/rawr basic/local.properties` (git-ignored):
```properties
sdk.dir=/opt/android-sdk
```

**Init script Gradle** untuk Robolectric di aarch64 (`/root/.gradle/init.d/conscrypt-aarch64.gradle`):
Robolectric 4.14.1 memakai `conscrypt-openjdk-uber:2.5.2` yang tidak punya native aarch64
(`UnsatisfiedLinkError: no conscrypt_openjdk_jni-linux-aarch_64`); memaksa 2.10.0 malah SIGSEGV karena
native-nya glibc-only di musl. Solusinya matikan Conscrypt provider untuk JVM test:

```groovy
allprojects {
    tasks.withType(Test).configureEach {
        if (System.getProperty('os.arch') == 'aarch64') {
            systemProperty 'robolectric.conscryptMode', 'OFF'
        }
    }
}
```

(Opsional, seperti CI) prewarm runtime Robolectric supaya tidak diunduh saat test:
```sh
v=14-robolectric-10818077-i7
jar=/root/.m2/repository/org/robolectric/android-all-instrumented/$v/android-all-instrumented-$v.jar
mkdir -p "$(dirname "$jar")"
curl -fSL -o "$jar" "https://repo1.maven.org/maven2/org/robolectric/android-all-instrumented/$v/android-all-instrumented-$v.jar"
```

---

## 7. Build & verifikasi

```sh
cd "/public/rawr basic"
source /etc/profile.d/rawr-android.sh   # atau buka login shell
./gradlew --no-daemon :app:assembleDebug        # pertama ~3.5 menit (unduh Maven + libadrenotools)
./gradlew --no-daemon :app:testDebugUnitTest    # 610/610
```
Output: `app/build/outputs/apk/debug/app-debug.apk` (~60 MB, applicationId `com.rawr.basic.debug`,
versionName `debug-<sha>`).

`./gradlew --no-daemon :app:lintDebug` akan gagal dengan 44 error **pre-existing di source**
(UseKtx ×27, ApplySharedPref, WrongConstant, dll.) — bukan masalah environment; CI repo ini juga tidak
menjalankan lint di workflow debug.

---

## 8. Pitfall & catatan

- **Jangan commit workaround mesin**: semua tambalan ada di `/opt/...`, `/root/.gradle/...`,
  `/etc/profile.d/...`, dan `local.properties` (git-ignored).
- **`adb devices` kosong**: kita berada di dalam device Android-nya sendiri; `scripts/ui` butuh HP
  terhubung via USB/network.
- **`binfmt_misc` tidak tersedia** (tanpa CAP_SYS_ADMIN): ekspresi x86_64 harus eksplisit lewat script
  wrapper `qemu-x86_64`. Binary x86_64 yang dijalankan langsung → `Bus error`.
- **Jangan pakai clang untuk host tests** (`clang19` terpasang): gagal di `AePostGainCurve.h`
  (`int32_t` tanpa `<cstdint>`). Pakai GCC + 2 flag di §3.
- **Gradle home di `/root/.gradle`** meskipun `HOME=/public` (user.home dari passwd root).
- Build pertama butuh jaringan: Maven (google/mavenCentral), git fetch `libadrenotools` (FetchContent),
  dan `uv` cache untuk test Python.
- `qemu-x86_64` cukup lambat untuk aapt2; incremental `assembleDebug` ~45 detik setelah cache hangat.

### Peta lokasi penting
| Path | Isi |
|---|---|
| `/opt/android-sdk` | SDK: cmdline-tools, platform-tools, platforms/android-36, build-tools/36.0.0, cmake/3.31.6, ndk/29.0.14206865 |
| `/opt/x86_64-glibc` | sysroot glibc x86_64 untuk qemu (`-L /opt/x86_64-glibc`) |
| `/opt/sdk-x86-wrappers/aapt2` | wrapper aapt2 AGP (x86_64 via qemu) |
| `/root/.gradle/gradle.properties` | `android.aapt2FromMavenOverride=...` |
| `/root/.gradle/init.d/conscrypt-aarch64.gradle` | `robolectric.conscryptMode=OFF` di aarch64 |
| `/etc/profile.d/rawr-android.sh` | JAVA_HOME / ANDROID_HOME / PATH |
| `/usr/local/bin/ninja` | symlink ke `/usr/lib/ninja-build/bin/ninja` |
| `local.properties` (repo) | `sdk.dir=/opt/android-sdk` |
