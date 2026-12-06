//! The Android build: a plain `NativeActivity` loads `libspotifast.so` and
//! calls [`android_main`], which runs the desktop command's own entry point
//! (`src/entrypoint.rs`) with the activity handed to eframe.
//!
//! Everything else Android lacks (tray, single instance across launches,
//! file dialogs, native keyrings) is left to the code paths Spotifast
//! already takes on a platform without them.

pub mod host;
pub mod now_playing;
pub mod rfd;
pub mod window;

use std::path::Path;
use std::sync::OnceLock;

use winit::platform::android::activity::AndroidApp;

static APP: OnceLock<AndroidApp> = OnceLock::new();

/// The activity this process runs in, for eframe's `NativeOptions`.
pub fn app() -> Option<AndroidApp> {
    APP.get().cloned()
}

/// Called by android-activity on its own thread once the activity exists.
#[unsafe(no_mangle)]
pub fn android_main(app: AndroidApp) {
    stdio_to_logcat();
    if let Some(files) = app.internal_data_path() {
        point_folders_at(&files);
    }
    trust_system_certificates();
    let _ = APP.set(app);
    let code = match crate::entrypoint::run() {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("Spotifast stopped: {error}");
            1
        }
    };
    // winit makes one event loop per process; a relaunch of the activity
    // into this same process could not open a window again. Ending here
    // makes the next launch a fresh process, as on the desktop.
    std::process::exit(code);
}

/// The per-user folders the desktop finds through `HOME` and the XDG
/// variables (`fastframe-dirs`, `directories`), and the temporary folder,
/// all inside the app's private storage: Android sets none of them, and
/// its default temporary folder is not writable by apps.
fn point_folders_at(files: &Path) {
    let set = |name: &str, path: std::path::PathBuf| {
        let _ = std::fs::create_dir_all(&path);
        // SAFETY: called first thing in android_main, before this process
        // starts any thread of its own that could read the environment.
        unsafe { std::env::set_var(name, path) };
    };
    set("HOME", files.to_path_buf());
    set("XDG_CONFIG_HOME", files.join("config"));
    set("XDG_DATA_HOME", files.join("data"));
    set("XDG_STATE_HOME", files.join("state"));
    set("XDG_CACHE_HOME", files.join("cache"));
    set("XDG_RUNTIME_DIR", files.join("run"));
    set("TMPDIR", files.join("cache").join("tmp"));
}

/// rustls-native-certs reads the certificate authorities from OpenSSL's
/// places, which on Android name only Termux's. The system's own store is a
/// folder of PEM files: in the Conscrypt APEX since Android 14, where updates
/// land, and in /system before it.
fn trust_system_certificates() {
    if std::env::var_os("SSL_CERT_DIR").is_some() {
        return;
    }
    let store = [
        "/apex/com.android.conscrypt/cacerts",
        "/system/etc/security/cacerts",
    ]
    .into_iter()
    .find(|dir| Path::new(dir).is_dir());
    if let Some(store) = store {
        // SAFETY: as in point_folders_at.
        unsafe { std::env::set_var("SSL_CERT_DIR", store) };
    }
}

/// An app's stdout and stderr go nowhere on Android. The log (fastframe-log
/// writes every line to stderr as well as to its file) and panic reports go
/// to logcat instead, under the tag "spotifast".
fn stdio_to_logcat() {
    use std::io::{BufRead, BufReader};
    use std::os::fd::FromRawFd;

    #[link(name = "log")]
    unsafe extern "C" {
        fn __android_log_write(
            priority: libc::c_int,
            tag: *const libc::c_char,
            text: *const libc::c_char,
        ) -> libc::c_int;
    }
    const INFO: libc::c_int = 4;

    let mut fds = [0; 2];
    // SAFETY: plain POSIX calls on descriptors this function owns.
    unsafe {
        if libc::pipe(fds.as_mut_ptr()) != 0 {
            return;
        }
        libc::dup2(fds[1], libc::STDOUT_FILENO);
        libc::dup2(fds[1], libc::STDERR_FILENO);
        libc::close(fds[1]);
    }
    // SAFETY: the read end is ours alone from here.
    let reader = BufReader::new(unsafe { std::fs::File::from_raw_fd(fds[0]) });
    let _ = std::thread::Builder::new()
        .name("logcat".into())
        .spawn(move || {
            for line in reader.split(b'\n').map_while(Result::ok) {
                let Ok(text) = std::ffi::CString::new(line) else {
                    continue;
                };
                // SAFETY: both strings are NUL-terminated and outlive the call.
                unsafe { __android_log_write(INFO, c"spotifast".as_ptr(), text.as_ptr()) };
            }
        });
}
