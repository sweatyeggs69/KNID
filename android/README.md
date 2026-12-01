# KNID for Android

The Android app is the same C++ game and launcher as the desktop builds, built into
`libmain.so` by the repository's `CMakeLists.txt` and started by SDL's Java activity. Release
builds attach `KNID-<version>-Android.apk` to the GitHub release (the `android` job in
`.github/workflows/build.yml`).

What is different on Android:

- **ROM and BIOS**: chosen with the system file picker and copied into KNID's private storage
  (the picker hands out document links, not paths). Saves and save states live there too, so
  uninstalling KNID deletes them: export the save first.
- **Controls**: on-screen D-pad, A, B, L, R, Start, Select and Menu, shown until a controller or
  keyboard is used and again on the next touch. Controllers work as on desktop. The back button
  opens and closes the settings menu.
- **Not on Android yet**: RetroAchievements (no HTTP client), the in-app updater (install the new
  APK instead) and shortcuts. Landscape only.

## Building

```
cd android
./gradlew assembleRelease
```

Needs JDK 17+, the Android SDK (`ANDROID_HOME` or `local.properties`) with NDK 27.2.12479018 and
CMake 3.31.6, `git`, and a C++ compiler and `cmake` for this computer (they build `knid_icon`,
which draws the app icon). The APK is `app/build/outputs/apk/release/app-release.apk`.

## Signing

Android only installs an update over an earlier install when both are signed with the same key.
CI signs with the release key from these repository secrets:

| Secret | Value |
| --- | --- |
| `KNID_ANDROID_KEYSTORE_BASE64` | the `.jks` keystore, base64 encoded |
| `KNID_ANDROID_KEYSTORE_PASSWORD` | keystore password |
| `KNID_ANDROID_KEY_ALIAS` | key alias |
| `KNID_ANDROID_KEY_PASSWORD` | key password |

Without them (and in local builds without the matching `KNID_KEYSTORE`, `KNID_KEYSTORE_PASSWORD`,
`KNID_KEY_ALIAS` and `KNID_KEY_PASSWORD` environment variables) the APK is signed with a debug
key. Keep a backup of the keystore: a lost key means players must uninstall to update.
