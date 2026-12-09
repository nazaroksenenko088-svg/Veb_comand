# Android recovery app

This is a native Kotlin app with the shared C++ WAV/RF64 and RAW recovery
engine. It uses Android's Storage Access Framework so users select the input
and output files without granting broad storage access.

## Platform range

- Configured minimum API: 31 (Android 12).
- Compile and target API: 36 (Android 16).
- Android 17 is in beta, not a stable SDK platform. Add it to the verified
  support range only after its stable SDK is available and the app passes
    emulator and physical-device tests. See the
  [official Android 17 release notes](https://developer.android.com/about/versions/17/release-notes).

The Android SDK and NDK are not installed in every development environment.
Until an APK build and device tests pass, treat this as an implementation
prototype rather than a verified support claim.

The multi-platform release workflow may attach a debug-signed APK marked
`preview-debug` for testing. It is not a production release: builds use the
runner's debug key, so later APKs are not guaranteed to install as updates.
Do not rely on it for stable Android support until signing and device
verification are configured.

## Build

Install Android SDK Platform 36, Android NDK 27.2.12479018, CMake 3.22.1,
and a supported JDK (17 or 21). From the repository root, build the Debug APK:

```sh
cd android
./gradlew :app:assembleDebug
```

The APK is written to `android/app/build/outputs/apk/debug/`. You can also
open the `android/` directory in Android Studio.

The standalone C++ core can also be compiled on a host without LibArchive:

```sh
c++ -std=c++17 -Wall -Wextra -Werror \
  -DWAV_RECOVERY_NO_LIBARCHIVE -Isrc \
  -c src/import/WavRecovery.cpp -o /tmp/WavRecoveryAndroidCore.o
```

## Current mobile scope

The first mobile slice can inspect and recover one WAV/RF64 file or one
headerless RAW file. RAW mode exposes basic encoding, channel, sample-rate,
bit-depth, byte-order, and offset settings. Files are staged in the app's
private cache because the shared recovery engine works with filesystem paths;
large recoveries therefore require temporary free storage for the input and
output copies.

The initial Android UI does not yet provide audio preview, progress/cancel,
fragment export, batch recovery, or `.mc7` package creation. Desktop Audacity
continues to provide these features. Do not describe the Android app as feature
complete or claim Android 17 support until those gaps and platform tests are
addressed.

The native Android build excludes LibArchive, which the desktop uses for 7z
packages. The recovery core and Android app remain GPL-2.0-or-later; preserve
the SPDX headers and repository license notices.
