use std::cell::RefCell;
use std::f64::consts::PI;
use std::rc::Rc;

use gtk4::cairo;
use gtk4::gdk;
use gtk4::prelude::*;
use gtk4::{DrawingArea, EventControllerKey, EventControllerMotion, GestureClick, GestureDrag};

use crate::i18n::{tr, tr_fmt};
use crate::model::{CURVE_MAX_POINTS, CURVE_MIN_POINTS, Curve, CurvePoint, FAN_RPM_MAX};

const TEMP_MIN: f64 = 20.0;
const TEMP_MAX: f64 = 100.0;
const PAD_LEFT: f64 = 52.0;
const PAD_RIGHT: f64 = 18.0;
const PAD_TOP: f64 = 22.0;
const PAD_BOTTOM: f64 = 30.0;
const DRAG_DELETE_MARGIN: f64 = 24.0;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CurvePointType {
    Smooth,
    Corner,
}

#[derive(Debug, Clone)]
struct EditorState {
    curve: Curve,
    point_types: Vec<CurvePointType>,
    selected: Option<usize>,
    hovered: Option<usize>,
    pointer_pos: Option<(f64, f64)>,
    dragging: Option<usize>,
    drag_start_px: Option<(f64, f64)>,
    drag_start_pt: Option<CurvePoint>,
    drag_delete_armed: bool,
    shift_held: bool,
    live_temp_c: Option<f64>,
    live_rpm: Option<u32>,
    accent: (f64, f64, f64),
    editable: bool,
}

type ChangedCallback = Rc<RefCell<Option<Box<dyn Fn(&Curve)>>>>;
type SelectionCallback = Rc<RefCell<Option<Box<dyn Fn()>>>>;

#[derive(Clone)]
pub struct CurveEditor {
    area: DrawingArea,
    state: Rc<RefCell<EditorState>>,
    on_changed: ChangedCallback,
    on_selection: SelectionCallback,
}

impl CurveEditor {
    pub fn new(initial: Curve, accent: (f64, f64, f64)) -> Self {
        let initial_len = initial.points.len();
        let state = Rc::new(RefCell::new(EditorState {
            curve: initial,
            point_types: vec![CurvePointType::Smooth; initial_len],
            selected: if initial_len > 0 { Some(0) } else { None },
            hovered: None,
            pointer_pos: None,
            dragging: None,
            drag_start_px: None,
            drag_start_pt: None,
            drag_delete_armed: false,
            shift_held: false,
            live_temp_c: None,
            live_rpm: None,
            accent,
            editable: true,
        }));
        let on_changed: ChangedCallback = Rc::new(RefCell::new(None));
        let on_selection: SelectionCallback = Rc::new(RefCell::new(None));

        let area = DrawingArea::builder()
            .hexpand(true)
            .vexpand(false)
            .content_height(260)
            .focusable(true)
            .build();
        area.set_size_request(280, 230);

        // Drawing callback
        {
            let st_rc = state.clone();
            area.set_draw_func(move |w, cr, width, height| {
                let fg = w.color();
                let st = st_rc.borrow();
                draw_curve(cr, width as f64, height as f64, fg, &st);
            });
        }

        // Motion controller: hover detection, crosshair readout, and GIMP-style cursor feedback
        {
            let motion = EventControllerMotion::new();
            let st_rc = state.clone();
            let area_weak = area.downgrade();
            motion.connect_motion(move |ctrl, x, y| {
                let Some(w) = area_weak.upgrade() else {
                    return;
                };
                let (width, height) = (w.width() as f64, w.height() as f64);
                let shift = ctrl
                    .current_event_state()
                    .contains(gdk::ModifierType::SHIFT_MASK);
                let cursor_name = {
                    let mut st = st_rc.borrow_mut();
                    st.pointer_pos = Some((x, y));
                    st.shift_held = shift;
                    let hit = hit_test_point(&st.curve, width, height, x, y, 13.0);
                    st.hovered = hit;
                    if !st.editable {
                        "default"
                    } else if st.dragging.is_some() {
                        if st.drag_delete_armed {
                            "not-allowed"
                        } else {
                            "grabbing"
                        }
                    } else if hit.is_some() {
                        "grab"
                    } else if in_plot_rect(width, height, x, y) {
                        if st.curve.points.len() < CURVE_MAX_POINTS {
                            "crosshair"
                        } else {
                            "default"
                        }
                    } else {
                        "default"
                    }
                };
                w.set_cursor_from_name(Some(cursor_name));
                w.queue_draw();
            });

            let st_leave = state.clone();
            let area_leave = area.downgrade();
            motion.connect_leave(move |_| {
                let Some(w) = area_leave.upgrade() else {
                    return;
                };
                {
                    let mut st = st_leave.borrow_mut();
                    st.hovered = None;
                    st.pointer_pos = None;
                }
                w.set_cursor_from_name(Some("default"));
                w.queue_draw();
            });
            area.add_controller(motion);
        }

        // Drag gesture: select & drag points, click-on-curve to add+drag, drag off canvas to delete
        {
            let drag = GestureDrag::new();
            drag.set_button(1);
            let st_begin = state.clone();
            let cb_begin = on_changed.clone();
            let sel_begin = on_selection.clone();
            let area_begin = area.downgrade();
            drag.connect_drag_begin(move |gesture, start_x, start_y| {
                let Some(w) = area_begin.upgrade() else {
                    return;
                };
                w.grab_focus();
                let (width, height) = (w.width() as f64, w.height() as f64);
                let ctrl_held = gesture
                    .current_event_state()
                    .contains(gdk::ModifierType::CONTROL_MASK);
                let shift_held = gesture
                    .current_event_state()
                    .contains(gdk::ModifierType::SHIFT_MASK);

                let (added_curve, sel_changed) = {
                    let mut st = st_begin.borrow_mut();
                    st.shift_held = shift_held;
                    if !st.editable {
                        return;
                    }
                    if let Some(idx) =
                        hit_test_point(&st.curve, width, height, start_x, start_y, 14.0)
                    {
                        st.selected = Some(idx);
                        st.dragging = Some(idx);
                        st.drag_start_px = Some((start_x, start_y));
                        st.drag_start_pt = Some(st.curve.points[idx]);
                        st.drag_delete_armed = false;
                        (None, true)
                    } else if in_plot_rect(width, height, start_x, start_y)
                        && st.curve.points.len() < CURVE_MAX_POINTS
                        && near_curve_line(&st, width, height, start_x, start_y, 16.0)
                    {
                        let kind = if ctrl_held {
                            CurvePointType::Corner
                        } else {
                            CurvePointType::Smooth
                        };
                        let temp_c = px_to_temp(width, start_x);
                        let rpm = px_to_rpm(height, start_y);
                        if let Some(idx) = insert_point_monotone(&mut st, temp_c, rpm, kind) {
                            st.selected = Some(idx);
                            st.dragging = Some(idx);
                            st.drag_start_px = Some((start_x, start_y));
                            st.drag_start_pt = Some(st.curve.points[idx]);
                            st.drag_delete_armed = false;
                            (Some(st.curve.clone()), true)
                        } else {
                            (None, false)
                        }
                    } else {
                        (None, false)
                    }
                };
                if st_begin.borrow().dragging.is_some() {
                    w.set_cursor_from_name(Some("grabbing"));
                }
                if let Some(curve) = added_curve
                    && let Some(cb) = cb_begin.borrow().as_ref()
                {
                    cb(&curve);
                }
                if sel_changed && let Some(cb) = sel_begin.borrow().as_ref() {
                    cb();
                }
                w.queue_draw();
            });

            let st_upd = state.clone();
            let cb_upd = on_changed.clone();
            let sel_upd = on_selection.clone();
            let area_upd = area.downgrade();
            drag.connect_drag_update(move |gesture, dx, dy| {
                let Some(w) = area_upd.upgrade() else {
                    return;
                };
                let (width, height) = (w.width() as f64, w.height() as f64);
                let shift_held = gesture
                    .current_event_state()
                    .contains(gdk::ModifierType::SHIFT_MASK);
                let (changed_curve, cursor_name) = {
                    let mut st = st_upd.borrow_mut();
                    st.shift_held = shift_held;
                    let (Some(idx), Some((sx, sy))) = (st.dragging, st.drag_start_px) else {
                        return;
                    };
                    let mut x = sx + dx;
                    let mut y = sy + dy;
                    if shift_held {
                        if dx.abs() >= dy.abs() {
                            y = sy;
                        } else {
                            x = sx;
                        }
                    }
                    st.pointer_pos = Some((x, y));

                    let can_delete = st.curve.points.len() > CURVE_MIN_POINTS;
                    let out_of_bounds = outside_delete_zone(width, height, x, y);
                    st.drag_delete_armed = can_delete && out_of_bounds;

                    if st.drag_delete_armed {
                        (None, "not-allowed")
                    } else {
                        let temp_c = px_to_temp(width, x);
                        let rpm = px_to_rpm(height, y);
                        let updated = clamp_drag_point(&mut st.curve.points, idx, temp_c, rpm);
                        (updated.then(|| st.curve.clone()), "grabbing")
                    }
                };
                w.set_cursor_from_name(Some(cursor_name));
                if let Some(curve) = changed_curve {
                    if let Some(cb) = cb_upd.borrow().as_ref() {
                        cb(&curve);
                    }
                    if let Some(cb) = sel_upd.borrow().as_ref() {
                        cb();
                    }
                }
                w.queue_draw();
            });

            let st_end = state.clone();
            let cb_end = on_changed.clone();
            let sel_end = on_selection.clone();
            let area_end = area.downgrade();
            drag.connect_drag_end(move |_, _, _| {
                let Some(w) = area_end.upgrade() else {
                    return;
                };
                let (deleted_curve, sel_changed) = {
                    let mut st = st_end.borrow_mut();
                    let mut out_curve = None;
                    let mut sc = false;
                    if let Some(idx) = st.dragging
                        && st.drag_delete_armed
                        && st.curve.points.len() > CURVE_MIN_POINTS
                    {
                        st.curve.points.remove(idx);
                        if idx < st.point_types.len() {
                            st.point_types.remove(idx);
                        }
                        let new_sel = if st.curve.points.is_empty() {
                            None
                        } else {
                            Some(idx.min(st.curve.points.len() - 1))
                        };
                        st.selected = new_sel;
                        out_curve = Some(st.curve.clone());
                        sc = true;
                    }
                    st.dragging = None;
                    st.drag_start_px = None;
                    st.drag_start_pt = None;
                    st.drag_delete_armed = false;
                    (out_curve, sc)
                };
                w.set_cursor_from_name(Some("default"));
                if let Some(curve) = deleted_curve
                    && let Some(cb) = cb_end.borrow().as_ref()
                {
                    cb(&curve);
                }
                if sel_changed && let Some(cb) = sel_end.borrow().as_ref() {
                    cb();
                }
                w.queue_draw();
            });
            area.add_controller(drag);
        }

        // Click gesture: double-click anywhere inside plot adds point; right-click deletes point
        {
            let click = GestureClick::new();
            click.set_button(0);
            let st_click = state.clone();
            let cb_click = on_changed.clone();
            let sel_click = on_selection.clone();
            let area_click = area.downgrade();
            click.connect_pressed(move |gesture, n_press, x, y| {
                let Some(w) = area_click.upgrade() else {
                    return;
                };
                w.grab_focus();
                let (width, height) = (w.width() as f64, w.height() as f64);
                let button = gesture.current_button();
                let ctrl_held = gesture
                    .current_event_state()
                    .contains(gdk::ModifierType::CONTROL_MASK);

                let (changed_curve, sel_changed) = {
                    let mut st = st_click.borrow_mut();
                    if !st.editable {
                        return;
                    }
                    if button == 3 {
                        if let Some(idx) = hit_test_point(&st.curve, width, height, x, y, 14.0) {
                            if st.curve.points.len() > CURVE_MIN_POINTS {
                                st.curve.points.remove(idx);
                                if idx < st.point_types.len() {
                                    st.point_types.remove(idx);
                                }
                                st.selected = Some(idx.min(st.curve.points.len() - 1));
                                (Some(st.curve.clone()), true)
                            } else {
                                (None, false)
                            }
                        } else {
                            (None, false)
                        }
                    } else if button == 1 && n_press == 2 && in_plot_rect(width, height, x, y) {
                        if st.curve.points.len() < CURVE_MAX_POINTS
                            && hit_test_point(&st.curve, width, height, x, y, 14.0).is_none()
                        {
                            let kind = if ctrl_held {
                                CurvePointType::Corner
                            } else {
                                CurvePointType::Smooth
                            };
                            let temp_c = px_to_temp(width, x);
                            let rpm = px_to_rpm(height, y);
                            if let Some(idx) = insert_point_monotone(&mut st, temp_c, rpm, kind) {
                                st.selected = Some(idx);
                                (Some(st.curve.clone()), true)
                            } else {
                                (None, false)
                            }
                        } else {
                            (None, false)
                        }
                    } else {
                        (None, false)
                    }
                };
                if let Some(curve) = changed_curve
                    && let Some(cb) = cb_click.borrow().as_ref()
                {
                    cb(&curve);
                }
                if sel_changed && let Some(cb) = sel_click.borrow().as_ref() {
                    cb();
                }
                w.queue_draw();
            });
            area.add_controller(click);
        }

        // Keyboard controller: GIMP-style precise nudging, point-type toggle, Tab cycling, Delete
        {
            let key_ctrl = EventControllerKey::new();
            let st_key = state.clone();
            let cb_key = on_changed.clone();
            let sel_key = on_selection.clone();
            let area_key = area.downgrade();
            key_ctrl.connect_key_pressed(move |_, key, _, mods| {
                let Some(w) = area_key.upgrade() else {
                    return gtk4::glib::Propagation::Proceed;
                };
                let step_t = if mods.contains(gdk::ModifierType::SHIFT_MASK) {
                    5.0
                } else {
                    1.0
                };
                let step_r = if mods.contains(gdk::ModifierType::SHIFT_MASK) {
                    500i32
                } else {
                    100i32
                };

                let (handled, changed_curve, sel_changed) = {
                    let mut st = st_key.borrow_mut();
                    if !st.editable {
                        return gtk4::glib::Propagation::Proceed;
                    }
                    let n = st.curve.points.len();
                    if n == 0 {
                        return gtk4::glib::Propagation::Proceed;
                    }
                    let idx = st.selected.unwrap_or(0).min(n - 1);
                    st.selected = Some(idx);

                    match key {
                        gdk::Key::Left => {
                            let pt = st.curve.points[idx];
                            let ok = clamp_drag_point(
                                &mut st.curve.points,
                                idx,
                                pt.temp_c() - step_t,
                                pt.rpm,
                            );
                            (true, ok.then(|| st.curve.clone()), ok)
                        }
                        gdk::Key::Right => {
                            let pt = st.curve.points[idx];
                            let ok = clamp_drag_point(
                                &mut st.curve.points,
                                idx,
                                pt.temp_c() + step_t,
                                pt.rpm,
                            );
                            (true, ok.then(|| st.curve.clone()), ok)
                        }
                        gdk::Key::Up => {
                            let pt = st.curve.points[idx];
                            let new_rpm =
                                (pt.rpm as i32 + step_r).clamp(0, FAN_RPM_MAX as i32) as u32;
                            let ok =
                                clamp_drag_point(&mut st.curve.points, idx, pt.temp_c(), new_rpm);
                            (true, ok.then(|| st.curve.clone()), ok)
                        }
                        gdk::Key::Down => {
                            let pt = st.curve.points[idx];
                            let new_rpm =
                                (pt.rpm as i32 - step_r).clamp(0, FAN_RPM_MAX as i32) as u32;
                            let ok =
                                clamp_drag_point(&mut st.curve.points, idx, pt.temp_c(), new_rpm);
                            (true, ok.then(|| st.curve.clone()), ok)
                        }
                        gdk::Key::Delete | gdk::Key::BackSpace => {
                            if n > CURVE_MIN_POINTS {
                                st.curve.points.remove(idx);
                                if idx < st.point_types.len() {
                                    st.point_types.remove(idx);
                                }
                                st.selected = Some(idx.min(st.curve.points.len() - 1));
                                (true, Some(st.curve.clone()), true)
                            } else {
                                (true, None, false)
                            }
                        }
                        gdk::Key::Tab => {
                            st.selected = Some((idx + 1) % n);
                            (true, None, true)
                        }
                        gdk::Key::ISO_Left_Tab => {
                            st.selected = Some((idx + n - 1) % n);
                            (true, None, true)
                        }
                        gdk::Key::t | gdk::Key::T | gdk::Key::space => {
                            sync_point_types(&mut st);
                            st.point_types[idx] = match st.point_types[idx] {
                                CurvePointType::Smooth => CurvePointType::Corner,
                                CurvePointType::Corner => CurvePointType::Smooth,
                            };
                            (true, None, true)
                        }
                        _ => (false, None, false),
                    }
                };

                if let Some(curve) = changed_curve
                    && let Some(cb) = cb_key.borrow().as_ref()
                {
                    cb(&curve);
                }
                if sel_changed && let Some(cb) = sel_key.borrow().as_ref() {
                    cb();
                }
                if handled {
                    w.queue_draw();
                    gtk4::glib::Propagation::Stop
                } else {
                    gtk4::glib::Propagation::Proceed
                }
            });
            area.add_controller(key_ctrl);
        }

        Self {
            area,
            state,
            on_changed,
            on_selection,
        }
    }

    pub fn widget(&self) -> &DrawingArea {
        &self.area
    }

    pub fn curve(&self) -> Curve {
        self.state.borrow().curve.clone()
    }

    pub fn set_curve(&self, curve: Curve) {
        {
            let mut st = self.state.borrow_mut();
            let same_len = st.curve.points.len() == curve.points.len();
            st.curve = curve;
            if !same_len {
                st.point_types = vec![CurvePointType::Smooth; st.curve.points.len()];
            }
            if let Some(sel) = st.selected {
                if sel >= st.curve.points.len() {
                    st.selected = st.curve.points.len().checked_sub(1);
                }
            } else if !st.curve.points.is_empty() {
                st.selected = Some(0);
            }
        }
        if let Some(cb) = self.on_selection.borrow().as_ref() {
            cb();
        }
        self.area.queue_draw();
    }

    pub fn set_hysteresis_mc(&self, hyst_mc: u32) {
        self.state.borrow_mut().curve.hysteresis_mc = hyst_mc;
        self.area.queue_draw();
    }

    pub fn set_source_channel(&self, channel: u32) {
        self.state.borrow_mut().curve.source = channel;
        self.area.queue_draw();
    }

    pub fn set_delays(&self, rise_ms: u32, fall_ms: u32) {
        let mut st = self.state.borrow_mut();
        st.curve.rise_ms = rise_ms;
        st.curve.fall_ms = fall_ms;
    }

    pub fn set_live(&self, temp_c: Option<f64>, rpm: Option<u32>) {
        let mut st = self.state.borrow_mut();
        st.live_temp_c = temp_c;
        st.live_rpm = rpm;
        drop(st);
        self.area.queue_draw();
    }

    pub fn set_editable(&self, editable: bool) {
        self.state.borrow_mut().editable = editable;
        self.area.queue_draw();
    }

    pub fn connect_changed<F: Fn(&Curve) + 'static>(&self, f: F) {
        *self.on_changed.borrow_mut() = Some(Box::new(f));
    }

    pub fn connect_selection_changed<F: Fn() + 'static>(&self, f: F) {
        *self.on_selection.borrow_mut() = Some(Box::new(f));
    }

    /// Returns `(index, total_points, point, point_type)` for the currently selected point.
    pub fn selected_point(&self) -> Option<(usize, usize, CurvePoint, CurvePointType)> {
        let st = self.state.borrow();
        let n = st.curve.points.len();
        let idx = st.selected.filter(|&i| i < n)?;
        let kind = st
            .point_types
            .get(idx)
            .copied()
            .unwrap_or(CurvePointType::Smooth);
        Some((idx, n, st.curve.points[idx], kind))
    }

    /// Updates the selected point's coordinates and type (used by the GIMP-style numeric bar).
    pub fn update_selected_point(&self, temp_c: f64, rpm: u32, kind: CurvePointType) {
        let changed = {
            let mut st = self.state.borrow_mut();
            sync_point_types(&mut st);
            let Some(idx) = st.selected.filter(|&i| i < st.curve.points.len()) else {
                return;
            };
            let kind_changed = st.point_types[idx] != kind;
            st.point_types[idx] = kind;
            let coord_changed = clamp_drag_point(&mut st.curve.points, idx, temp_c, rpm);
            if coord_changed || kind_changed {
                Some((coord_changed.then(|| st.curve.clone()), true))
            } else {
                None
            }
        };
        if let Some((maybe_curve, _)) = changed {
            if let Some(curve) = maybe_curve
                && let Some(cb) = self.on_changed.borrow().as_ref()
            {
                cb(&curve);
            }
            if let Some(cb) = self.on_selection.borrow().as_ref() {
                cb();
            }
            self.area.queue_draw();
        }
    }
}

fn sync_point_types(st: &mut EditorState) {
    let n = st.curve.points.len();
    if st.point_types.len() < n {
        st.point_types.resize(n, CurvePointType::Smooth);
    } else if st.point_types.len() > n {
        st.point_types.truncate(n);
    }
}

fn plot_rect(width: f64, height: f64) -> (f64, f64, f64, f64) {
    let pw = (width - PAD_LEFT - PAD_RIGHT).max(1.0);
    let ph = (height - PAD_TOP - PAD_BOTTOM).max(1.0);
    (PAD_LEFT, PAD_TOP, pw, ph)
}

fn in_plot_rect(width: f64, height: f64, x: f64, y: f64) -> bool {
    let (pl, pt, pw, ph) = plot_rect(width, height);
    x >= pl && x <= pl + pw && y >= pt && y <= pt + ph
}

fn outside_delete_zone(width: f64, height: f64, x: f64, y: f64) -> bool {
    let (pl, pt, pw, ph) = plot_rect(width, height);
    x < pl - DRAG_DELETE_MARGIN
        || x > pl + pw + DRAG_DELETE_MARGIN
        || y < pt - DRAG_DELETE_MARGIN
        || y > pt + ph + DRAG_DELETE_MARGIN
}

fn temp_to_px(width: f64, temp_c: f64) -> f64 {
    let (pl, _, pw, _) = plot_rect(width, 100.0);
    let frac = ((temp_c - TEMP_MIN) / (TEMP_MAX - TEMP_MIN)).clamp(0.0, 1.0);
    pl + frac * pw
}

fn rpm_to_px(height: f64, rpm: f64) -> f64 {
    let (_, pt, _, ph) = plot_rect(100.0, height);
    let frac = (rpm / FAN_RPM_MAX as f64).clamp(0.0, 1.0);
    pt + ph * (1.0 - frac)
}

fn px_to_temp(width: f64, x: f64) -> f64 {
    let (pl, _, pw, _) = plot_rect(width, 100.0);
    let frac = ((x - pl) / pw).clamp(0.0, 1.0);
    (TEMP_MIN + frac * (TEMP_MAX - TEMP_MIN)).round()
}

fn px_to_rpm(height: f64, y: f64) -> u32 {
    let (_, pt, _, ph) = plot_rect(100.0, height);
    let frac = (1.0 - (y - pt) / ph).clamp(0.0, 1.0);
    let raw = (frac * FAN_RPM_MAX as f64).round() as u32;
    ((raw + 50) / 100 * 100).min(FAN_RPM_MAX)
}

fn hit_test_point(
    curve: &Curve,
    width: f64,
    height: f64,
    x: f64,
    y: f64,
    radius: f64,
) -> Option<usize> {
    let mut best: Option<(usize, f64)> = None;
    for (i, pt) in curve.points.iter().enumerate() {
        let px = temp_to_px(width, pt.temp_c());
        let py = rpm_to_px(height, pt.rpm as f64);
        let d = ((px - x).powi(2) + (py - y).powi(2)).sqrt();
        if d <= radius && best.map(|(_, bd)| d < bd).unwrap_or(true) {
            best = Some((i, d));
        }
    }
    best.map(|(i, _)| i)
}

fn near_curve_line(st: &EditorState, width: f64, height: f64, x: f64, y: f64, tol: f64) -> bool {
    let pts = &st.curve.points;
    if pts.len() < 2 {
        return false;
    }
    let temp_c = px_to_temp(width, x);
    let spline_rpm = eval_design_spline(pts, &st.point_types, temp_c);
    let step_rpm = eval_kernel_step(pts, temp_c) as f64;
    let dy_spline = (rpm_to_px(height, spline_rpm) - y).abs();
    let dy_step = (rpm_to_px(height, step_rpm) - y).abs();
    dy_spline.min(dy_step) <= tol
}

fn eval_kernel_step(pts: &[CurvePoint], temp_c: f64) -> u32 {
    if pts.is_empty() {
        return 0;
    }
    let t_mc = (temp_c * 1000.0).round() as i32;
    if t_mc < pts[0].temp_mc {
        return pts[0].rpm;
    }
    let mut rpm = pts[0].rpm;
    for pt in pts {
        if t_mc >= pt.temp_mc {
            rpm = pt.rpm;
        } else {
            break;
        }
    }
    rpm
}

/// Evaluates a monotonic Fritsch-Carlson cubic Hermite spline (PCHIP) for Smooth points
/// and breaks tangents cleanly at Corner points (GIMP Smooth vs Corner curve semantics).
fn eval_design_spline(pts: &[CurvePoint], types: &[CurvePointType], temp_c: f64) -> f64 {
    let n = pts.len();
    if n == 0 {
        return 0.0;
    }
    if n == 1 || temp_c <= pts[0].temp_c() {
        return pts[0].rpm as f64;
    }
    if temp_c >= pts[n - 1].temp_c() {
        return pts[n - 1].rpm as f64;
    }

    // Locate segment [i, i+1]
    let mut i = 0usize;
    while i + 1 < n && temp_c > pts[i + 1].temp_c() {
        i += 1;
    }
    let x0 = pts[i].temp_c();
    let x1 = pts[i + 1].temp_c();
    let y0 = pts[i].rpm as f64;
    let y1 = pts[i + 1].rpm as f64;
    let h = (x1 - x0).max(1e-6);
    let t = ((temp_c - x0) / h).clamp(0.0, 1.0);

    let kind_i = types.get(i).copied().unwrap_or(CurvePointType::Smooth);
    let kind_next = types.get(i + 1).copied().unwrap_or(CurvePointType::Smooth);

    // Pure linear segment when both endpoints are Corner
    if kind_i == CurvePointType::Corner && kind_next == CurvePointType::Corner {
        return (y0 + (y1 - y0) * t).clamp(0.0, FAN_RPM_MAX as f64);
    }

    let secant = |k: usize| -> f64 {
        let dx = (pts[k + 1].temp_c() - pts[k].temp_c()).max(1e-6);
        (pts[k + 1].rpm as f64 - pts[k].rpm as f64) / dx
    };

    let tangent_at = |k: usize, seg_idx: usize| -> f64 {
        let kind = types.get(k).copied().unwrap_or(CurvePointType::Smooth);
        let d_seg = secant(seg_idx);
        if kind == CurvePointType::Corner {
            return d_seg;
        }
        if k == 0 {
            return d_seg;
        }
        if k + 1 == n {
            return d_seg;
        }
        let d_prev = secant(k - 1);
        let d_next = secant(k);
        // Fritsch-Carlson monotonic harmonic mean guarantees no overshoot
        if d_prev <= 0.0 || d_next <= 0.0 {
            0.0
        } else {
            let h_prev = (pts[k].temp_c() - pts[k - 1].temp_c()).max(1e-6);
            let h_next = (pts[k + 1].temp_c() - pts[k].temp_c()).max(1e-6);
            let w1 = 2.0 * h_next + h_prev;
            let w2 = h_next + 2.0 * h_prev;
            (w1 + w2) / (w1 / d_prev + w2 / d_next)
        }
    };

    let m0 = tangent_at(i, i);
    let m1 = tangent_at(i + 1, i);

    let t2 = t * t;
    let t3 = t2 * t;
    let h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
    let h10 = t3 - 2.0 * t2 + t;
    let h01 = -2.0 * t3 + 3.0 * t2;
    let h11 = t3 - t2;

    let y = h00 * y0 + h10 * h * m0 + h01 * y1 + h11 * h * m1;
    y.clamp(y0.min(y1), y0.max(y1))
        .clamp(0.0, FAN_RPM_MAX as f64)
}

fn clamp_drag_point(points: &mut [CurvePoint], idx: usize, temp_c: f64, rpm: u32) -> bool {
    let min_t = if idx == 0 {
        TEMP_MIN
    } else {
        points[idx - 1].temp_c() + 1.0
    };
    let max_t = if idx + 1 >= points.len() {
        TEMP_MAX
    } else {
        points[idx + 1].temp_c() - 1.0
    };
    if min_t > max_t {
        return false;
    }
    let min_r = if idx == 0 { 0 } else { points[idx - 1].rpm };
    let max_r = if idx + 1 >= points.len() {
        FAN_RPM_MAX
    } else {
        points[idx + 1].rpm
    };

    let clamped_t = temp_c.clamp(min_t, max_t).round();
    let clamped_mc = (clamped_t * 1000.0) as i32;
    let clamped_r = (((rpm + 50) / 100) * 100).clamp(min_r, max_r);

    let changed = points[idx].temp_mc != clamped_mc || points[idx].rpm != clamped_r;
    points[idx].temp_mc = clamped_mc;
    points[idx].rpm = clamped_r;
    changed
}

fn insert_point_monotone(
    st: &mut EditorState,
    temp_c: f64,
    rpm: u32,
    kind: CurvePointType,
) -> Option<usize> {
    sync_point_types(st);
    if st.curve.points.len() >= CURVE_MAX_POINTS {
        return None;
    }
    let t_mc = (temp_c.clamp(TEMP_MIN, TEMP_MAX).round() * 1000.0) as i32;
    if st.curve.points.iter().any(|p| p.temp_mc == t_mc) {
        return None;
    }
    let pos = st
        .curve
        .points
        .iter()
        .position(|p| p.temp_mc > t_mc)
        .unwrap_or(st.curve.points.len());
    let min_r = if pos == 0 {
        0
    } else {
        st.curve.points[pos - 1].rpm
    };
    let max_r = if pos >= st.curve.points.len() {
        FAN_RPM_MAX
    } else {
        st.curve.points[pos].rpm
    };
    let q_rpm = (((rpm + 50) / 100) * 100).clamp(min_r, max_r);
    st.curve.points.insert(
        pos,
        CurvePoint {
            temp_mc: t_mc,
            rpm: q_rpm,
        },
    );
    st.point_types.insert(pos, kind);
    Some(pos)
}

fn draw_curve(cr: &cairo::Context, width: f64, height: f64, fg: gdk::RGBA, st: &EditorState) {
    let (pl, pt, pw, ph) = plot_rect(width, height);
    let r = fg.red() as f64;
    let g = fg.green() as f64;
    let b = fg.blue() as f64;
    let dark = (r + g + b) / 3.0 > 0.5;
    let (ar, ag, ab) = st.accent;

    // Subtle plot background
    cr.set_source_rgba(r, g, b, if dark { 0.03 } else { 0.025 });
    cr.rectangle(pl, pt, pw, ph);
    let _ = cr.fill();

    // Gridlines: temperature (every 10°C) & RPM (every 1000 RPM + max)
    cr.select_font_face("Sans", cairo::FontSlant::Normal, cairo::FontWeight::Normal);
    cr.set_font_size(10.0);

    for t in (20..=100).step_by(10) {
        let x = temp_to_px(width, t as f64);
        let major = t % 20 == 0;
        cr.set_source_rgba(r, g, b, if major { 0.14 } else { 0.06 });
        cr.set_line_width(1.0);
        cr.move_to(x, pt);
        cr.line_to(x, pt + ph);
        let _ = cr.stroke();
        if major {
            cr.set_source_rgba(r, g, b, 0.72);
            let lbl = format!("{t}°C");
            if let Ok(ext) = cr.text_extents(&lbl) {
                cr.move_to(x - ext.width() * 0.5, pt + ph + 16.0);
                let _ = cr.show_text(&lbl);
            }
        }
    }

    for rpm in [0u32, 1000, 2000, 3000, 4000, FAN_RPM_MAX] {
        let y = rpm_to_px(height, rpm as f64);
        cr.set_source_rgba(r, g, b, if rpm == 0 { 0.20 } else { 0.10 });
        cr.set_line_width(1.0);
        cr.move_to(pl, y);
        cr.line_to(pl + pw, y);
        let _ = cr.stroke();

        cr.set_source_rgba(r, g, b, 0.72);
        let lbl = format!("{rpm}");
        if let Ok(ext) = cr.text_extents(&lbl) {
            cr.move_to(pl - ext.width() - 7.0, y + 3.5);
            let _ = cr.show_text(&lbl);
        }
    }

    // Plot border
    cr.set_source_rgba(r, g, b, 0.22);
    cr.set_line_width(1.0);
    cr.rectangle(pl, pt, pw, ph);
    let _ = cr.stroke();

    // Clip curve layers to plot frame
    let _ = cr.save();
    cr.rectangle(pl, pt, pw, ph);
    cr.clip();

    let pts = &st.curve.points;
    let hyst_c = (st.curve.hysteresis_mc as f64) / 1000.0;

    if !pts.is_empty() {
        // 1. Gradient area fill beneath kernel step curve
        let base_y = pt + ph;
        cr.new_path();
        let first_y = rpm_to_px(height, pts[0].rpm as f64);
        cr.move_to(pl, base_y);
        cr.line_to(pl, first_y);
        let mut prev_y = first_y;
        for pt_item in pts {
            let x = temp_to_px(width, pt_item.temp_c());
            let y = rpm_to_px(height, pt_item.rpm as f64);
            cr.line_to(x, prev_y);
            cr.line_to(x, y);
            prev_y = y;
        }
        cr.line_to(pl + pw, prev_y);
        cr.line_to(pl + pw, base_y);
        cr.close_path();

        let grad = cairo::LinearGradient::new(0.0, pt, 0.0, base_y);
        grad.add_color_stop_rgba(0.0, ar, ag, ab, if dark { 0.22 } else { 0.16 });
        grad.add_color_stop_rgba(1.0, ar, ag, ab, 0.015);
        let _ = cr.set_source(&grad);
        let _ = cr.fill();

        // 2. Hysteresis spin-down band (shaded strip to the left of each rising threshold)
        if hyst_c > 0.1 {
            cr.set_source_rgba(ar, ag, ab, if dark { 0.16 } else { 0.12 });
            for i in 1..pts.len() {
                let x_rise = temp_to_px(width, pts[i].temp_c());
                let x_fall = temp_to_px(width, (pts[i].temp_c() - hyst_c).max(TEMP_MIN));
                let y_low = rpm_to_px(height, pts[i - 1].rpm as f64);
                let y_high = rpm_to_px(height, pts[i].rpm as f64);
                cr.rectangle(
                    x_fall,
                    y_high,
                    (x_rise - x_fall).max(0.0),
                    (y_low - y_high).abs(),
                );
                let _ = cr.fill();
            }
        }

        // 3. GIMP-style Smooth/Corner design guide spline
        if pts.len() >= 2 {
            cr.new_path();
            let steps = 96;
            for s in 0..=steps {
                let t = TEMP_MIN + (s as f64 / steps as f64) * (TEMP_MAX - TEMP_MIN);
                let rpm = eval_design_spline(pts, &st.point_types, t);
                let x = temp_to_px(width, t);
                let y = rpm_to_px(height, rpm);
                if s == 0 {
                    cr.move_to(x, y);
                } else {
                    cr.line_to(x, y);
                }
            }
            cr.set_source_rgba(ar, ag, ab, 0.45);
            cr.set_line_width(1.6);
            cr.set_dash(&[5.0, 4.0], 0.0);
            let _ = cr.stroke();
            cr.set_dash(&[], 0.0);
        }

        // 4. Actual kernel step response line
        cr.new_path();
        cr.move_to(pl, first_y);
        let mut py = first_y;
        for pt_item in pts {
            let x = temp_to_px(width, pt_item.temp_c());
            let y = rpm_to_px(height, pt_item.rpm as f64);
            cr.line_to(x, py);
            cr.line_to(x, y);
            py = y;
        }
        cr.line_to(pl + pw, py);
        cr.set_source_rgba(ar, ag, ab, 0.96);
        cr.set_line_width(2.4);
        let _ = cr.stroke();
    }

    // 5. Live sensor temperature & RPM operating point crosshair
    if let Some(t) = st.live_temp_c {
        let lx = temp_to_px(width, t);
        cr.set_source_rgba(0.95, 0.42, 0.20, 0.72);
        cr.set_line_width(1.3);
        cr.set_dash(&[4.0, 4.0], 0.0);
        cr.move_to(lx, pt);
        cr.line_to(lx, pt + ph);
        let _ = cr.stroke();
        cr.set_dash(&[], 0.0);

        if let Some(rpm) = st.live_rpm {
            let ly = rpm_to_px(height, rpm as f64);
            cr.arc(lx, ly, 4.6, 0.0, 2.0 * PI);
            cr.set_source_rgba(0.95, 0.42, 0.20, 0.95);
            let _ = cr.fill();
            cr.arc(lx, ly, 7.6, 0.0, 2.0 * PI);
            cr.set_source_rgba(0.95, 0.42, 0.20, 0.25);
            let _ = cr.fill();
        }
    }

    // 6. GIMP-style pointer crosshair guide inside plot
    if st.editable
        && let Some((mx, my)) = st.pointer_pos
        && in_plot_rect(width, height, mx, my)
        && !st.drag_delete_armed
    {
        cr.set_source_rgba(r, g, b, 0.22);
        cr.set_line_width(1.0);
        cr.set_dash(&[2.0, 3.0], 0.0);
        cr.move_to(mx, pt);
        cr.line_to(mx, pt + ph);
        cr.move_to(pl, my);
        cr.line_to(pl + pw, my);
        let _ = cr.stroke();
        cr.set_dash(&[], 0.0);
    }

    let _ = cr.restore();

    // 7. Control point handles (Smooth = circle, Corner = diamond)
    for (i, pt_item) in pts.iter().enumerate() {
        let px = temp_to_px(width, pt_item.temp_c());
        let py = rpm_to_px(height, pt_item.rpm as f64);
        let is_selected = st.selected == Some(i);
        let is_hovered = st.hovered == Some(i);
        let is_dragging = st.dragging == Some(i);
        let deleting = is_dragging && st.drag_delete_armed;
        let kind = st
            .point_types
            .get(i)
            .copied()
            .unwrap_or(CurvePointType::Smooth);

        let (hr, hg, hb) = if deleting {
            (0.90, 0.22, 0.22)
        } else {
            (ar, ag, ab)
        };
        let radius = if is_dragging || is_hovered {
            7.2
        } else if is_selected {
            6.6
        } else {
            5.4
        };

        // Soft hover/selection halo
        if is_selected || is_hovered || is_dragging {
            draw_handle_shape(cr, px, py, radius + 3.8, kind);
            cr.set_source_rgba(hr, hg, hb, if deleting { 0.35 } else { 0.22 });
            let _ = cr.fill();
        }

        // Handle body
        draw_handle_shape(cr, px, py, radius, kind);
        if is_selected || is_dragging {
            cr.set_source_rgba(hr, hg, hb, 1.0);
        } else if dark {
            cr.set_source_rgba(0.14, 0.16, 0.20, 0.96);
        } else {
            cr.set_source_rgba(0.98, 0.99, 1.0, 0.96);
        }
        let _ = cr.fill_preserve();

        cr.set_source_rgba(
            if is_selected || is_dragging { 1.0 } else { hr },
            if is_selected || is_dragging { 1.0 } else { hg },
            if is_selected || is_dragging { 1.0 } else { hb },
            0.96,
        );
        cr.set_line_width(if is_selected { 2.0 } else { 1.8 });
        let _ = cr.stroke();
    }

    // 8. Top-left coordinate & status HUD (GIMP-style live x/y readout)
    let hud_text = if st.drag_delete_armed {
        tr("Release outside grid to delete point")
    } else if let Some(idx) = st.dragging.or(st.hovered) {
        if let Some(pt_item) = pts.get(idx) {
            let kind_lbl = match st
                .point_types
                .get(idx)
                .copied()
                .unwrap_or(CurvePointType::Smooth)
            {
                CurvePointType::Smooth => tr("Smooth"),
                CurvePointType::Corner => tr("Corner"),
            };
            let base = tr_fmt(
                "Point {index} ({kind}): {temp} °C → {rpm} RPM",
                &[
                    ("index", &(idx + 1).to_string()),
                    ("kind", &kind_lbl),
                    ("temp", &format!("{:.0}", pt_item.temp_c())),
                    ("rpm", &pt_item.rpm.to_string()),
                ],
            );
            if st.shift_held && st.dragging.is_some() {
                format!("{base} · {}", tr("Axis locked"))
            } else {
                base
            }
        } else {
            String::new()
        }
    } else if let Some((mx, my)) = st
        .pointer_pos
        .filter(|&(x, y)| in_plot_rect(width, height, x, y))
    {
        tr_fmt(
            "Cursor: {temp} °C · {rpm} RPM  ({count}/{max} pts)",
            &[
                ("temp", &format!("{:.0}", px_to_temp(width, mx))),
                ("rpm", &px_to_rpm(height, my).to_string()),
                ("count", &pts.len().to_string()),
                ("max", &CURVE_MAX_POINTS.to_string()),
            ],
        )
    } else {
        tr_fmt(
            "Solid: kernel steps · Dashed: spline guide  ({count}/{max} pts)",
            &[
                ("count", &pts.len().to_string()),
                ("max", &CURVE_MAX_POINTS.to_string()),
            ],
        )
    };

    if !hud_text.is_empty() {
        cr.select_font_face("Sans", cairo::FontSlant::Normal, cairo::FontWeight::Normal);
        cr.set_font_size(10.2);
        if st.drag_delete_armed {
            cr.set_source_rgba(0.92, 0.28, 0.25, 0.96);
        } else {
            cr.set_source_rgba(r, g, b, 0.78);
        }
        cr.move_to(pl, 14.5);
        let _ = cr.show_text(&hud_text);
    }
}

fn draw_handle_shape(cr: &cairo::Context, x: f64, y: f64, radius: f64, kind: CurvePointType) {
    cr.new_path();
    match kind {
        CurvePointType::Smooth => {
            cr.arc(x, y, radius, 0.0, 2.0 * PI);
        }
        CurvePointType::Corner => {
            let d = radius * 1.15;
            cr.move_to(x, y - d);
            cr.line_to(x + d, y);
            cr.line_to(x, y + d);
            cr.line_to(x - d, y);
            cr.close_path();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn drag_clamping_preserves_monotonicity() {
        let mut pts = Curve::default_for_fan(0).points;
        assert!(clamp_drag_point(&mut pts, 1, 90.0, 4500));
        assert!(pts[1].temp_mc < pts[2].temp_mc);
        assert!(pts[1].rpm <= pts[2].rpm);
        assert_eq!(pts[1].rpm % 100, 0);
    }

    #[test]
    fn spline_is_monotonic_and_respects_endpoints() {
        let pts = vec![
            CurvePoint {
                temp_mc: 40000,
                rpm: 1400,
            },
            CurvePoint {
                temp_mc: 60000,
                rpm: 2800,
            },
            CurvePoint {
                temp_mc: 85000,
                rpm: 4400,
            },
        ];
        let types = vec![CurvePointType::Smooth; 3];
        let mut prev = 0.0;
        for t in 35..=90 {
            let v = eval_design_spline(&pts, &types, t as f64);
            assert!(v >= prev - 1e-6, "spline decreased at {t}°C: {v} < {prev}");
            prev = v;
        }
        assert!((eval_design_spline(&pts, &types, 40.0) - 1400.0).abs() < 1e-3);
        assert!((eval_design_spline(&pts, &types, 85.0) - 4400.0).abs() < 1e-3);
    }
}
