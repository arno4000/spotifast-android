//! Touch input: a finger scrolls lists and plays songs where a mouse drags
//! and selects them.
//!
//! egui-winit turns a touch into a primary press the moment the finger
//! lands, so a row that senses drags would take every swipe as the start
//! of a drag and drop and the list under it would never scroll. While the
//! last pointer input came from a touch screen, draggable rows sense
//! clicks only: the enclosing `ScrollArea`, which egui lets a finger drag
//! with momentum, gets the swipe. A row is picked up after a long press
//! instead, which egui also reports as a secondary click, so the press
//! opens the row's menu and moving the held finger then closes the menu
//! and carries the row away.
//!
//! The mode follows the input, not the platform: a mouse on a touch screen
//! laptop keeps the desktop behaviour, and the finger on it gets this one.

use std::time::Duration;

use egui::scroll_area::{DragScroll, ScrollAreaOutput, ScrollSource, State};
use egui::{Context, Event, Id, Pos2, Response, ScrollArea, Sense};

/// How long a finger rests on a row before it opens the menu and can be
/// picked up. egui's own default, 0.8 s, feels sluggish under a finger.
const LONG_PRESS_SECONDS: f64 = 0.4;
/// How far a long-pressed finger moves before it carries the row away.
const PICK_UP_DISTANCE: f32 = 8.0;

fn mode_id() -> Id {
    Id::new("touch-input")
}

fn armed_id() -> Id {
    Id::new("touch-armed-row")
}

/// The row a long press armed for drag and drop, and where it was pressed.
#[derive(Clone, Copy)]
struct Armed {
    row: Id,
    pos: Pos2,
}

/// Notes whether this frame's pointer input came from a finger or a mouse.
/// Call once per frame before drawing anything.
pub(crate) fn update(ctx: &Context) {
    let (touched, pointed) = ctx.input(|input| {
        let touched = input
            .events
            .iter()
            .any(|event| matches!(event, Event::Touch { .. }));
        // egui-winit sends these for a touch too, always alongside a
        // `Touch` event, so they alone mean a mouse or a trackpad.
        let pointed = input.events.iter().any(|event| {
            matches!(
                event,
                Event::PointerMoved(_) | Event::PointerButton { .. } | Event::MouseWheel { .. }
            )
        });
        (touched, pointed)
    });
    let was = active(ctx);
    let now = if touched {
        true
    } else if pointed {
        false
    } else {
        was
    };
    if now != was {
        ctx.data_mut(|data| data.insert_temp(mode_id(), now));
    }
    let hold = if now {
        LONG_PRESS_SECONDS
    } else {
        egui::InputOptions::default().max_click_duration
    };
    if ctx.options(|options| options.input_options.max_click_duration) != hold {
        ctx.options_mut(|options| options.input_options.max_click_duration = hold);
    }
    if !ctx.input(|input| input.pointer.any_down()) {
        ctx.data_mut(|data| data.remove::<Armed>(armed_id()));
    }
    if now && ctx.input(|input| input.any_touches()) {
        // A resting finger sends no events, and egui notices a long press
        // only on a frame drawn after the hold.
        ctx.request_repaint_after(Duration::from_millis(50));
    }
}

/// Whether the latest pointer input came from a touch screen.
pub(crate) fn active(ctx: &Context) -> bool {
    ctx.data(|data| data.get_temp(mode_id()))
        // Before any input, a phone's first swipe should already scroll:
        // egui hit-tests a press against the widgets of the frame before.
        .unwrap_or(cfg!(target_os = "android"))
}

/// The sense of a row the mouse can drag and drop: clicks only under a
/// finger, so a swipe over it scrolls the list.
pub(crate) fn draggable(ctx: &Context) -> Sense {
    if active(ctx) {
        Sense::click()
    } else {
        Sense::click_and_drag()
    }
}

/// Whether drag and drop starts from this row on this frame: after egui's
/// drag threshold with a mouse, or once a long-pressed finger moves.
pub(crate) fn drag_started(response: &Response) -> bool {
    let ctx = &response.ctx;
    if !active(ctx) {
        return response.drag_started_by(egui::PointerButton::Primary);
    }
    if response.long_touched() {
        if let Some(pos) = response.interact_pointer_pos() {
            let armed = Armed {
                row: response.id,
                pos,
            };
            ctx.data_mut(|data| data.insert_temp(armed_id(), armed));
        }
        return false;
    }
    let Some(armed) = ctx.data(|data| data.get_temp::<Armed>(armed_id())) else {
        return false;
    };
    if armed.row != response.id {
        return false;
    }
    let moved = ctx.input(|input| {
        input.pointer.primary_down()
            && input
                .pointer
                .latest_pos()
                .is_some_and(|pos| pos.distance(armed.pos) > PICK_UP_DISTANCE)
    });
    if moved {
        ctx.data_mut(|data| data.remove::<Armed>(armed_id()));
        // The long press opened the row's menu; the finger now carries
        // the row instead.
        egui::Popup::close_all(ctx);
    }
    moved
}

/// Whether a tap released on this row, which under a finger stands for a
/// mouse's double click: a phone has no pointer to select with first.
pub(crate) fn tapped(response: &Response) -> bool {
    active(&response.ctx) && response.clicked() && response.interact_pointer_pos().is_some()
}

/// Where a held drag and drop is over, and drops on the frame it is
/// released. egui-winit forgets the pointer on the frame a finger lifts,
/// so under a finger this is the touch's last position; a mouse keeps its
/// latest one.
pub(crate) fn drop_pos(ctx: &Context) -> Option<Pos2> {
    if active(ctx) {
        ctx.pointer_interact_pos()
    } else {
        ctx.pointer_latest_pos()
    }
}

/// A sideways scroll area inside the page, such as a shelf of cards. egui
/// gives a drag to one scroll area only, so a finger dragging a shelf would
/// hold the page still. Under a finger the shelf leaves the drag to the
/// page, and [`carry_sideways`] gives it the drag's horizontal part.
pub(crate) fn sideways(ctx: &Context, area: ScrollArea) -> ScrollArea {
    if active(ctx) {
        area.scroll_source(ScrollSource {
            drag: DragScroll::Never,
            ..scroll_source(ctx)
        })
    } else {
        area
    }
}

/// How a scroll area scrolls. Under a finger its scroll bar only shows
/// where the list is: grabbing it would take a swipe that starts at the
/// edge, or one that starts near a shelf's bar, and move the list the
/// wrong way and far too fast.
pub(crate) fn scroll_source(ctx: &Context) -> ScrollSource {
    ScrollSource {
        scroll_bar: !active(ctx),
        ..ScrollSource::default()
    }
}

/// The fling a sideways area keeps after the finger lifts, in points per
/// second.
#[derive(Clone, Copy)]
struct Fling(f32);

/// Moves a [`sideways`] area with a finger that pressed inside it, and
/// lets it coast after a flick the way egui coasts the page.
pub(crate) fn carry_sideways<R>(ctx: &Context, output: &ScrollAreaOutput<R>) {
    if !active(ctx) {
        return;
    }
    let id = output.id.with("touch-fling");
    let (origin, down, pressed, delta, velocity, dt) = ctx.input(|input| {
        (
            input.pointer.press_origin(),
            input.pointer.primary_down(),
            input.pointer.any_pressed(),
            input.pointer.delta(),
            input.pointer.velocity(),
            input.stable_dt.min(0.1),
        )
    });
    let inside = origin.is_some_and(|origin| output.inner_rect.contains(origin));
    let max = (output.content_size.x - output.inner_rect.width()).max(0.0);
    let mut fling = ctx
        .data(|data| data.get_temp::<Fling>(id))
        .map_or(0.0, |f| f.0);
    if pressed && inside {
        // A finger landing on a coasting shelf stops it.
        fling = 0.0;
    }
    let step = if down && inside {
        fling = velocity.x;
        delta.x
    } else if fling != 0.0 {
        // egui's own page friction, so shelves and pages coast alike.
        const FRICTION: f32 = 1000.0;
        const STOP: f32 = 20.0;
        let step = fling * dt;
        let slowed = fling.abs() - FRICTION * dt;
        fling = if slowed < STOP {
            0.0
        } else {
            slowed * fling.signum()
        };
        step
    } else {
        0.0
    };
    let mut state: State = output.state;
    let before = state.offset.x;
    state.offset.x = (state.offset.x - step).clamp(0.0, max);
    if state.offset.x == before && !(down && inside) {
        fling = 0.0;
    }
    if state.offset.x != before {
        state.store(ctx, output.id);
        ctx.request_repaint();
    }
    if fling != 0.0 {
        ctx.request_repaint();
        ctx.data_mut(|data| data.insert_temp(id, Fling(fling)));
    } else {
        ctx.data_mut(|data| data.remove::<Fling>(id));
    }
}
