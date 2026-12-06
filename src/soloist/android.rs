//! Soloist on Android. Spotify's Linux arm64 build is a glibc program, and
//! Android's libc is bionic, so it runs through the glibc loader the app
//! ships in its native library directory, with the libraries and shims
//! described in `android/soloist/README.md`. The Kotlin host
//! (`SoloistHost`) has prepared the files below and serves the audio and
//! resolver sockets before this library starts.
//!
//! The downloaded build stays where `install` puts it, in the app's
//! private files: Android forbids executing a file there (`execve`), but
//! not mapping one executable, which is all the loader, started from the
//! native library directory, does with it.
use std::path::{Path, PathBuf};
use tokio::process::Command;

/// Where the Kotlin side plays the PCM the libpulse shim sends.
const AUDIO_SOCKET: &str = "spotifast.soloist.audio";
/// Where the Kotlin side resolves names for the compat shim: Android has no
/// `/etc/resolv.conf`, and its own resolver follows Private DNS and VPNs.
const RESOLVER_SOCKET: &str = "spotifast.soloist.resolver";

/// The command that runs `program`, a glibc executable, under the glibc
/// loader. When the native library directory can't be found, it runs
/// `program` itself, which fails with an error that says so.
pub fn command(program: &Path) -> Command {
    let (Some(native), Some(files)) = (native_dir(), files_dir()) else {
        log::warn!("The Soloist runtime's folders were not found");
        return Command::new(program);
    };
    let runtime = files.join("rt");
    let temporary = files.join("tmp");
    let mut command = Command::new(native.join("libglibc_ld.so"));
    command
        .arg("--library-path")
        .arg(&runtime)
        .arg("--preload")
        .arg(runtime.join("libsolcompat.so"))
        .args(["--argv0", "soloist"])
        .arg(program);
    // bionic's loader variables mean something else to glibc's.
    for (name, _) in std::env::vars_os() {
        if name.to_string_lossy().starts_with("LD_") {
            command.env_remove(name);
        }
    }
    let mut paths = std::ffi::OsString::from("/etc/ssl/certs/ca-certificates.crt=");
    paths.push(files.join("cacert.pem"));
    paths.push(":/tmp=");
    paths.push(&temporary);
    command
        .env("HOME", &files)
        .env("TMPDIR", &temporary)
        .env("SOLOIST_AUDIO_SOCK", AUDIO_SOCKET)
        .env("SOLOIST_RESOLVER_SOCK", RESOLVER_SOCKET)
        .env("SOLOIST_PATH_MAP", paths);
    command
}

/// The app's private files, where `SoloistHost` made `rt/`, `tmp/` and
/// `cacert.pem`.
fn files_dir() -> Option<PathBuf> {
    crate::android::app()?.internal_data_path()
}

/// The native library directory, the only one apps may execute from: the
/// folder this library was loaded from.
fn native_dir() -> Option<PathBuf> {
    // SAFETY: dladdr fills `info` for an address inside a loaded object,
    // and the file name it points to lives as long as the library.
    let name = unsafe {
        let mut info: libc::Dl_info = std::mem::zeroed();
        let address = native_dir as *const libc::c_void;
        if libc::dladdr(address, &mut info) == 0 || info.dli_fname.is_null() {
            return None;
        }
        std::ffi::CStr::from_ptr(info.dli_fname)
    };
    use std::os::unix::ffi::OsStrExt;
    Path::new(std::ffi::OsStr::from_bytes(name.to_bytes()))
        .parent()
        .map(Path::to_path_buf)
}
