# Soloist runtime for Android

Spotify's official `soloist` is a Linux/arm64 **glibc** program (Spotifast downloads it at
runtime, see `src/soloist/install.rs`). Android's libc is bionic, so it cannot simply be
executed. This directory builds what lets it run unmodified inside an app sandbox:

    ld-linux (glibc loader, patched) --library-path <rt> --preload libsolcompat.so  soloist ...

`build.sh` (run inside `nix develop ./android`) produces everything as `lib*.so` files in
`android/app/src/main/jniLibs/arm64-v8a/` (generated, git-ignored). Android only extracts
`lib*.so` from an APK and only the native library directory is executable, hence the names:

| jniLibs file                     | real soname / role                                                   |
|----------------------------------|----------------------------------------------------------------------|
| `libglibc_ld.so`                 | `ld-linux-aarch64.so.1`, the program interpreter (patched)            |
| `libglibc_c.so`, `_m`, `_pthread`, `_dl`, `_rt`, `_gcc_s`, `_atomic` | `libc.so.6` (patched), libm, libpthread, libdl, librt, libgcc_s, libatomic |
| `libsolpulse.so`                 | `libpulse.so.0` replacement (`shim/pulse_shim.c`)                     |
| `libsolcompat.so`                | preloaded interposer (`shim/compat_shim.c`)                           |
| `libsoloist.so`                  | only with `SOLOIST=/path/to/soloist`: a local binary for tests; normally absent |
| `libsoltrace.so`                 | only with `SOLTRACE=1`: ptrace diagnostic launcher (`tools/soltrace.c`) |

glibc comes from nixpkgs (aarch64 cross package set, currently 2.44), so the build is
reproducible. The Kotlin app (`android/app`) creates a directory of symlinks
`soname -> lib*.so` at startup, because glibc looks libraries up by soname.

## Why each piece exists

**Patched glibc (`tools/patch_glibc.py`).** The app seccomp filter answers `set_robust_list`
(99) and `rseq` (293) with SIGSYS instead of an error. glibc issues both while starting up,
before any handler can exist, and copes with ENOSYS. The script replaces the `svc #0` of
exactly those call sites with `mov x0, #-ENOSYS` in the loader and libc, and fails the build
if a call site is missing, so a glibc update that changes the code shape is noticed at
build time, not as a crash on a phone. Sites in nixpkgs glibc 2.44-57: ld.so `0x143f4`
(set_robust_list), `0x144b0` (rseq); libc `0x934ec`, `0xd0080` (set_robust_list), `0x937fc`
(rseq). Other syscalls the filter rejects later (clone3, faccessat2, close_range, openat2,
epoll_pwait2, mseal, ...) all have glibc fallbacks and are caught by the SIGSYS handler in
`libsolcompat.so`; the loader itself issues none of them.

**`shim/pulse_shim.c`.** soloist `dlopen`s `libpulse.so.0`. The shim implements the subset
it uses (threaded mainloop, context, one playback stream, sink-input volume) and ships the
PCM over an abstract unix socket (`$SOLOIST_AUDIO_SOCK`) to the app, which plays it with
AudioTrack (`AudioSink.kt`). Credit-based flow control keeps at most ~120 ms un-acked so
control messages (cork, flush, volume) are never stuck behind data. Without the socket, or
when the app end disappears mid-stream, the stream becomes a real-time null sink so
soloist's clock keeps running; the next stream reconnects. Wire protocol: header of the file.

**`shim/compat_shim.c`** (preloaded, so it also covers soloist's own libraries):
- SIGSYS handler: seccomp-trapped syscall -> ENOSYS (`accept` -> `accept4`). Nothing else
  may replace it, so `sigaction(SIGSYS)` is locked after the first install.
- DNS: Android has no `/etc/resolv.conf`. `getaddrinfo`/`gethostbyname` ask the app over
  `$SOLOIST_RESOLVER_SOCK` (`name\n` -> addresses, one per line), so Private DNS, VPNs and
  network switches work. Numeric hosts and `localhost` stay with glibc.
- Path map `$SOLOIST_PATH_MAP="/from=/to:..."`: prefix rewrite on whole path components for
  open/fopen/stat/access/opendir/mkdir/unlink. Used to find the CA bundle and `/tmp`.
- `getifaddrs`: glibc binds a netlink socket and dumps RTM_GETLINK, both denied by SELinux
  for apps. This version (like bionic's) uses an unbound socket and RTM_GETADDR only.
- crashpad: its handler is started by re-executing `/proc/self/exe`, which here is the glibc
  loader; the spawn is refused quietly (soloist logs "install crash handler: NO").

## Launching soloist (what the Rust side must do)

`<files>` is `Context.getFilesDir()`, `<native>` is `ApplicationInfo.nativeLibraryDir`. The
Kotlin side (`SoloistHost`, called from `MainActivity.onCreate` before the native thread
starts) has already created `<files>/rt`, `<files>/cacert.pem`, `<files>/tmp` and serves both
sockets.

    <native>/libglibc_ld.so --library-path <files>/rt --preload <files>/rt/libsolcompat.so \
        --argv0 soloist <soloist binary> -n <name> -k <api key> -D <data dir> -C <cache dir> ...

Environment: drop every variable starting with `LD_` (bionic's must not reach glibc);
`HOME=<files>`, `TMPDIR=<files>/tmp`, `SOLOIST_AUDIO_SOCK=spotifast.soloist.audio`,
`SOLOIST_RESOLVER_SOCK=spotifast.soloist.resolver`,
`SOLOIST_PATH_MAP=/etc/ssl/certs/ca-certificates.crt=<files>/cacert.pem:/tmp=<files>/tmp`.

`src/soloist/android.rs` builds this command; `install::command` uses it for every start
of a Soloist binary, including the `--version` check after a download.

**Where the binary lives.** Spotifast downloads soloist into app data
(`<files>/state/spotifast/soloist/builds/<digest>/soloist`) and renews it there, as on the
desktop. Tested on a Galaxy S24+ (Android 17, enforcing, targetSdk 36, domain
`untrusted_app_34`), from inside the app process:

| What | Result |
|------|--------|
| loader from `<native>` maps a soloist in app data (`app_data_file`) | works |
| `execve` of an ELF in app data | `EACCES` |
| loader maps a `memfd_create` copy via `/proc/self/fd/N` | `EACCES` (open refused) |

SELinux forbids executing (`execute_no_trans`) app-data files for targetSdk >= 29, but
not mapping them executable, which is what `dlopen` of an app's own code also needs. The
loader is executed from `<native>` and only maps the program. So no targetSdk change and no
bundled binary are needed; `SOLOIST=` stays a test aid only. No avc line reached logcat on
this user build; the refusals were seen only as `EACCES`.
