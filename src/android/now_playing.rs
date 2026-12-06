//! Android's media controls, with the API of `fastframe-now-playing`: the
//! notification, lock screen and quick settings player, and a headset's or
//! car's buttons, all through a `MediaSession` the Kotlin host keeps
//! (`PlaybackService`).
//!
//! The data types are fastframe's own, since they say nothing about a
//! platform; only [`NowPlaying`] differs. State goes to Kotlin through one
//! JNI call on the activity, and commands come back through
//! `PlaybackService.nativeCommand` into a queue that [`NowPlaying::commands`]
//! drains. The cover is the image file Spotifast already cached, which Kotlin
//! decodes itself.

pub use fastframe_now_playing::{App, Command, Playback, Repeat, State, Track};

use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

use jni::errors::ThrowRuntimeExAndDefault;
use jni::objects::JObject;
use jni::refs::Global;
use jni::{EnvUnowned, JValue, jni_sig, jni_str};

type Wake = Arc<dyn Fn() + Send + Sync>;

static COMMANDS: Mutex<Vec<Command>> = Mutex::new(Vec::new());
/// The activity, which `MainActivity` hands over in `nativeInitMedia`: a
/// native thread cannot look its class up, but it can call through this.
static ACTIVITY: OnceLock<Global<JObject<'static>>> = OnceLock::new();
static WAKE: OnceLock<Wake> = OnceLock::new();
/// The track the notification shows, so its seek bar can name it in
/// [`Command::SetPosition`].
static TRACK_ID: Mutex<String> = Mutex::new(String::new());

/// How far the position may differ from where playing would have taken it
/// before it is told to Kotlin again; the session interpolates in between.
const DRIFT: Duration = Duration::from_millis(1500);

/// The media controls, for as long as the app keeps this.
#[derive(Debug, Default)]
pub struct NowPlaying {
    sent: Option<(State, Instant)>,
}

impl NowPlaying {
    /// Starts the controls. `wake` is called, from another thread, whenever
    /// a command arrives.
    pub fn start(_app: App, wake: impl Fn() + Send + Sync + 'static) -> Self {
        let _ = WAKE.set(Arc::new(wake));
        Self::default()
    }

    /// The commands that arrived since the last call, oldest first.
    pub fn commands(&self) -> Vec<Command> {
        let commands = COMMANDS
            .lock()
            .map(|mut queue| std::mem::take(&mut *queue))
            .unwrap_or_default();
        if !commands.is_empty() {
            // The app turns them into actions this frame and applies them
            // in the next; nothing else asks for one when the screen is idle.
            super::host::wake();
        }
        commands
    }

    /// Shows `state`. Cheap to call every frame: nothing goes out unless
    /// something but the position changed, or the position left its course.
    pub fn update(&mut self, state: State) {
        if let Some((sent, at)) = &self.sent {
            let mut expected = sent.position;
            if sent.playback == Playback::Playing {
                expected += at.elapsed();
            }
            let on_course = state.position.abs_diff(expected) < DRIFT;
            let same = sent.playback == state.playback
                && sent.track == state.track
                && sent.controls == state.controls;
            if same && on_course {
                return;
            }
        }
        publish(&state);
        self.sent = Some((state, Instant::now()));
    }

    /// Playback jumped to `position`, by a seek rather than by playing.
    pub fn seeked(&self, _position: Duration) {
        // The next update sees the position leave its course and sends it.
    }

    /// Nothing to do: Android needs no claim on the media keys.
    pub fn claim(&mut self, _track_id: &str, _position: Duration) {}
}

fn publish(state: &State) {
    if let Ok(mut id) = TRACK_ID.lock() {
        id.clear();
        id.push_str(state.track.as_ref().map_or("", |track| track.id.as_str()));
    }
    let ctx = ndk_context::android_context();
    let Some(activity) = ACTIVITY.get() else {
        return;
    };
    if ctx.vm().is_null() {
        return;
    }
    // SAFETY: ndk-context hands out the process's JavaVM.
    let vm = unsafe { jni::JavaVM::from_raw(ctx.vm() as _) };
    let track = state.track.as_ref();
    let result = vm.attach_current_thread(|env| -> jni::errors::Result<()> {
        let title = env.new_string(track.map_or("", |t| t.title.as_str()))?;
        let artist = env.new_string(track.map_or(String::new(), |t| t.artists.join(", ")))?;
        let album = env.new_string(track.map_or("", |t| t.album.as_str()))?;
        let art = env.new_string(
            track
                .and_then(|t| t.art_file.as_ref())
                .map_or(String::new(), |file| file.to_string_lossy().into_owned()),
        )?;
        let duration = track
            .and_then(|t| t.duration)
            .map_or(-1, |d| d.as_millis() as i64);
        let playback = match (track, state.playback) {
            (None, _) | (_, Playback::Stopped) => 0,
            (_, Playback::Paused) => 1,
            (_, Playback::Playing) => 2,
        };
        env.call_method(
            activity,
            jni_str!("updateNowPlaying"),
            jni_sig!("(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;JJIZZ)V"),
            &[
                JValue::Object(&title),
                JValue::Object(&artist),
                JValue::Object(&album),
                JValue::Object(&art),
                JValue::Long(duration),
                JValue::Long(state.position.as_millis() as i64),
                JValue::Int(playback),
                JValue::Bool(state.controls.next),
                JValue::Bool(state.controls.previous),
            ],
        )?;
        Ok(())
    });
    if let Err(error) = result {
        eprintln!("media session update failed: {error}");
    }
}

type Env = *mut core::ffi::c_void;

/// `PlaybackService.nativeCommand`: what the media session was asked to do.
/// `arg` is a position in milliseconds for a seek.
#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_PlaybackService_nativeCommand(
    _: Env,
    _: Env,
    kind: i32,
    arg: i64,
) {
    let command = match kind {
        0 => Command::Play,
        1 => Command::Pause,
        2 => Command::PlayPause,
        3 => Command::Stop,
        4 => Command::Next,
        5 => Command::Previous,
        6 => Command::SetPosition {
            track_id: TRACK_ID.lock().map(|id| id.clone()).unwrap_or_default(),
            position: Duration::from_millis(arg.max(0) as u64),
        },
        _ => return,
    };
    if let Ok(mut queue) = COMMANDS.lock() {
        queue.push(command);
    }
    if let Some(wake) = WAKE.get() {
        wake();
    }
    // The app's waker reaches the window's event loop only once a window
    // exists; repainting the context always does.
    super::host::wake();
}

/// `MainActivity.nativeInitMedia`: keeps the activity for [`publish`].
#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_MainActivity_nativeInitMedia<'caller>(
    mut env: EnvUnowned<'caller>,
    this: JObject<'caller>,
) {
    env.with_env(|env| -> jni::errors::Result<()> {
        let _ = ACTIVITY.set(env.new_global_ref(&this)?);
        Ok(())
    })
    .resolve::<ThrowRuntimeExAndDefault>()
}
