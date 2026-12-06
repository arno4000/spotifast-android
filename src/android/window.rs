//! The activity's window, and the app's background ticks while it has none.
//!
//! eframe paints and runs the app's logic only while there is a surface.
//! Android takes the surface away whenever the activity stops (the screen
//! turns off, another app comes up), but the music plays on: media buttons,
//! the lock screen's controls and the end of a track still need the app.
//! The desktop runs a window-less app through
//! [`fastframe_shell::Resident::headless_frame`] when it lives in the tray;
//! here the same tick runs while the activity has no surface, on the thread
//! and the egui context eframe uses, so the window comes back as it was.
//!
//! For that this loop pumps winit itself instead of letting eframe run it,
//! and ticks the app between pumps, when eframe holds no borrow of it.

use std::cell::RefCell;
use std::rc::{Rc, Weak};
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
use std::time::{Duration, Instant};

use eframe::UserEvent;
use winit::application::ApplicationHandler;
use winit::event_loop::{ActiveEventLoop, EventLoop};
use winit::platform::android::EventLoopBuilderExtAndroid as _;
use winit::platform::pump_events::{EventLoopExtPumpEvents as _, PumpStatus};

/// Set by [`wake`]: something for the app arrived from another thread.
static WOKEN: AtomicBool = AtomicBool::new(false);

thread_local! {
    /// winit allows one event loop per process; a second window reuses it.
    static EVENT_LOOP: RefCell<Option<EventLoop<UserEvent>>> = const { RefCell::new(None) };
}

/// Ends the wait before the next background tick, if one is waiting. The
/// caller also repaints the context, which wakes the looper.
pub(super) fn wake() {
    WOKEN.store(true, Relaxed);
}

/// What the app does while the activity has no surface.
pub trait Background {
    /// One pass of the app's logic on `ctx` with no window to show it.
    /// Returns when the next is due, or `None` when the app is to quit.
    fn background(&mut self, ctx: &egui::Context) -> Option<Duration>;
}

/// Runs the window until the app quits, as `eframe::run_native` would.
pub fn run<A: eframe::App + Background + 'static>(
    options: eframe::NativeOptions,
    make: impl FnOnce(&eframe::CreationContext<'_>) -> Result<A, Box<dyn std::error::Error + Send + Sync>> + 'static,
) -> eframe::Result<()> {
    let mut event_loop = match EVENT_LOOP.with_borrow_mut(Option::take) {
        Some(event_loop) => event_loop,
        None => {
            let mut builder = EventLoop::<UserEvent>::with_user_event();
            if let Some(app) = super::app() {
                builder.with_android_app(app);
            }
            builder.build()?
        }
    };
    let result = pump(&mut event_loop, options, make);
    EVENT_LOOP.with_borrow_mut(|slot| *slot = Some(event_loop));
    result
}

fn pump<A: eframe::App + Background + 'static>(
    event_loop: &mut EventLoop<UserEvent>,
    options: eframe::NativeOptions,
    make: impl FnOnce(&eframe::CreationContext<'_>) -> Result<A, Box<dyn std::error::Error + Send + Sync>> + 'static,
) -> eframe::Result<()> {
    let shared: Rc<RefCell<Option<(Weak<RefCell<A>>, egui::Context)>>> = Rc::default();
    let slot = Rc::clone(&shared);
    let creator: eframe::AppCreator<'static> = Box::new(move |cc| {
        let app = Rc::new(RefCell::new(make(cc)?));
        *slot.borrow_mut() = Some((Rc::downgrade(&app), cc.egui_ctx.clone()));
        Ok(Box::new(Shared(app)) as Box<dyn eframe::App>)
    });
    let mut handler = Handler {
        eframe: eframe::create_native("Spotifast", options, creator, event_loop),
        suspended: false,
    };
    let mut due = Instant::now();
    loop {
        // Without a surface, wake for the next tick; with one, eframe's own
        // control flow decides alone.
        let timeout = handler
            .suspended
            .then(|| due.saturating_duration_since(Instant::now()));
        if let PumpStatus::Exit(code) = event_loop.pump_app_events(timeout, &mut handler) {
            return match code {
                0 => Ok(()),
                code => Err(winit::error::EventLoopError::ExitFailure(code).into()),
            };
        }
        if !handler.suspended {
            continue;
        }
        if !WOKEN.swap(false, Relaxed) && Instant::now() < due {
            // The looper woke for eframe (a repaint it cannot draw).
            continue;
        }
        let Some((app, ctx)) = shared.borrow().clone() else {
            continue;
        };
        let Some(app) = app.upgrade() else {
            continue;
        };
        let wait = tick(&mut *app.borrow_mut(), &ctx);
        match wait {
            Some(wait) => due = Instant::now() + wait,
            // Quit asked for while out of sight: end as closing the window would.
            None => return Ok(()),
        }
    }
}

/// One background pass: the app's logic on eframe's context, with no egui
/// pass, as eframe runs a minimized window's. The window shows as hidden and
/// unfocused, so the app keeps the budget it keeps in the tray.
fn tick(app: &mut impl Background, ctx: &egui::Context) -> Option<Duration> {
    let root = egui::ViewportInfo {
        minimized: Some(true),
        focused: Some(false),
        ..Default::default()
    };
    let input = egui::RawInput {
        viewport_id: egui::ViewportId::ROOT,
        viewports: std::iter::once((egui::ViewportId::ROOT, root)).collect(),
        focused: false,
        ..Default::default()
    };
    let mut wait = None;
    // What it asks of the window (a title, a link) has no window to go to.
    let _ = ctx.run_logic(&input, |ctx| wait = app.background(ctx));
    wait
}

/// eframe's handler, and whether the activity has a surface for it.
struct Handler {
    eframe: eframe::EframeWinitApplication<'static>,
    suspended: bool,
}

impl ApplicationHandler<UserEvent> for Handler {
    fn resumed(&mut self, event_loop: &ActiveEventLoop) {
        self.suspended = false;
        self.eframe.resumed(event_loop);
    }

    fn suspended(&mut self, event_loop: &ActiveEventLoop) {
        self.eframe.suspended(event_loop);
        self.suspended = true;
        // The first background tick runs at once.
        WOKEN.store(true, Relaxed);
    }

    fn window_event(
        &mut self,
        event_loop: &ActiveEventLoop,
        window_id: winit::window::WindowId,
        event: winit::event::WindowEvent,
    ) {
        self.eframe.window_event(event_loop, window_id, event);
    }

    fn new_events(&mut self, event_loop: &ActiveEventLoop, cause: winit::event::StartCause) {
        self.eframe.new_events(event_loop, cause);
    }

    fn user_event(&mut self, event_loop: &ActiveEventLoop, event: UserEvent) {
        self.eframe.user_event(event_loop, event);
    }

    fn device_event(
        &mut self,
        event_loop: &ActiveEventLoop,
        device_id: winit::event::DeviceId,
        event: winit::event::DeviceEvent,
    ) {
        self.eframe.device_event(event_loop, device_id, event);
    }

    fn about_to_wait(&mut self, event_loop: &ActiveEventLoop) {
        self.eframe.about_to_wait(event_loop);
    }

    fn exiting(&mut self, event_loop: &ActiveEventLoop) {
        self.eframe.exiting(event_loop);
    }

    fn memory_warning(&mut self, event_loop: &ActiveEventLoop) {
        self.eframe.memory_warning(event_loop);
    }
}

/// The app eframe runs, shared with the background ticks. eframe borrows it
/// only inside a pump and the ticks only between pumps.
struct Shared<A>(Rc<RefCell<A>>);

impl<A: eframe::App> eframe::App for Shared<A> {
    fn logic(&mut self, ctx: &egui::Context, frame: &mut eframe::Frame) {
        self.0.borrow_mut().logic(ctx, frame);
    }

    fn ui(&mut self, ui: &mut egui::Ui, frame: &mut eframe::Frame) {
        self.0.borrow_mut().ui(ui, frame);
    }

    fn save(&mut self, storage: &mut dyn eframe::Storage) {
        self.0.borrow_mut().save(storage);
    }

    fn on_exit(&mut self, gl: Option<&eframe::glow::Context>) {
        self.0.borrow_mut().on_exit(gl);
    }

    fn auto_save_interval(&self) -> Duration {
        self.0.borrow().auto_save_interval()
    }

    fn clear_color(&self, visuals: &egui::Visuals) -> [f32; 4] {
        self.0.borrow().clear_color(visuals)
    }

    fn persist_egui_memory(&self) -> bool {
        self.0.borrow().persist_egui_memory()
    }

    fn raw_input_hook(&mut self, ctx: &egui::Context, raw_input: &mut egui::RawInput) {
        self.0.borrow_mut().raw_input_hook(ctx, raw_input);
    }
}
