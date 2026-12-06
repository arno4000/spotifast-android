//! What the Kotlin host (`MainActivity`) tells the UI, and the one answer it
//! asks for: the system bars' insets as egui's safe area, and the Back
//! gesture as Spotifast's own Escape or Back.

use std::sync::{Mutex, OnceLock};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering::Relaxed};

use crate::app::App;
use crate::model::Action;

/// Left, top, right, bottom in physical pixels: bars, cutout and keyboard.
static INSETS: [AtomicI32; 4] = [const { AtomicI32::new(0) }; 4];
static BACK_REQUESTED: AtomicBool = AtomicBool::new(false);
/// Whether Back has anything to close or go back to; false sends the task to
/// the background instead.
static BACK_HANDLED: AtomicBool = AtomicBool::new(false);
static WANTS_IME: AtomicBool = AtomicBool::new(false);
/// What the soft keyboard typed since the last frame: a character, or an
/// Android key code.
static TYPED: Mutex<Vec<(bool, i32)>> = Mutex::new(Vec::new());
static CONTEXT: OnceLock<egui::Context> = OnceLock::new();

pub(super) fn wake() {
    super::window::wake();
    if let Some(ctx) = CONTEXT.get() {
        ctx.request_repaint();
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_MainActivity_nativeInsets(
    _env: *mut core::ffi::c_void,
    _this: *mut core::ffi::c_void,
    left: i32,
    top: i32,
    right: i32,
    bottom: i32,
) {
    for (slot, value) in INSETS.iter().zip([left, top, right, bottom]) {
        slot.store(value, Relaxed);
    }
    wake();
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_MainActivity_nativeBack(
    _env: *mut core::ffi::c_void,
    _this: *mut core::ffi::c_void,
) -> bool {
    let handled = BACK_HANDLED.load(Relaxed);
    if handled {
        BACK_REQUESTED.store(true, Relaxed);
        wake();
    }
    handled
}

type Env = *mut core::ffi::c_void;

#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_ImeView_nativeWantsIme(_: Env, _: Env) -> bool {
    WANTS_IME.load(Relaxed)
}

fn typed(is_char: bool, code: i32) {
    if let Ok(mut queue) = TYPED.lock() {
        queue.push((is_char, code));
    }
    wake();
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_ImeView_nativeChar(_: Env, _: Env, code: i32) {
    typed(true, code);
}

#[unsafe(no_mangle)]
pub extern "system" fn Java_rocks_spotifast_android_ImeView_nativeKey(_: Env, _: Env, code: i32) {
    typed(false, code);
}

/// egui's key for an Android key code the soft keyboard sends.
fn key(code: i32) -> Option<egui::Key> {
    Some(match code {
        66 => egui::Key::Enter,
        67 => egui::Key::Backspace,
        112 => egui::Key::Delete,
        61 => egui::Key::Tab,
        111 => egui::Key::Escape,
        19 => egui::Key::ArrowUp,
        20 => egui::Key::ArrowDown,
        21 => egui::Key::ArrowLeft,
        22 => egui::Key::ArrowRight,
        122 => egui::Key::Home,
        123 => egui::Key::End,
        _ => return None,
    })
}

fn key_events(key: egui::Key) -> [egui::Event; 2] {
    [true, false].map(|pressed| egui::Event::Key {
        key,
        physical_key: Some(key),
        pressed,
        repeat: false,
        modifiers: egui::Modifiers::NONE,
    })
}

/// Called with each frame's raw input (eframe's `raw_input_hook`).
pub fn frame(app: &mut App, ctx: &egui::Context, raw_input: &mut egui::RawInput) {
    CONTEXT.get_or_init(|| ctx.clone());
    let scale = ctx.pixels_per_point();
    let [left, top, right, bottom] = std::array::from_fn(|i| INSETS[i].load(Relaxed) as f32 / scale);
    raw_input.safe_area_insets = Some(egui::SafeAreaInsets(egui::epaint::MarginF32 {
        left,
        right,
        top,
        bottom,
    }));

    let closable = app.dialog.is_some()
        || app.show_devices
        || app.lyrics_fullscreen.is_some()
        || egui::Popup::is_any_open(ctx)
        || ctx.egui_wants_keyboard_input();
    WANTS_IME.store(ctx.egui_wants_keyboard_input(), Relaxed);
    let queue = TYPED.lock().map(|mut queue| std::mem::take(&mut *queue)).unwrap_or_default();
    for (is_char, code) in queue {
        match (is_char, char::from_u32(code as u32)) {
            (true, Some(c)) => match raw_input.events.last_mut() {
                Some(egui::Event::Text(text)) => text.push(c),
                _ => raw_input.events.push(egui::Event::Text(c.to_string())),
            },
            (false, _) => raw_input.events.extend(key(code).into_iter().flat_map(key_events)),
            _ => {}
        }
    }
    BACK_HANDLED.store(closable || app.can_go_back(), Relaxed);
    if BACK_REQUESTED.swap(false, Relaxed) {
        if closable {
            raw_input.events.extend(key_events(egui::Key::Escape));
        } else {
            app.actions.push(Action::Back);
        }
    }
}
