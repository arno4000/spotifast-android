# Spotifast on Android: the Rust side

The app is upstream Spotifast's own egui interface in a plain
`android.app.NativeActivity`. The library exports winit's `android_main`
(`src/android/mod.rs`), which runs the desktop command's entry point
(`src/entrypoint.rs`, compiled into the library on Android) with the
activity handed to eframe.

## Build

```sh
nix develop ./android --command \
  env CARGO_TARGET_DIR=target/android \
  cargo ndk -t arm64-v8a --platform 31 \
  rustc --lib --crate-type cdylib --release --no-default-features
```

The result is `target/android/aarch64-linux-android/release/libspotifast.so`.
`--crate-type cdylib` keeps `Cargo.toml`'s `[lib]` as upstream has it, and
`--no-default-features` leaves out MilkDrop (a child process with its own
OpenGL window) and the macOS/Windows Soloist audio code. While iterating,
`CARGO_PROFILE_RELEASE_LTO=false` shortens the link.

The host manifest names the library:

```xml
<meta-data android:name="android.app.lib_name" android:value="spotifast" />
```

and needs `android.permission.INTERNET` (Spotify, and the sign-in's loopback
redirect to `http://127.0.0.1:8989/login`).

## What differs from the desktop

Each is a `cfg(target_os = "android")` gate at the narrowest point; most of
Android simply takes the paths upstream already has for a platform that is
not Linux, macOS or Windows (no tray, no MPRIS, no autostart, no
PipeWire, no X11/Hyprland).

| Area | Android |
| --- | --- |
| Entry | `src/android/mod.rs`: `android_main` sets the folders, then calls `entrypoint::run()`; the process exits when it returns, as winit makes one event loop per process. |
| Folders | `HOME`, `XDG_*` and `TMPDIR` point into the app's internal storage (`AndroidApp::internal_data_path()`), so `fastframe-dirs`/`directories` resolve there unchanged. |
| TLS roots | `SSL_CERT_DIR` names the system CA store (`/apex/com.android.conscrypt/cacerts`, or `/system/etc/security/cacerts`), which rustls-native-certs then reads. |
| Log | stdout/stderr are piped to logcat (tag `spotifast`); the log file is in the state folder as on Linux. |
| Credentials | `SealedFiles` (the Windows/Flatpak file store) with an identity sealer, in `<state>/credential-storage`: Android's per-app sandbox is the protection, as for any app's sign-in. |
| Links | `opener::open` uses `webbrowser`, which starts an `ACTION_VIEW` intent; already in the tree through egui-winit. |
| File dialogs | `src/android/rfd.rs`: the playlist-cover and local-files choosers act as cancelled. |
| Soloist | Spotify's Linux arm64 build, downloaded and renewed in the state folder as on Linux (`install.rs`), started through the glibc loader in the native library directory (`src/soloist/android.rs`, see `android/soloist/README.md`). It plays through its own output, the libpulse shim, to the app's AudioTrack: no Spotifast audio bridge, so no EQ or visualisers on it yet. The child is tied to the app with `PR_SET_PDEATHSIG` as on Linux. |
| System bars | Edge to edge (Android 15+): `MainActivity` hands the bars, cutout and keyboard insets to `src/android/host.rs`, which sets egui's `safe_area_insets`; `Shell::draw` lays the app out inside `content_rect()`. |
| Keyboard | NativeActivity's window is no text editor, so `ImeView` (invisible) is: it shows the keyboard while egui has a text field focused and forwards characters and key codes as egui events. |
| Back | `OnBackInvokedCallback` in `MainActivity` asks `host.rs`: Escape when something closable is open or a field is focused, else Spotifast's `Action::Back`, else `moveTaskToBack` (playback goes on). |
| Accessibility | AccessKit is desktop-only: winit supports it on Android only with GameActivity. |

No fastframe, egui, winit or cpal patch is needed.

## Patched dependencies

`android/build.sh` builds librespot (at the revision `Cargo.toml` pins) with the patches in
`android/patches/` for the Android build only, through cargo `--config` patches; `Cargo.toml`,
`Cargo.lock` and desktop builds are untouched.

- `librespot-android-os.patch`: librespot reports Android as Linux. On Android it otherwise
  logs in as Spotify's Android client, which refuses the desktop token the playback approval
  issues (`INVALID_CREDENTIALS`, then `BAD_REQUEST` with only the client ID changed), and the
  Android client rejects the approval's `127.0.0.1` redirect.
