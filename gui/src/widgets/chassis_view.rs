// SPDX-License-Identifier: GPL-2.0-only

use std::cell::RefCell;
use std::f64::consts::PI;
use std::rc::Rc;

use gtk4::DrawingArea;
use gtk4::cairo;
use gtk4::glib;
use gtk4::prelude::*;

use crate::i18n::{tr, tr_fmt};
use crate::model::{ControllerStatus, FAN_RPM_MAX};
use crate::sys_telemetry::SystemTelemetry;

#[derive(Debug, Clone)]
struct ChassisState {
    status: Option<ControllerStatus>,
    sys: SystemTelemetry,
    target_rpm: [f64; 2],
    display_rpm: [f64; 2],
    fan_phase: [f64; 2],
    flow_phase: [f64; 2],
    last_frame_us: Option<i64>,
    animate_fans: bool,
}

impl Default for ChassisState {
    fn default() -> Self {
        Self {
            status: None,
            sys: SystemTelemetry::default(),
            target_rpm: [0.0, 0.0],
            display_rpm: [0.0, 0.0],
            fan_phase: [0.0, 0.0],
            flow_phase: [0.0, 0.0],
            last_frame_us: None,
            animate_fans: true,
        }
    }
}

#[derive(Clone)]
pub struct ChassisView {
    area: DrawingArea,
    state: Rc<RefCell<ChassisState>>,
}

impl ChassisView {
    pub fn new() -> Self {
        let state = Rc::new(RefCell::new(ChassisState::default()));
        let area = DrawingArea::builder()
            .hexpand(true)
            .vexpand(false)
            .content_height(468)
            .build();
        area.set_size_request(360, 360);
        area.add_css_class("card");

        let state_draw = state.clone();
        area.set_draw_func(move |w, cr, width, height| {
            let fg = w.color();
            let dark = (fg.red() as f64 + fg.green() as f64 + fg.blue() as f64) / 3.0 > 0.5;
            let st = state_draw.borrow();
            draw_chassis(cr, width as f64, height as f64, dark, &st);
        });

        // Vsync-driven animation tick (runs only while widget is mapped & visible)
        let state_tick = state.clone();
        area.add_tick_callback(move |widget, clock| {
            if !widget.is_mapped() {
                state_tick.borrow_mut().last_frame_us = None;
                return glib::ControlFlow::Continue;
            }
            let now_us = clock.frame_time();
            let mut st = state_tick.borrow_mut();
            let dt = st
                .last_frame_us
                .map(|prev| ((now_us - prev) as f64 / 1_000_000.0).clamp(0.0, 0.05))
                .unwrap_or(0.0);
            st.last_frame_us = Some(now_us);

            if !st.animate_fans {
                st.display_rpm = st.target_rpm;
                return glib::ControlFlow::Continue;
            }

            if dt <= 0.0 {
                return glib::ControlFlow::Continue;
            }

            let ease = 1.0 - (-7.0 * dt).exp();
            let mut active = false;
            for i in 0..2 {
                let target = st.target_rpm[i];
                let diff = target - st.display_rpm[i];
                if diff.abs() > 0.5 {
                    st.display_rpm[i] += diff * ease;
                    active = true;
                } else {
                    st.display_rpm[i] = target;
                }

                let rpm = st.display_rpm[i];
                if rpm > 1.0 {
                    active = true;
                    let frac = (rpm / f64::from(FAN_RPM_MAX)).clamp(0.0, 1.0);
                    // Alias-free angular speed at 60 Hz for 9 impeller blades (max ~14.5 rad/s)
                    let omega = frac * 14.5;
                    // Fan 1 (index 0, right) spins clockwise (+); Fan 2 (index 1, left) counter-clockwise (-)
                    let dir = if i == 0 { 1.0 } else { -1.0 };
                    st.fan_phase[i] = (st.fan_phase[i] + dir * omega * dt).rem_euclid(2.0 * PI);

                    let flow_rate = 0.42 + 2.10 * frac;
                    st.flow_phase[i] = (st.flow_phase[i] + flow_rate * dt).rem_euclid(1.0);
                }
            }
            drop(st);

            if active {
                widget.queue_draw();
            }
            glib::ControlFlow::Continue
        });

        Self { area, state }
    }

    pub fn widget(&self) -> &DrawingArea {
        &self.area
    }

    pub fn set_animate_fans(&self, animate: bool) {
        {
            let mut st = self.state.borrow_mut();
            st.animate_fans = animate;
            st.last_frame_us = None;
            if !animate {
                st.display_rpm = st.target_rpm;
            }
        }
        self.area.queue_draw();
    }

    pub fn set_status(&self, status: &ControllerStatus, sys: &SystemTelemetry) {
        {
            let mut st = self.state.borrow_mut();
            let first = st.status.is_none();
            st.target_rpm = [f64::from(status.fan.rpm[0]), f64::from(status.fan.rpm[1])];
            if first || !st.animate_fans {
                st.display_rpm = st.target_rpm;
            }
            st.status = Some(status.clone());
            st.sys = sys.clone();
        }
        self.area.queue_draw();
    }
}

fn temp_rgb(temp_c: Option<f64>) -> (f64, f64, f64) {
    let Some(t) = temp_c else {
        return (0.48, 0.53, 0.62);
    };
    if t < 42.0 {
        (0.21, 0.52, 0.89) // cool blue
    } else if t < 56.0 {
        (0.18, 0.68, 0.52) // calm teal-green
    } else if t < 70.0 {
        (0.88, 0.66, 0.16) // warm amber
    } else if t < 84.0 {
        (0.92, 0.44, 0.18) // hot orange
    } else {
        (0.88, 0.22, 0.24) // critical red
    }
}

fn usage_rgb(pct: f64) -> (f64, f64, f64) {
    if pct < 45.0 {
        (0.21, 0.58, 0.88)
    } else if pct < 75.0 {
        (0.88, 0.66, 0.16)
    } else {
        (0.92, 0.42, 0.18)
    }
}

/// Cool side-intake color (brighter cyan-blue in dark theme, deep crisp blue in light theme).
fn intake_rgb(dark: bool) -> (f64, f64, f64) {
    if dark {
        (0.24, 0.72, 0.98)
    } else {
        (0.10, 0.48, 0.86)
    }
}

/// Warm/hot rear-exhaust color driven smoothly by die temperature so exhaust always reads warmer than intake.
fn exhaust_rgb(temp_c: Option<f64>, dark: bool) -> (f64, f64, f64) {
    let t = temp_c.unwrap_or(50.0);
    let warm = if dark {
        (0.96, 0.68, 0.26)
    } else {
        (0.86, 0.52, 0.10)
    };
    let hot = if dark {
        (0.98, 0.45, 0.16)
    } else {
        (0.88, 0.34, 0.08)
    };
    let crit = if dark {
        (0.96, 0.24, 0.22)
    } else {
        (0.84, 0.14, 0.16)
    };
    if t <= 45.0 {
        warm
    } else if t < 68.0 {
        blend_rgb(warm, hot, (t - 45.0) / 23.0)
    } else {
        blend_rgb(hot, crit, ((t - 68.0) / 18.0).clamp(0.0, 1.0))
    }
}

fn fan_rgb(rpm: u32) -> (f64, f64, f64) {
    if rpm == 0 {
        (0.50, 0.56, 0.65)
    } else if rpm < 2400 {
        (0.20, 0.65, 0.85)
    } else if rpm < 3600 {
        (0.20, 0.72, 0.56)
    } else {
        (0.92, 0.56, 0.18)
    }
}

fn blend_rgb(a: (f64, f64, f64), b: (f64, f64, f64), t: f64) -> (f64, f64, f64) {
    let t = t.clamp(0.0, 1.0);
    (
        a.0 + (b.0 - a.0) * t,
        a.1 + (b.1 - a.1) * t,
        a.2 + (b.2 - a.2) * t,
    )
}

fn round_rect(cr: &cairo::Context, x: f64, y: f64, w: f64, h: f64, r: f64) {
    let r = r.min(w * 0.5).min(h * 0.5);
    cr.new_sub_path();
    cr.arc(x + w - r, y + r, r, -PI / 2.0, 0.0);
    cr.arc(x + w - r, y + h - r, r, 0.0, PI / 2.0);
    cr.arc(x + r, y + h - r, r, PI / 2.0, PI);
    cr.arc(x + r, y + r, r, PI, 3.0 * PI / 2.0);
    cr.close_path();
}

fn fmt_temp(t: Option<f64>) -> String {
    t.map(|v| format!("{v:.1} °C"))
        .unwrap_or_else(|| "— °C".to_string())
}

fn fmt_temp_short(t: Option<f64>) -> String {
    t.map(|v| format!("{v:.0} °C"))
        .unwrap_or_else(|| "—".to_string())
}

fn fmt_watts(w: Option<f64>) -> String {
    match w {
        Some(v) if v >= 100.0 => format!("{v:.0} W"),
        Some(v) => format!("{v:.1} W"),
        None => "— W".to_string(),
    }
}

fn fmt_freq_mhz(mhz: Option<f64>) -> String {
    match mhz {
        Some(m) if m >= 1000.0 => format!("{:.2} GHz", m / 1000.0),
        Some(m) => format!("{m:.0} MHz"),
        None => "—".to_string(),
    }
}

fn fan_mode_badge(status: &ControllerStatus) -> (String, (f64, f64, f64)) {
    if status.fan.safety_override {
        return (tr("Safety"), (0.90, 0.28, 0.24));
    }
    match status.fan.mode.as_str() {
        "automatic" => (tr("Auto"), (0.18, 0.68, 0.52)),
        "curve" => (tr("Curve"), (0.21, 0.52, 0.89)),
        "manual" => (tr("Manual"), (0.90, 0.56, 0.16)),
        "timed" => (tr("Timed"), (0.86, 0.44, 0.20)),
        _ => (tr("Auto"), (0.48, 0.53, 0.62)),
    }
}

fn format_fan_detail(status: &ControllerStatus, idx: usize) -> String {
    let applied = status.fan.applied[idx];
    if status.fan.safety_override {
        return if applied >= 0 {
            tr_fmt("Safety · {rpm} RPM", &[("rpm", &applied.to_string())])
        } else {
            tr("Safety override")
        };
    }
    match status.fan.mode.as_str() {
        "automatic" => tr("Firmware managed"),
        "timed" => {
            let tgt = if applied >= 0 {
                applied as u32
            } else {
                status.fan.targets[idx]
            };
            let secs = status.fan.session_remaining_ms.div_ceil(1000);
            tr_fmt(
                "Timed {secs}s · {rpm} RPM",
                &[("secs", &secs.to_string()), ("rpm", &tgt.to_string())],
            )
        }
        "curve" => {
            if applied >= 0 {
                tr_fmt("Target {rpm} RPM", &[("rpm", &applied.to_string())])
            } else {
                tr("Curve active")
            }
        }
        "manual" => {
            let tgt = if applied >= 0 {
                applied as u32
            } else {
                status.fan.targets[idx]
            };
            tr_fmt("Target {rpm} RPM", &[("rpm", &tgt.to_string())])
        }
        _ => tr("Firmware managed"),
    }
}

fn localized_battery_status(raw: Option<&str>) -> String {
    match raw.unwrap_or("") {
        "Charging" => tr("Charging"),
        "Discharging" => tr("Discharging"),
        "Full" => tr("Full"),
        "Not charging" => tr("Not charging"),
        other if !other.is_empty() => other.to_string(),
        _ => tr("Unknown"),
    }
}

fn draw_chassis(cr: &cairo::Context, width: f64, height: f64, dark: bool, st: &ChassisState) {
    // Logical coordinate space: 980x468 (center x=490)
    // Left component cards: x=6..218 (w=212) | Chassis: x=256..724 (w=468) | Right cards: x=762..974 (w=212)
    const VW: f64 = 980.0;
    const VH: f64 = 468.0;
    const CHASSIS_SHIFT_X: f64 = 20.0;

    let pad = 6.0;
    let avail_w = (width - pad * 2.0).max(1.0);
    let avail_h = (height - pad * 2.0).max(1.0);
    let scale = (avail_w / VW).min(avail_h / VH);
    let ox = (width - VW * scale) * 0.5;
    let oy = (height - VH * scale) * 0.5;

    let _ = cr.save();
    cr.translate(ox, oy);
    cr.scale(scale, scale);

    // Theme palette
    let (
        chassis_bg,
        chassis_stroke,
        inner_stroke,
        comp_bg,
        comp_stroke,
        shroud_bg,
        text_main,
        text_sub,
        card_bg,
        divider_c,
        track_bg,
    ) = if dark {
        (
            (0.13, 0.15, 0.19, 1.0),
            (0.40, 0.45, 0.54, 1.0),
            (0.24, 0.28, 0.34, 1.0),
            (0.17, 0.20, 0.25, 1.0),
            (0.36, 0.41, 0.49, 1.0),
            (0.11, 0.13, 0.17, 0.96),
            (0.94, 0.95, 0.97, 0.96),
            (0.70, 0.75, 0.82, 0.92),
            (0.16, 0.18, 0.23, 0.95),
            (1.0, 1.0, 1.0, 0.09),
            (1.0, 1.0, 1.0, 0.12),
        )
    } else {
        (
            (0.92, 0.93, 0.95, 1.0),
            (0.46, 0.50, 0.57, 1.0),
            (0.75, 0.78, 0.83, 1.0),
            (0.86, 0.88, 0.91, 1.0),
            (0.56, 0.60, 0.67, 1.0),
            (0.81, 0.84, 0.88, 0.96),
            (0.12, 0.14, 0.18, 0.96),
            (0.34, 0.38, 0.45, 0.92),
            (0.97, 0.98, 0.99, 0.97),
            (0.0, 0.0, 0.0, 0.09),
            (0.0, 0.0, 0.0, 0.10),
        )
    };

    // Extract live EC + host system telemetry
    let (t_cput, t_gput, t_cpus, t_gpus, t_rtmp, t_sbts, t_mpts) = if let Some(s) = &st.status {
        (
            s.temp_celsius(1),
            s.temp_celsius(2),
            s.temp_celsius(3),
            s.temp_celsius(4),
            s.temp_celsius(5),
            s.temp_celsius(6),
            s.temp_celsius(7),
        )
    } else {
        (None, None, None, None, None, None, None)
    };

    let (f1_rpm, f2_rpm, f1_detail, f2_detail, fan_badge) = if let Some(s) = &st.status {
        (
            s.fan.rpm[0],
            s.fan.rpm[1],
            format_fan_detail(s, 0),
            format_fan_detail(s, 1),
            fan_mode_badge(s),
        )
    } else {
        (
            0,
            0,
            tr("Waiting"),
            tr("Waiting"),
            (tr("Waiting"), (0.48, 0.53, 0.62)),
        )
    };

    let (pl_pill, pl_pill_c) = if let Some(s) = &st.status {
        let c = if s.power.dirty {
            (0.92, 0.44, 0.18)
        } else if s.power.owned {
            (0.21, 0.52, 0.89)
        } else {
            (0.48, 0.55, 0.64)
        };
        (
            format!(
                "PL {}/{}W",
                s.power.limits_watts[0], s.power.limits_watts[1]
            ),
            c,
        )
    } else {
        ("PL —".to_string(), (0.48, 0.53, 0.62))
    };

    let sys = &st.sys;
    let nvme_temp = sys.nvme_temp_c;
    let nvme_peak = sys.nvme_peak_temp_c;
    let mem_max_temp = sys.memory_temps_c.iter().copied().reduce(f64::max);
    let wifi_temp = sys.wifi_temp_c;

    let f1_anim_rpm = st.display_rpm[0];
    let f2_anim_rpm = st.display_rpm[1];
    let gput_c = temp_rgb(t_gput);
    let cput_c = temp_rgb(t_cput);
    let gpus_c = temp_rgb(t_gpus);
    let cpus_c = temp_rgb(t_cpus);
    let mpts_c = temp_rgb(t_mpts);
    let rtmp_c = temp_rgb(t_rtmp);
    let sbts_c = temp_rgb(t_sbts);
    let nvme_c = temp_rgb(nvme_temp.or(nvme_peak));
    let mem_c = temp_rgb(mem_max_temp);
    let wifi_c = temp_rgb(wifi_temp);
    let cool_c = intake_rgb(dark);
    let gpu_exhaust_c = exhaust_rgb(t_gput, dark);
    let cpu_exhaust_c = exhaust_rgb(t_cput, dark);

    // =========================================================================
    // D-FACE INTERNAL CHASSIS SCHEMATIC (translated +20 px so center x = 490)
    // =========================================================================
    let _ = cr.save();
    cr.translate(CHASSIS_SHIFT_X, 0.0);

    // === 1. Outer D-Face Chassis Body ===
    round_rect(cr, 236.0, 56.0, 468.0, 386.0, 16.0);
    cr.set_source_rgba(chassis_bg.0, chassis_bg.1, chassis_bg.2, chassis_bg.3);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(
        chassis_stroke.0,
        chassis_stroke.1,
        chassis_stroke.2,
        chassis_stroke.3,
    );
    cr.set_line_width(2.0);
    let _ = cr.stroke();

    round_rect(cr, 244.0, 64.0, 452.0, 370.0, 11.0);
    cr.set_source_rgba(inner_stroke.0, inner_stroke.1, inner_stroke.2, 0.72);
    cr.set_line_width(1.0);
    let _ = cr.stroke();

    // === 2. Volute Fan Shrouds ===
    draw_fan_shroud(
        cr,
        true,
        shroud_bg,
        comp_stroke,
        inner_stroke,
        f2_anim_rpm,
        st.flow_phase[1],
        cool_c,
        gpu_exhaust_c,
        st.animate_fans,
        dark,
    );
    draw_fan_shroud(
        cr,
        false,
        shroud_bg,
        comp_stroke,
        inner_stroke,
        f1_anim_rpm,
        st.flow_phase[0],
        cool_c,
        cpu_exhaust_c,
        st.animate_fans,
        dark,
    );

    // === 3. Rear Exhaust Fin Stacks (top, warm/hot) & Side Intake Grilles (sides, cool) ===
    let vents = [
        (256.0, 58.0, 96.0, 16.0, true, gpu_exhaust_c, f2_anim_rpm),
        (588.0, 58.0, 96.0, 16.0, true, cpu_exhaust_c, f1_anim_rpm),
        (238.0, 104.0, 14.0, 60.0, false, cool_c, f2_anim_rpm),
        (688.0, 104.0, 14.0, 60.0, false, cool_c, f1_anim_rpm),
    ];
    for (vx, vy, vw, vh, horizontal, vent_c, rpm) in vents {
        let tint_alpha = if rpm > 10.0 {
            if dark { 0.24 } else { 0.17 }
        } else {
            0.08
        };
        round_rect(cr, vx, vy, vw, vh, 2.5);
        cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
        let _ = cr.fill_preserve();
        cr.set_source_rgba(vent_c.0, vent_c.1, vent_c.2, tint_alpha);
        let _ = cr.fill_preserve();
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.95);
        cr.set_line_width(1.1);
        let _ = cr.stroke();

        cr.set_source_rgba(inner_stroke.0, inner_stroke.1, inner_stroke.2, 0.92);
        cr.set_line_width(1.0);
        if horizontal {
            let mut x = vx + 6.0;
            while x < vx + vw - 4.0 {
                cr.move_to(x, vy + 2.0);
                cr.line_to(x, vy + vh - 2.0);
                x += 6.0;
            }
        } else {
            let mut y = vy + 6.0;
            while y < vy + vh - 4.0 {
                cr.move_to(vx + 2.0, y);
                cr.line_to(vx + vw - 2.0, y);
                y += 6.0;
            }
        }
        let _ = cr.stroke();
    }

    // Rear I/O & DC-in port block (top center)
    round_rect(cr, 416.0, 56.0, 108.0, 22.0, 3.5);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 1.0);
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    draw_centered_label_fit(
        cr,
        470.0,
        70.5,
        &tr("REAR I/O · DC-IN"),
        9.2,
        98.0,
        text_sub,
    );

    // === 4. Shared Dual Copper Heatpipe Assembly ===
    let pipe_color = if dark {
        (0.56, 0.41, 0.29, 0.62)
    } else {
        (0.64, 0.45, 0.30, 0.58)
    };
    cr.set_line_cap(cairo::LineCap::Round);
    cr.set_source_rgba(pipe_color.0, pipe_color.1, pipe_color.2, pipe_color.3);
    cr.set_line_width(7.0);
    cr.move_to(266.0, 77.0);
    cr.line_to(338.0, 77.0);
    cr.curve_to(362.0, 77.0, 368.0, 130.0, 396.0, 130.0);
    cr.line_to(544.0, 130.0);
    cr.curve_to(572.0, 130.0, 578.0, 77.0, 602.0, 77.0);
    cr.line_to(674.0, 77.0);
    let _ = cr.stroke();

    cr.set_source_rgba(
        pipe_color.0 + 0.06,
        pipe_color.1 + 0.05,
        pipe_color.2 + 0.04,
        pipe_color.3 * 0.90,
    );
    cr.set_line_width(5.6);
    cr.move_to(338.0, 98.0);
    cr.curve_to(360.0, 98.0, 366.0, 152.0, 396.0, 152.0);
    cr.line_to(544.0, 152.0);
    cr.curve_to(574.0, 152.0, 580.0, 98.0, 602.0, 98.0);
    let _ = cr.stroke();

    // === 5. Left Blower (Fan 2 - GPU) & Right Blower (Fan 1 - CPU) ===
    draw_blower(
        cr,
        304.0,
        140.0,
        34.0,
        f2_rpm,
        f2_anim_rpm,
        st.fan_phase[1],
        false,
        "FAN 2",
        comp_bg,
        comp_stroke,
        text_main,
    );
    draw_blower(
        cr,
        636.0,
        140.0,
        34.0,
        f1_rpm,
        f1_anim_rpm,
        st.fan_phase[0],
        true,
        "FAN 1",
        comp_bg,
        comp_stroke,
        text_main,
    );

    // === 6. Animated Cool Side Intake & Hot Rear Exhaust Streams ===
    draw_airflow_streams(
        cr,
        true,
        f2_anim_rpm,
        st.flow_phase[1],
        cool_c,
        gpu_exhaust_c,
        st.animate_fans,
    );
    draw_airflow_streams(
        cr,
        false,
        f1_anim_rpm,
        st.flow_phase[0],
        cool_c,
        cpu_exhaust_c,
        st.animate_fans,
    );

    // === 7. GPU Package & Board Zone ===
    round_rect(cr, 360.0, 110.0, 86.0, 72.0, 6.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 0.96);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(gpus_c.0, gpus_c.1, gpus_c.2, if dark { 0.20 } else { 0.14 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(gpus_c.0, gpus_c.1, gpus_c.2, 0.80);
    cr.set_line_width(1.4);
    let _ = cr.stroke();

    for &(vx, vy) in &[
        (366.0, 122.0),
        (366.0, 148.0),
        (432.0, 122.0),
        (432.0, 148.0),
    ] {
        round_rect(cr, vx, vy, 8.0, 18.0, 1.5);
        cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
        let _ = cr.fill_preserve();
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.85);
        cr.set_line_width(0.9);
        let _ = cr.stroke();
    }

    round_rect(cr, 381.0, 124.0, 44.0, 44.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(gput_c.0, gput_c.1, gput_c.2, if dark { 0.36 } else { 0.26 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(gput_c.0, gput_c.1, gput_c.2, 0.96);
    cr.set_line_width(1.8);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 403.0, 150.0, "GPU", 12.0, 38.0, text_main);

    // === 8. CPU + PCH Package & Board Zone ===
    round_rect(cr, 494.0, 110.0, 88.0, 72.0, 6.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 0.96);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(cpus_c.0, cpus_c.1, cpus_c.2, if dark { 0.20 } else { 0.14 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(cpus_c.0, cpus_c.1, cpus_c.2, 0.80);
    cr.set_line_width(1.4);
    let _ = cr.stroke();

    round_rect(cr, 504.0, 122.0, 44.0, 46.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(cput_c.0, cput_c.1, cput_c.2, if dark { 0.36 } else { 0.26 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(cput_c.0, cput_c.1, cput_c.2, 0.96);
    cr.set_line_width(1.8);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 526.0, 149.5, "CPU", 12.0, 38.0, text_main);

    round_rect(cr, 554.0, 132.0, 21.0, 28.0, 3.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.90);
    cr.set_line_width(1.1);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 564.5, 149.0, "PCH", 8.0, 18.0, text_sub);

    // === 9. Mid-tier Components (all thermally tinted from live sensors) ===
    // USB daughterboard (far mid-left, MPTS)
    round_rect(cr, 248.0, 232.0, 42.0, 60.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(mpts_c.0, mpts_c.1, mpts_c.2, if dark { 0.24 } else { 0.17 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(mpts_c.0, mpts_c.1, mpts_c.2, 0.85);
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 269.0, 265.5, "USB", 10.0, 36.0, text_main);

    // M.2 NVMe SSD (thermally tinted when nvme hwmon present)
    round_rect(cr, 300.0, 244.0, 94.0, 36.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    if nvme_temp.is_some() || nvme_peak.is_some() {
        cr.set_source_rgba(nvme_c.0, nvme_c.1, nvme_c.2, if dark { 0.24 } else { 0.17 });
        let _ = cr.fill_preserve();
        cr.set_source_rgba(nvme_c.0, nvme_c.1, nvme_c.2, 0.85);
    } else {
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.9);
    }
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 347.0, 265.5, "M.2 SSD", 10.0, 84.0, text_main);

    // SO-DIMM memory shield (thermally tinted from spd5118 sensors)
    round_rect(cr, 408.0, 232.0, 124.0, 60.0, 5.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    if mem_max_temp.is_some() {
        cr.set_source_rgba(mem_c.0, mem_c.1, mem_c.2, if dark { 0.24 } else { 0.17 });
        let _ = cr.fill_preserve();
        cr.set_source_rgba(mem_c.0, mem_c.1, mem_c.2, 0.88);
    } else {
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.95);
    }
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    cr.set_dash(&[4.0, 3.0], 0.0);
    cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.70);
    cr.move_to(416.0, 262.0);
    cr.line_to(524.0, 262.0);
    let _ = cr.stroke();
    cr.set_dash(&[], 0.0);
    draw_centered_label_fit(cr, 470.0, 252.0, "SO-DIMM", 10.0, 110.0, text_main);

    // Wi-Fi card (thermally tinted from iwlwifi hwmon)
    round_rect(cr, 558.0, 238.0, 56.0, 44.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    if wifi_temp.is_some() {
        cr.set_source_rgba(wifi_c.0, wifi_c.1, wifi_c.2, if dark { 0.24 } else { 0.17 });
        let _ = cr.fill_preserve();
        cr.set_source_rgba(wifi_c.0, wifi_c.1, wifi_c.2, 0.85);
    } else {
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.9);
    }
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 586.0, 263.5, "WI-FI", 9.6, 48.0, text_main);

    // Ambient board zone (mid-right, SBTS)
    round_rect(cr, 624.0, 232.0, 68.0, 60.0, 4.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(sbts_c.0, sbts_c.1, sbts_c.2, if dark { 0.22 } else { 0.16 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(sbts_c.0, sbts_c.1, sbts_c.2, 0.82);
    cr.set_line_width(1.2);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 658.0, 265.5, &tr("AMBIENT"), 9.4, 60.0, text_main);

    // Charger / battery connector block (RTMP)
    round_rect(cr, 366.0, 300.0, 52.0, 20.0, 3.5);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(rtmp_c.0, rtmp_c.1, rtmp_c.2, if dark { 0.34 } else { 0.24 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(rtmp_c.0, rtmp_c.1, rtmp_c.2, 0.95);
    cr.set_line_width(1.3);
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 392.0, 313.5, "CHG", 9.2, 44.0, text_main);

    // === 10. Lower Half: 4-Cell Battery (with subtle charge fill) & Speakers ===
    round_rect(cr, 310.0, 330.0, 320.0, 100.0, 7.0);
    cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
    let _ = cr.fill_preserve();
    if let Some(cap) = sys.battery.capacity_pct {
        let fill_w = (314.0 * (f64::from(cap) / 100.0)).max(6.0);
        let bat_c = if cap <= 20 {
            (0.90, 0.28, 0.24)
        } else if sys.battery.ac_online == Some(true) {
            (0.18, 0.68, 0.52)
        } else {
            (0.21, 0.56, 0.88)
        };
        let _ = cr.save();
        cr.clip_preserve();
        cr.set_source_rgba(bat_c.0, bat_c.1, bat_c.2, if dark { 0.13 } else { 0.11 });
        cr.rectangle(313.0, 333.0, fill_w, 94.0);
        let _ = cr.fill();
        let _ = cr.restore();
    }
    cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 1.0);
    cr.set_line_width(1.4);
    let _ = cr.stroke();
    cr.set_source_rgba(inner_stroke.0, inner_stroke.1, inner_stroke.2, 0.85);
    cr.set_line_width(1.0);
    for &cx in &[390.0, 470.0, 550.0] {
        cr.move_to(cx, 334.0);
        cr.line_to(cx, 426.0);
    }
    let _ = cr.stroke();
    draw_centered_label_fit(cr, 470.0, 384.0, &tr("BATTERY PACK"), 11.5, 290.0, text_sub);

    let spk_l = tr("SPK L");
    let spk_r = tr("SPK R");
    for (sx, lbl) in [(248.0, spk_l.as_str()), (640.0, spk_r.as_str())] {
        round_rect(cr, sx, 330.0, 52.0, 100.0, 7.0);
        cr.set_source_rgba(comp_bg.0, comp_bg.1, comp_bg.2, 1.0);
        let _ = cr.fill_preserve();
        cr.set_source_rgba(comp_stroke.0, comp_stroke.1, comp_stroke.2, 0.85);
        cr.set_line_width(1.1);
        let _ = cr.stroke();
        draw_centered_label_fit(cr, sx + 26.0, 383.5, lbl, 9.6, 44.0, text_sub);
    }

    let _ = cr.restore(); // end CHASSIS_SHIFT_X

    // =========================================================================
    // LEFT COLUMN — Component Info Blocks (priority-sized, non-crossing leaders)
    // =========================================================================
    let lx = 6.0;
    let cw = 212.0;

    // 1. Fan 2 · GPU (y = 14..94, h = 80)
    let f2_accent = fan_rgb(f2_rpm);
    draw_routed_leader(
        cr,
        &[(218.0, 54.0), (242.0, 54.0), (300.0, 114.0)],
        f2_accent,
    );
    draw_fan_card(
        cr,
        lx,
        14.0,
        cw,
        80.0,
        &tr("Fan 2 · GPU"),
        f2_rpm,
        &f2_detail,
        &fan_badge.0,
        fan_badge.1,
        f2_accent,
        card_bg,
        track_bg,
        text_main,
        text_sub,
        dark,
    );

    // 2. GPU Hero Block (y = 104..258, h = 154)
    let gpu_pill = if sys.gpu.suspended {
        (tr("Asleep"), (0.45, 0.56, 0.72))
    } else if let Some(lim) = sys.gpu.power_limit_watts {
        (format!("{lim:.0} W"), (0.48, 0.55, 0.64))
    } else if sys.gpu.present {
        (tr("Active"), (0.18, 0.68, 0.52))
    } else {
        (tr("Discrete"), (0.48, 0.55, 0.64))
    };
    let gpu_power_str = if sys.gpu.suspended {
        "0.0 W".to_string()
    } else {
        fmt_watts(sys.gpu.power_watts)
    };
    let gpu_load_pct = if sys.gpu.suspended {
        Some(0.0)
    } else {
        sys.gpu.usage_pct.map(f64::from)
    };
    let gpu_clock_str = if sys.gpu.suspended {
        tr("Suspended")
    } else {
        fmt_freq_mhz(sys.gpu.clock_mhz.map(f64::from))
    };
    let gpu_mem_sub = if sys.gpu.suspended {
        None
    } else {
        sys.gpu.mem_clock_mhz.map(|m| {
            tr_fmt(
                "VRAM {freq}",
                &[("freq", &fmt_freq_mhz(Some(f64::from(m))))],
            )
        })
    };
    draw_routed_leader(
        cr,
        &[
            (218.0, 182.0),
            (236.0, 182.0),
            (244.0, 198.0),
            (423.0, 198.0),
            (423.0, 182.0),
        ],
        gput_c,
    );
    draw_compute_hero_card(
        cr,
        lx,
        104.0,
        cw,
        154.0,
        &ComputeCardData {
            title: "GPU",
            badge_text: &gpu_pill.0,
            badge_color: gpu_pill.1,
            die_temp_str: &fmt_temp(t_gput),
            die_temp_color: gput_c,
            die_caption: &tr("Die (GPUT)"),
            power_str: &gpu_power_str,
            power_caption: &tr("GPU Power"),
            load_label: &tr("Usage"),
            load_pct: gpu_load_pct,
            clock_label: &tr("Clock"),
            clock_str: &gpu_clock_str,
            clock_sub: gpu_mem_sub.as_deref(),
            board_label: &tr("Board (GPUS)"),
            board_temp_str: &fmt_temp(t_gpus),
            board_color: gpus_c,
        },
        card_bg,
        divider_c,
        track_bg,
        text_main,
        text_sub,
        dark,
    );

    // 3. SSD & USB I/O (y = 268..352, h = 84)
    let ssd_card_accent = if nvme_temp.is_some() || nvme_peak.is_some() {
        nvme_c
    } else {
        mpts_c
    };
    let ssd_sub = match (nvme_temp, nvme_peak) {
        (Some(c), Some(p)) if p - c >= 3.0 => {
            tr_fmt("Peak {t}", &[("t", &fmt_temp_short(Some(p)))])
        }
        (Some(_), _) => tr("Composite"),
        _ => tr("No sensor"),
    };
    draw_routed_leader(
        cr,
        &[
            (218.0, 286.0),
            (236.0, 286.0),
            (236.0, 214.0),
            (367.0, 214.0),
            (367.0, 244.0),
        ],
        ssd_card_accent,
    );
    draw_dual_metric_card(
        cr,
        lx,
        268.0,
        cw,
        84.0,
        &tr("SSD & USB I/O"),
        ssd_card_accent,
        &tr("NVMe SSD"),
        &fmt_temp(nvme_temp.or(nvme_peak)),
        &ssd_sub,
        nvme_c,
        &tr("USB 5V"),
        &fmt_temp(t_mpts),
        "MPTS",
        mpts_c,
        card_bg,
        divider_c,
        text_main,
        text_sub,
    );

    // 4. Power & Battery (y = 362..454, h = 92)
    let ac_pill = match sys.battery.ac_online {
        Some(true) => (tr("AC"), (0.18, 0.68, 0.52)),
        Some(false) => (tr("Battery"), (0.90, 0.56, 0.16)),
        None => (tr("Power"), (0.48, 0.53, 0.62)),
    };
    draw_routed_leader(
        cr,
        &[
            (218.0, 398.0),
            (238.0, 398.0),
            (238.0, 310.0),
            (386.0, 310.0),
        ],
        rtmp_c,
    );
    draw_power_battery_card(
        cr,
        lx,
        362.0,
        cw,
        92.0,
        &tr("Power & Battery"),
        &ac_pill.0,
        ac_pill.1,
        &sys.battery,
        t_rtmp,
        rtmp_c,
        card_bg,
        divider_c,
        track_bg,
        text_main,
        text_sub,
        dark,
    );

    // =========================================================================
    // RIGHT COLUMN — Component Info Blocks (priority-sized, non-crossing leaders)
    // =========================================================================
    let rx = 762.0;

    // 1. Fan 1 · CPU (y = 14..94, h = 80)
    let f1_accent = fan_rgb(f1_rpm);
    draw_routed_leader(
        cr,
        &[(762.0, 54.0), (738.0, 54.0), (680.0, 114.0)],
        f1_accent,
    );
    draw_fan_card(
        cr,
        rx,
        14.0,
        cw,
        80.0,
        &tr("Fan 1 · CPU"),
        f1_rpm,
        &f1_detail,
        &fan_badge.0,
        fan_badge.1,
        f1_accent,
        card_bg,
        track_bg,
        text_main,
        text_sub,
        dark,
    );

    // 2. CPU Hero Block (y = 104..258, h = 154)
    let cpu_power_str = fmt_watts(sys.cpu.power_watts);
    let cpu_clock_str = fmt_freq_mhz(sys.cpu.freq_avg_mhz);
    let cpu_peak_sub = sys
        .cpu
        .freq_max_mhz
        .map(|m| tr_fmt("Peak {freq}", &[("freq", &fmt_freq_mhz(Some(m)))]));
    draw_routed_leader(
        cr,
        &[
            (762.0, 182.0),
            (744.0, 182.0),
            (736.0, 198.0),
            (558.0, 198.0),
            (558.0, 182.0),
        ],
        cput_c,
    );
    draw_compute_hero_card(
        cr,
        rx,
        104.0,
        cw,
        154.0,
        &ComputeCardData {
            title: "CPU",
            badge_text: &pl_pill,
            badge_color: pl_pill_c,
            die_temp_str: &fmt_temp(t_cput),
            die_temp_color: cput_c,
            die_caption: &tr("Die (CPUT)"),
            power_str: &cpu_power_str,
            power_caption: &tr("Package"),
            load_label: &tr("Usage"),
            load_pct: sys.cpu.usage_pct,
            clock_label: &tr("Clock"),
            clock_str: &cpu_clock_str,
            clock_sub: cpu_peak_sub.as_deref(),
            board_label: &tr("Board (CPUS)"),
            board_temp_str: &fmt_temp(t_cpus),
            board_color: cpus_c,
        },
        card_bg,
        divider_c,
        track_bg,
        text_main,
        text_sub,
        dark,
    );

    // 3. Memory (DDR5 SO-DIMM) (y = 268..352, h = 84)
    draw_routed_leader(
        cr,
        &[
            (762.0, 286.0),
            (744.0, 286.0),
            (744.0, 214.0),
            (490.0, 214.0),
            (490.0, 232.0),
        ],
        mem_c,
    );
    draw_memory_card(
        cr,
        rx,
        268.0,
        cw,
        84.0,
        &tr("Memory (DDR5)"),
        &sys.memory_temps_c,
        mem_c,
        card_bg,
        text_main,
        text_sub,
        dark,
    );

    // 4. Chassis & Wi-Fi (y = 362..454, h = 92)
    let amb_accent = match (t_sbts, wifi_temp) {
        (Some(a), Some(w)) => temp_rgb(Some(a.max(w))),
        (Some(a), None) => temp_rgb(Some(a)),
        (None, Some(w)) => temp_rgb(Some(w)),
        (None, None) => sbts_c,
    };
    draw_routed_leader(
        cr,
        &[
            (762.0, 398.0),
            (736.0, 398.0),
            (736.0, 272.0),
            (712.0, 272.0),
        ],
        amb_accent,
    );
    draw_dual_metric_card(
        cr,
        rx,
        362.0,
        cw,
        92.0,
        &tr("Chassis & Wi-Fi"),
        amb_accent,
        &tr("Ambient"),
        &fmt_temp(t_sbts),
        "SBTS",
        sbts_c,
        &tr("Wi-Fi"),
        &fmt_temp(wifi_temp),
        &tr("Wireless"),
        wifi_c,
        card_bg,
        divider_c,
        text_main,
        text_sub,
    );

    let _ = cr.restore();
}

// =============================================================================
// MULTI-METRIC COMPONENT CARD RENDERERS
// =============================================================================

struct ComputeCardData<'a> {
    title: &'a str,
    badge_text: &'a str,
    badge_color: (f64, f64, f64),
    die_temp_str: &'a str,
    die_temp_color: (f64, f64, f64),
    die_caption: &'a str,
    power_str: &'a str,
    power_caption: &'a str,
    load_label: &'a str,
    load_pct: Option<f64>,
    clock_label: &'a str,
    clock_str: &'a str,
    clock_sub: Option<&'a str>,
    board_label: &'a str,
    board_temp_str: &'a str,
    board_color: (f64, f64, f64),
}

#[allow(clippy::too_many_arguments)]
fn draw_card_frame(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    accent: (f64, f64, f64),
    bg: (f64, f64, f64, f64),
) {
    round_rect(cr, x, y, w, h, 8.0);
    cr.set_source_rgba(bg.0, bg.1, bg.2, bg.3);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.55);
    cr.set_line_width(1.2);
    let _ = cr.stroke();

    // Left priority accent strip
    round_rect(cr, x + 1.5, y + 8.0, 3.8, h - 16.0, 1.9);
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.95);
    let _ = cr.fill();
}

#[allow(clippy::too_many_arguments)]
fn draw_pill(
    cr: &cairo::Context,
    right_x: f64,
    center_y: f64,
    text: &str,
    color: (f64, f64, f64),
    max_w: f64,
    dark: bool,
) {
    cr.select_font_face("Sans", cairo::FontSlant::Normal, cairo::FontWeight::Bold);
    let mut sz = 9.2;
    cr.set_font_size(sz);
    let mut tw = cr.text_extents(text).map(|e| e.width()).unwrap_or(32.0);
    let avail = (max_w - 10.0).max(20.0);
    if tw > avail && tw > 0.0 {
        sz = (sz * (avail / tw)).max(7.2);
        cr.set_font_size(sz);
        tw = cr.text_extents(text).map(|e| e.width()).unwrap_or(avail);
    }
    let pw = tw + 10.0;
    let ph = 15.0;
    let px = right_x - pw;
    let py = center_y - ph * 0.5;

    round_rect(cr, px, py, pw, ph, 7.5);
    cr.set_source_rgba(color.0, color.1, color.2, if dark { 0.22 } else { 0.14 });
    let _ = cr.fill_preserve();
    cr.set_source_rgba(color.0, color.1, color.2, 0.52);
    cr.set_line_width(0.8);
    let _ = cr.stroke();

    let text_c = if dark {
        blend_rgb(color, (1.0, 1.0, 1.0), 0.35)
    } else {
        blend_rgb(color, (0.0, 0.0, 0.0), 0.22)
    };
    cr.set_source_rgba(text_c.0, text_c.1, text_c.2, 0.96);
    cr.move_to(px + 5.0, center_y + sz * 0.35);
    let _ = cr.show_text(text);
}

#[allow(clippy::too_many_arguments)]
fn draw_progress_bar(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    frac: f64,
    color: (f64, f64, f64),
    track_bg: (f64, f64, f64, f64),
) {
    let f = frac.clamp(0.0, 1.0);
    round_rect(cr, x, y, w, h, h * 0.5);
    cr.set_source_rgba(track_bg.0, track_bg.1, track_bg.2, track_bg.3);
    let _ = cr.fill();
    if f > 0.005 {
        round_rect(cr, x, y, (w * f).max(h), h, h * 0.5);
        cr.set_source_rgba(color.0, color.1, color.2, 0.92);
        let _ = cr.fill();
    }
}

#[allow(clippy::too_many_arguments)]
fn draw_fan_card(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    title: &str,
    rpm: u32,
    detail: &str,
    badge_text: &str,
    badge_color: (f64, f64, f64),
    accent: (f64, f64, f64),
    bg: (f64, f64, f64, f64),
    track_bg: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
    text_sub: (f64, f64, f64, f64),
    dark: bool,
) {
    draw_card_frame(cr, x, y, w, h, accent, bg);

    let tx = x + 12.0;
    let right_x = x + w - 10.0;
    let inner_w = w - 22.0;

    draw_left_label_fit(
        cr,
        tx,
        y + 19.0,
        title,
        11.2,
        inner_w - 64.0,
        cairo::FontWeight::Bold,
        text_sub,
    );
    draw_pill(cr, right_x, y + 15.5, badge_text, badge_color, 64.0, dark);

    let rpm_str = format!("{rpm} RPM");
    let frac = (f64::from(rpm) / f64::from(FAN_RPM_MAX)).clamp(0.0, 1.0);
    let pct_str = format!("{}%", (frac * 100.0).round() as u32);

    draw_left_label_fit(
        cr,
        tx,
        y + 44.5,
        &rpm_str,
        19.0,
        inner_w - 42.0,
        cairo::FontWeight::Bold,
        text_main,
    );
    draw_right_label_fit(
        cr,
        right_x,
        y + 43.5,
        &pct_str,
        12.0,
        40.0,
        cairo::FontWeight::Bold,
        (accent.0, accent.1, accent.2, 0.96),
    );

    draw_progress_bar(cr, tx, y + 51.5, inner_w, 4.0, frac, accent, track_bg);

    draw_left_label_fit(
        cr,
        tx,
        y + 70.5,
        detail,
        10.2,
        inner_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.88),
    );
}

#[allow(clippy::too_many_arguments)]
fn draw_compute_hero_card(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    d: &ComputeCardData<'_>,
    bg: (f64, f64, f64, f64),
    divider_c: (f64, f64, f64, f64),
    track_bg: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
    text_sub: (f64, f64, f64, f64),
    dark: bool,
) {
    draw_card_frame(cr, x, y, w, h, d.die_temp_color, bg);

    let tx = x + 12.0;
    let right_x = x + w - 10.0;
    let inner_w = w - 22.0;

    // Header row: Component title + secondary context pill (CPL limit on CPU / Active-Asleep on GPU)
    draw_left_label_fit(
        cr,
        tx,
        y + 20.0,
        d.title,
        12.4,
        88.0,
        cairo::FontWeight::Bold,
        text_main,
    );
    draw_pill(
        cr,
        right_x,
        y + 16.0,
        d.badge_text,
        d.badge_color,
        96.0,
        dark,
    );

    // Tier 1 (Highest priority): Die Temperature (left, 22 px) + Live Power Draw (right, 16.5 px)
    let temp_text_c = if dark {
        blend_rgb(d.die_temp_color, (1.0, 1.0, 1.0), 0.16)
    } else {
        blend_rgb(d.die_temp_color, (0.0, 0.0, 0.0), 0.16)
    };
    draw_left_label_fit(
        cr,
        tx,
        y + 52.0,
        d.die_temp_str,
        21.5,
        108.0,
        cairo::FontWeight::Bold,
        (temp_text_c.0, temp_text_c.1, temp_text_c.2, 0.98),
    );
    draw_right_label_fit(
        cr,
        right_x,
        y + 50.0,
        d.power_str,
        16.2,
        78.0,
        cairo::FontWeight::Bold,
        text_main,
    );

    // Tier 1 sub-captions
    draw_left_label_fit(
        cr,
        tx,
        y + 66.0,
        d.die_caption,
        9.4,
        106.0,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.84),
    );
    draw_right_label_fit(
        cr,
        right_x,
        y + 66.0,
        d.power_caption,
        9.4,
        80.0,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.84),
    );

    // Hairline divider
    cr.new_path();
    cr.set_source_rgba(divider_c.0, divider_c.1, divider_c.2, divider_c.3);
    cr.set_line_width(1.0);
    cr.move_to(tx, y + 75.0);
    cr.line_to(right_x, y + 75.0);
    let _ = cr.stroke();

    // Tier 2 (Secondary priority): 2-column Usage/Load + Clock speed
    let col2_x = tx + inner_w * 0.48 + 4.0;
    let col1_w = inner_w * 0.46;
    let col2_w = right_x - col2_x;

    // Left sub-col: Usage / Load + progress bar
    draw_left_label_fit(
        cr,
        tx,
        y + 89.5,
        d.load_label,
        9.5,
        col1_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.85),
    );
    let load_str = d
        .load_pct
        .map(|p| format!("{:.0}%", p.clamp(0.0, 100.0)))
        .unwrap_or_else(|| "—".to_string());
    draw_left_label_fit(
        cr,
        tx,
        y + 108.5,
        &load_str,
        14.2,
        col1_w,
        cairo::FontWeight::Bold,
        text_main,
    );
    let load_frac = d.load_pct.unwrap_or(0.0) / 100.0;
    let load_c = d.load_pct.map(usage_rgb).unwrap_or((0.48, 0.53, 0.62));
    draw_progress_bar(
        cr,
        tx,
        y + 115.0,
        col1_w - 4.0,
        3.8,
        load_frac,
        load_c,
        track_bg,
    );

    // Subtle vertical divider between Tier 2 columns
    cr.new_path();
    cr.set_source_rgba(divider_c.0, divider_c.1, divider_c.2, divider_c.3);
    cr.set_line_width(1.0);
    cr.move_to(col2_x - 6.0, y + 81.0);
    cr.line_to(col2_x - 6.0, y + 123.0);
    let _ = cr.stroke();

    // Right sub-col: Clock speed (+ optional peak note)
    draw_left_label_fit(
        cr,
        col2_x,
        y + 89.5,
        d.clock_label,
        9.5,
        col2_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.85),
    );
    draw_left_label_fit(
        cr,
        col2_x,
        y + 108.5,
        d.clock_str,
        14.0,
        col2_w,
        cairo::FontWeight::Bold,
        text_main,
    );
    if let Some(sub) = d.clock_sub {
        draw_left_label_fit(
            cr,
            col2_x,
            y + 121.5,
            sub,
            9.0,
            col2_w,
            cairo::FontWeight::Normal,
            (text_sub.0, text_sub.1, text_sub.2, 0.78),
        );
    }

    // Tier 3 (Footer): Board / VRM thermistor (CPUS / GPUS)
    cr.new_path();
    cr.set_source_rgba(divider_c.0, divider_c.1, divider_c.2, divider_c.3);
    cr.set_line_width(1.0);
    cr.move_to(tx, y + 129.0);
    cr.line_to(right_x, y + 129.0);
    let _ = cr.stroke();

    cr.new_path();
    cr.arc(tx + 3.5, y + 141.5, 3.0, 0.0, 2.0 * PI);
    cr.set_source_rgba(d.board_color.0, d.board_color.1, d.board_color.2, 0.95);
    let _ = cr.fill();

    draw_left_label_fit(
        cr,
        tx + 11.0,
        y + 145.0,
        d.board_label,
        10.2,
        inner_w - 66.0,
        cairo::FontWeight::Normal,
        text_sub,
    );
    draw_right_label_fit(
        cr,
        right_x,
        y + 145.0,
        d.board_temp_str,
        11.2,
        58.0,
        cairo::FontWeight::Bold,
        text_main,
    );
}

#[allow(clippy::too_many_arguments)]
fn draw_dual_metric_card(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    title: &str,
    accent: (f64, f64, f64),
    left_label: &str,
    left_val: &str,
    left_sub: &str,
    left_color: (f64, f64, f64),
    right_label: &str,
    right_val: &str,
    right_sub: &str,
    right_color: (f64, f64, f64),
    bg: (f64, f64, f64, f64),
    divider_c: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
    text_sub: (f64, f64, f64, f64),
) {
    draw_card_frame(cr, x, y, w, h, accent, bg);

    let tx = x + 12.0;
    let right_x = x + w - 10.0;
    let inner_w = w - 22.0;

    draw_left_label_fit(
        cr,
        tx,
        y + 18.5,
        title,
        11.0,
        inner_w,
        cairo::FontWeight::Bold,
        text_sub,
    );

    let col2_x = tx + inner_w * 0.52 + 4.0;
    let col1_w = inner_w * 0.50;
    let col2_w = right_x - col2_x;
    let body_y = y + 34.0;
    let val_y = y + (h - 24.0).max(54.0);
    let sub_y = y + h - 9.5;

    // Left column (higher priority)
    cr.new_path();
    cr.arc(tx + 3.0, body_y - 3.0, 2.7, 0.0, 2.0 * PI);
    cr.set_source_rgba(left_color.0, left_color.1, left_color.2, 0.95);
    let _ = cr.fill();
    draw_left_label_fit(
        cr,
        tx + 9.0,
        body_y,
        left_label,
        9.6,
        col1_w - 10.0,
        cairo::FontWeight::Normal,
        text_sub,
    );
    draw_left_label_fit(
        cr,
        tx,
        val_y,
        left_val,
        15.6,
        col1_w - 2.0,
        cairo::FontWeight::Bold,
        text_main,
    );
    draw_left_label_fit(
        cr,
        tx,
        sub_y,
        left_sub,
        9.2,
        col1_w - 2.0,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.80),
    );

    // Center divider
    cr.new_path();
    cr.set_source_rgba(divider_c.0, divider_c.1, divider_c.2, divider_c.3);
    cr.set_line_width(1.0);
    cr.move_to(col2_x - 6.0, y + 26.0);
    cr.line_to(col2_x - 6.0, y + h - 8.0);
    let _ = cr.stroke();

    // Right column (secondary)
    cr.new_path();
    cr.arc(col2_x + 3.0, body_y - 3.0, 2.7, 0.0, 2.0 * PI);
    cr.set_source_rgba(right_color.0, right_color.1, right_color.2, 0.95);
    let _ = cr.fill();
    draw_left_label_fit(
        cr,
        col2_x + 9.0,
        body_y,
        right_label,
        9.6,
        col2_w - 9.0,
        cairo::FontWeight::Normal,
        text_sub,
    );
    draw_left_label_fit(
        cr,
        col2_x,
        val_y,
        right_val,
        14.6,
        col2_w,
        cairo::FontWeight::Bold,
        text_main,
    );
    draw_left_label_fit(
        cr,
        col2_x,
        sub_y,
        right_sub,
        9.2,
        col2_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.80),
    );
}

#[allow(clippy::too_many_arguments)]
fn draw_memory_card(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    title: &str,
    dimms: &[f64],
    accent: (f64, f64, f64),
    bg: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
    text_sub: (f64, f64, f64, f64),
    dark: bool,
) {
    draw_card_frame(cr, x, y, w, h, accent, bg);

    let tx = x + 12.0;
    let right_x = x + w - 10.0;
    let inner_w = w - 22.0;

    draw_left_label_fit(
        cr,
        tx,
        y + 19.0,
        title,
        11.2,
        inner_w - 60.0,
        cairo::FontWeight::Bold,
        text_sub,
    );
    draw_pill(
        cr,
        right_x,
        y + 15.5,
        "SO-DIMM",
        (0.48, 0.55, 0.64),
        60.0,
        dark,
    );

    let max_t = dimms.iter().copied().reduce(f64::max);
    let primary_str = fmt_temp(max_t);
    draw_left_label_fit(
        cr,
        tx,
        y + 49.0,
        &primary_str,
        18.4,
        inner_w - 50.0,
        cairo::FontWeight::Bold,
        text_main,
    );
    if dimms.len() >= 2 {
        draw_right_label_fit(
            cr,
            right_x,
            y + 48.0,
            &tr("Max"),
            10.2,
            46.0,
            cairo::FontWeight::Normal,
            text_sub,
        );
    }

    let detail = if dimms.len() >= 2 {
        format!("DIMM 1: {:.1} °C  ·  DIMM 2: {:.1} °C", dimms[0], dimms[1])
    } else if dimms.len() == 1 {
        format!("DIMM 1: {:.1} °C", dimms[0])
    } else {
        tr("No thermal sensor")
    };
    draw_left_label_fit(
        cr,
        tx,
        y + 71.0,
        &detail,
        10.0,
        inner_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.86),
    );
}

#[allow(clippy::too_many_arguments)]
fn draw_power_battery_card(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    title: &str,
    ac_badge: &str,
    ac_color: (f64, f64, f64),
    bat: &crate::sys_telemetry::BatterySysMetrics,
    t_rtmp: Option<f64>,
    rtmp_c: (f64, f64, f64),
    bg: (f64, f64, f64, f64),
    divider_c: (f64, f64, f64, f64),
    track_bg: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
    text_sub: (f64, f64, f64, f64),
    dark: bool,
) {
    draw_card_frame(cr, x, y, w, h, rtmp_c, bg);

    let tx = x + 12.0;
    let right_x = x + w - 10.0;
    let inner_w = w - 22.0;

    draw_left_label_fit(
        cr,
        tx,
        y + 19.0,
        title,
        11.0,
        inner_w - 58.0,
        cairo::FontWeight::Bold,
        text_sub,
    );
    draw_pill(cr, right_x, y + 15.5, ac_badge, ac_color, 58.0, dark);

    let col2_x = tx + inner_w * 0.53 + 4.0;
    let col1_w = inner_w * 0.51;
    let col2_w = right_x - col2_x;

    // Left column: Battery capacity + mini bar + live watts/voltage/status
    let cap_str = bat
        .capacity_pct
        .map(|c| format!("{c}%"))
        .unwrap_or_else(|| "—".to_string());
    draw_left_label_fit(
        cr,
        tx,
        y + 46.5,
        &cap_str,
        17.5,
        col1_w,
        cairo::FontWeight::Bold,
        text_main,
    );
    let bat_frac = f64::from(bat.capacity_pct.unwrap_or(0)) / 100.0;
    draw_progress_bar(
        cr,
        tx,
        y + 53.0,
        col1_w - 4.0,
        3.8,
        bat_frac,
        ac_color,
        track_bg,
    );

    let status_lbl = localized_battery_status(bat.status.as_deref());
    let bat_footer = match (bat.power_watts, bat.voltage_v) {
        (Some(w), _) if w >= 0.2 => format!("{status_lbl} · {w:.1} W"),
        (_, Some(v)) => format!("{status_lbl} · {v:.1} V"),
        _ => status_lbl,
    };
    draw_left_label_fit(
        cr,
        tx,
        y + 79.0,
        &bat_footer,
        9.4,
        col1_w + 2.0,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.85),
    );

    // Divider
    cr.new_path();
    cr.set_source_rgba(divider_c.0, divider_c.1, divider_c.2, divider_c.3);
    cr.set_line_width(1.0);
    cr.move_to(col2_x - 6.0, y + 27.0);
    cr.line_to(col2_x - 6.0, y + h - 8.0);
    let _ = cr.stroke();

    // Right column: Charger IC thermistor (RTMP)
    cr.new_path();
    cr.arc(col2_x + 3.0, y + 34.0, 2.7, 0.0, 2.0 * PI);
    cr.set_source_rgba(rtmp_c.0, rtmp_c.1, rtmp_c.2, 0.95);
    let _ = cr.fill();
    draw_left_label_fit(
        cr,
        col2_x + 9.0,
        y + 37.0,
        &tr("Charger"),
        9.6,
        col2_w - 9.0,
        cairo::FontWeight::Normal,
        text_sub,
    );
    draw_left_label_fit(
        cr,
        col2_x,
        y + 62.0,
        &fmt_temp(t_rtmp),
        14.8,
        col2_w,
        cairo::FontWeight::Bold,
        text_main,
    );
    draw_left_label_fit(
        cr,
        col2_x,
        y + 79.0,
        "RTMP",
        9.2,
        col2_w,
        cairo::FontWeight::Normal,
        (text_sub.0, text_sub.1, text_sub.2, 0.80),
    );
}

// =============================================================================
// SHROUDS, AIRFLOW, BLOWER, LEADER & TEXT HELPERS
// =============================================================================

/// Draws the centrifugal blower scroll shroud and internal guided airflow paths from the
/// cool side intake grille around the impeller into the warm rear exhaust fin stack.
/// Coordinates mirror around `x = 470.0` in local chassis space.
#[allow(clippy::too_many_arguments)]
fn draw_fan_shroud(
    cr: &cairo::Context,
    is_left: bool,
    shroud_bg: (f64, f64, f64, f64),
    stroke: (f64, f64, f64, f64),
    inner_stroke: (f64, f64, f64, f64),
    rpm: f64,
    flow_phase: f64,
    cool_c: (f64, f64, f64),
    exhaust_c: (f64, f64, f64),
    animate: bool,
    dark: bool,
) {
    let mx = |x: f64| if is_left { x } else { 940.0 - x };
    let frac = (rpm / f64::from(FAN_RPM_MAX)).clamp(0.0, 1.0);

    cr.new_path();
    cr.move_to(mx(350.0), 74.0);
    cr.line_to(mx(256.0), 74.0);
    cr.line_to(mx(252.0), 82.0);
    cr.line_to(mx(252.0), 166.0);
    cr.curve_to(mx(266.0), 180.0, mx(290.0), 184.0, mx(314.0), 180.0);
    cr.curve_to(mx(346.0), 174.0, mx(352.0), 134.0, mx(350.0), 74.0);
    cr.close_path();

    cr.set_source_rgba(shroud_bg.0, shroud_bg.1, shroud_bg.2, shroud_bg.3);
    let _ = cr.fill_preserve();

    if rpm > 20.0 {
        let a = (if dark { 0.08 } else { 0.06 }) + 0.14 * frac;
        let grad = cairo::LinearGradient::new(mx(252.0), 148.0, mx(320.0), 74.0);
        grad.add_color_stop_rgba(0.0, cool_c.0, cool_c.1, cool_c.2, a);
        grad.add_color_stop_rgba(1.0, exhaust_c.0, exhaust_c.1, exhaust_c.2, a);
        let _ = cr.set_source(&grad);
        let _ = cr.fill_preserve();
    }

    cr.set_source_rgba(stroke.0, stroke.1, stroke.2, 0.92);
    cr.set_line_width(1.5);
    let _ = cr.stroke();

    cr.set_source_rgba(inner_stroke.0, inner_stroke.1, inner_stroke.2, 0.85);
    cr.set_line_width(1.2);
    cr.move_to(mx(252.0), 102.0);
    cr.curve_to(mx(264.0), 100.0, mx(272.0), 92.0, mx(276.0), 74.0);
    let _ = cr.stroke();

    if rpm < 30.0 {
        return;
    }

    let phase = if animate { flow_phase } else { 0.35 };
    let base_alpha = 0.30 + 0.58 * frac;
    let track_lw = 1.4 + 2.4 * frac;

    let intake_paths: [[(f64, f64); 3]; 2] = [
        [(mx(253.0), 120.0), (mx(262.0), 122.0), (mx(272.0), 128.0)],
        [(mx(253.0), 152.0), (mx(264.0), 154.0), (mx(276.0), 152.0)],
    ];
    let rear_paths: [[(f64, f64); 3]; 2] = [
        [(mx(334.0), 124.0), (mx(340.0), 98.0), (mx(328.0), 75.0)],
        [(mx(304.0), 105.0), (mx(296.0), 90.0), (mx(286.0), 75.0)],
    ];

    cr.set_line_cap(cairo::LineCap::Round);
    for pts in &intake_paths {
        cr.set_source_rgba(cool_c.0, cool_c.1, cool_c.2, base_alpha * 0.40);
        cr.set_line_width(track_lw);
        cr.move_to(pts[0].0, pts[0].1);
        cr.curve_to(pts[1].0, pts[1].1, pts[1].0, pts[1].1, pts[2].0, pts[2].1);
        let _ = cr.stroke();

        let t = phase;
        let (px, py) = quad_point(pts[0], pts[1], pts[2], t);
        let (tx, ty) = quad_tangent(pts[0], pts[1], pts[2], t);
        let fade = (t * PI).sin().max(0.0);
        draw_airflow_arrow(
            cr,
            px,
            py,
            ty.atan2(tx),
            3.2 + 2.6 * frac,
            cool_c,
            base_alpha * fade,
            1.2 + 1.1 * frac,
        );
    }

    for pts in &rear_paths {
        let grad = cairo::LinearGradient::new(pts[0].0, pts[0].1, pts[2].0, pts[2].1);
        let mid_c = blend_rgb(cool_c, exhaust_c, 0.55);
        grad.add_color_stop_rgba(0.0, mid_c.0, mid_c.1, mid_c.2, base_alpha * 0.35);
        grad.add_color_stop_rgba(
            1.0,
            exhaust_c.0,
            exhaust_c.1,
            exhaust_c.2,
            base_alpha * 0.55,
        );
        let _ = cr.set_source(&grad);
        cr.set_line_width(track_lw);
        cr.move_to(pts[0].0, pts[0].1);
        cr.curve_to(pts[1].0, pts[1].1, pts[1].0, pts[1].1, pts[2].0, pts[2].1);
        let _ = cr.stroke();

        for k in 0..2 {
            let t = (phase + k as f64 * 0.5).rem_euclid(1.0);
            let (px, py) = quad_point(pts[0], pts[1], pts[2], t);
            let (tx, ty) = quad_tangent(pts[0], pts[1], pts[2], t);
            let fade = (t * PI).sin().max(0.0);
            let c = blend_rgb(mid_c, exhaust_c, t);
            draw_airflow_arrow(
                cr,
                px,
                py,
                ty.atan2(tx),
                3.4 + 2.8 * frac,
                c,
                base_alpha * fade,
                1.3 + 1.2 * frac,
            );
        }
    }
}

/// Draws external animated airflow streams:
/// - Cool blue intake streams flowing INWARD from the side edges into the side grilles.
/// - Warm/hot exhaust streams flowing UPWARD out of the rear fin stacks.
fn draw_airflow_streams(
    cr: &cairo::Context,
    is_left: bool,
    rpm: f64,
    flow_phase: f64,
    cool_c: (f64, f64, f64),
    exhaust_c: (f64, f64, f64),
    animate: bool,
) {
    if rpm < 30.0 {
        return;
    }
    let mx = |x: f64| if is_left { x } else { 940.0 - x };
    let frac = (rpm / f64::from(FAN_RPM_MAX)).clamp(0.0, 1.0);
    let phase = if animate { flow_phase } else { 0.42 };
    let alpha_max = 0.36 + 0.60 * frac;

    cr.set_line_cap(cairo::LineCap::Round);

    // 1. SIDE COOL INTAKE: flows INWARD from outer gutter into the side intake grille
    let intake_len = 16.0 + 16.0 * frac; // stays cleanly inside the 38 px gutter
    let in_dir = if is_left { 1.0 } else { -1.0 };
    let in_ang = if is_left { 0.0 } else { PI };
    let x_end = mx(236.0);
    let x_start = x_end - in_dir * intake_len;

    for (idx, &ly) in [116.0, 134.0, 152.0].iter().enumerate() {
        let grad = cairo::LinearGradient::new(x_start, ly, x_end, ly);
        grad.add_color_stop_rgba(0.0, cool_c.0, cool_c.1, cool_c.2, 0.0);
        grad.add_color_stop_rgba(1.0, cool_c.0, cool_c.1, cool_c.2, alpha_max * 0.52);
        let _ = cr.set_source(&grad);
        cr.set_line_width(1.8 + 4.4 * frac);
        cr.move_to(x_start, ly);
        cr.line_to(x_end, ly);
        let _ = cr.stroke();

        let lane_off = idx as f64 * 0.22;
        for k in 0..2 {
            let t = (phase + lane_off + k as f64 * 0.5).rem_euclid(1.0);
            let px = x_start + in_dir * (2.0 + t * (intake_len - 4.0));
            let fade = (t * 4.0).min(1.0) * ((1.0 - t) * 4.0).min(1.0);
            draw_airflow_arrow(
                cr,
                px,
                ly,
                in_ang,
                3.2 + 3.8 * frac,
                cool_c,
                alpha_max * fade,
                1.3 + 2.0 * frac,
            );
        }
    }

    // 2. REAR HOT EXHAUST: flows UPWARD / OUTWARD from rear fin stack above top edge
    let plume_len = 18.0 + 28.0 * frac;
    for (idx, &lx) in [272.0, 304.0, 336.0].iter().enumerate() {
        let x = mx(lx);
        let y0 = 56.0;
        let y1 = y0 - plume_len;

        let grad = cairo::LinearGradient::new(x, y0, x, y1);
        grad.add_color_stop_rgba(0.0, exhaust_c.0, exhaust_c.1, exhaust_c.2, alpha_max * 0.62);
        grad.add_color_stop_rgba(1.0, exhaust_c.0, exhaust_c.1, exhaust_c.2, 0.0);
        let _ = cr.set_source(&grad);
        cr.set_line_width(2.2 + 5.2 * frac);
        cr.move_to(x, y0);
        cr.line_to(x, y1);
        let _ = cr.stroke();

        let lane_off = idx as f64 * 0.17;
        for k in 0..2 {
            let t = (phase + lane_off + k as f64 * 0.5).rem_euclid(1.0);
            let py = y0 - 3.0 - t * (plume_len - 5.0);
            let fade = (1.0 - t).powf(0.75) * (t * 5.0).min(1.0);
            draw_airflow_arrow(
                cr,
                x,
                py,
                -PI / 2.0,
                3.6 + 4.4 * frac,
                exhaust_c,
                alpha_max * fade,
                1.4 + 2.2 * frac,
            );
        }
    }
}

fn quad_point(p0: (f64, f64), p1: (f64, f64), p2: (f64, f64), t: f64) -> (f64, f64) {
    let u = 1.0 - t;
    (
        u * u * p0.0 + 2.0 * u * t * p1.0 + t * t * p2.0,
        u * u * p0.1 + 2.0 * u * t * p1.1 + t * t * p2.1,
    )
}

fn quad_tangent(p0: (f64, f64), p1: (f64, f64), p2: (f64, f64), t: f64) -> (f64, f64) {
    let u = 1.0 - t;
    (
        2.0 * u * (p1.0 - p0.0) + 2.0 * t * (p2.0 - p1.0),
        2.0 * u * (p1.1 - p0.1) + 2.0 * t * (p2.1 - p1.1),
    )
}

#[allow(clippy::too_many_arguments)]
fn draw_airflow_arrow(
    cr: &cairo::Context,
    x: f64,
    y: f64,
    angle: f64,
    half_span: f64,
    color: (f64, f64, f64),
    alpha: f64,
    line_width: f64,
) {
    if alpha <= 0.02 {
        return;
    }
    let _ = cr.save();
    cr.translate(x, y);
    cr.rotate(angle);
    cr.set_source_rgba(color.0, color.1, color.2, alpha.clamp(0.0, 1.0));
    cr.set_line_width(line_width);
    cr.set_line_cap(cairo::LineCap::Round);
    cr.set_line_join(cairo::LineJoin::Round);
    cr.new_path();
    cr.move_to(-half_span * 0.72, -half_span * 0.85);
    cr.line_to(half_span * 0.42, 0.0);
    cr.line_to(-half_span * 0.72, half_span * 0.85);
    let _ = cr.stroke();
    let _ = cr.restore();
}

#[allow(clippy::too_many_arguments)]
fn draw_blower(
    cr: &cairo::Context,
    cx: f64,
    cy: f64,
    r: f64,
    rpm: u32,
    anim_rpm: f64,
    phase: f64,
    clockwise: bool,
    label: &str,
    bg: (f64, f64, f64, f64),
    stroke: (f64, f64, f64, f64),
    text_main: (f64, f64, f64, f64),
) {
    let frac = (anim_rpm / f64::from(FAN_RPM_MAX)).clamp(0.0, 1.0);
    let accent = fan_rgb(rpm);

    cr.new_path();
    cr.arc(cx, cy, r, 0.0, 2.0 * PI);
    cr.set_source_rgba(bg.0, bg.1, bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(stroke.0, stroke.1, stroke.2, 0.95);
    cr.set_line_width(1.5);
    let _ = cr.stroke();

    cr.new_path();
    cr.arc(cx, cy, r - 7.0, 0.0, 2.0 * PI);
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.08 + 0.16 * frac);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(stroke.0, stroke.1, stroke.2, 0.55);
    cr.set_line_width(0.9);
    let _ = cr.stroke();

    cr.new_path();
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.48 + 0.46 * frac);
    cr.set_line_width(1.6);
    let blade_count = 9;
    let curve_sign = if clockwise { -1.0 } else { 1.0 };
    for i in 0..blade_count {
        let a = phase + (i as f64) * (2.0 * PI / blade_count as f64);
        let r0 = 12.0;
        let r1 = r - 8.5;
        let x0 = cx + r0 * a.cos();
        let y0 = cy + r0 * a.sin();
        let xm = cx + ((r0 + r1) * 0.52) * (a + curve_sign * 0.20).cos();
        let ym = cy + ((r0 + r1) * 0.52) * (a + curve_sign * 0.20).sin();
        let x1 = cx + r1 * (a + curve_sign * 0.34).cos();
        let y1 = cy + r1 * (a + curve_sign * 0.34).sin();
        cr.move_to(x0, y0);
        cr.curve_to(xm, ym, xm, ym, x1, y1);
    }
    let _ = cr.stroke();

    if frac > 0.01 {
        cr.new_path();
        cr.arc(cx, cy, r - 2.8, -PI / 2.0, -PI / 2.0 + frac * 2.0 * PI);
        cr.set_source_rgba(accent.0, accent.1, accent.2, 0.92);
        cr.set_line_width(3.2);
        let _ = cr.stroke();
    }

    cr.new_path();
    cr.arc(cx, cy, 13.0, 0.0, 2.0 * PI);
    cr.set_source_rgba(bg.0, bg.1, bg.2, 1.0);
    let _ = cr.fill_preserve();
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.9);
    cr.set_line_width(1.3);
    let _ = cr.stroke();

    draw_centered_label_fit(cr, cx, cy + 3.0, label, 7.8, 24.0, text_main);
}

fn draw_routed_leader(cr: &cairo::Context, points: &[(f64, f64)], accent: (f64, f64, f64)) {
    let Some(&(sx, sy)) = points.first() else {
        return;
    };
    let Some(&(tx, ty)) = points.last() else {
        return;
    };

    cr.new_path();
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.82);
    cr.set_line_width(1.5);
    cr.set_line_cap(cairo::LineCap::Round);
    cr.set_line_join(cairo::LineJoin::Round);
    cr.move_to(sx, sy);
    for &(px, py) in &points[1..] {
        cr.line_to(px, py);
    }
    let _ = cr.stroke();

    cr.new_path();
    cr.arc(tx, ty, 3.2, 0.0, 2.0 * PI);
    cr.set_source_rgba(accent.0, accent.1, accent.2, 1.0);
    let _ = cr.fill();

    cr.new_path();
    cr.arc(tx, ty, 5.6, 0.0, 2.0 * PI);
    cr.set_source_rgba(accent.0, accent.1, accent.2, 0.26);
    let _ = cr.fill();
}

#[allow(clippy::too_many_arguments)]
fn draw_left_label_fit(
    cr: &cairo::Context,
    x: f64,
    baseline_y: f64,
    text: &str,
    size: f64,
    max_width: f64,
    weight: cairo::FontWeight,
    color: (f64, f64, f64, f64),
) {
    cr.select_font_face("Sans", cairo::FontSlant::Normal, weight);
    let mut sz = size;
    cr.set_font_size(sz);
    if let Ok(ext) = cr.text_extents(text)
        && ext.width() > max_width
        && ext.width() > 0.0
    {
        sz = (size * (max_width / ext.width())).max(7.2);
        cr.set_font_size(sz);
    }
    cr.set_source_rgba(color.0, color.1, color.2, color.3);
    cr.move_to(x, baseline_y);
    let _ = cr.show_text(text);
}

#[allow(clippy::too_many_arguments)]
fn draw_right_label_fit(
    cr: &cairo::Context,
    right_x: f64,
    baseline_y: f64,
    text: &str,
    size: f64,
    max_width: f64,
    weight: cairo::FontWeight,
    color: (f64, f64, f64, f64),
) {
    cr.select_font_face("Sans", cairo::FontSlant::Normal, weight);
    let mut sz = size;
    cr.set_font_size(sz);
    let mut w = cr.text_extents(text).map(|e| e.width()).unwrap_or(0.0);
    if w > max_width && w > 0.0 {
        sz = (size * (max_width / w)).max(7.2);
        cr.set_font_size(sz);
        w = cr.text_extents(text).map(|e| e.width()).unwrap_or(0.0);
    }
    cr.set_source_rgba(color.0, color.1, color.2, color.3);
    cr.move_to(right_x - w, baseline_y);
    let _ = cr.show_text(text);
}

fn draw_centered_label_fit(
    cr: &cairo::Context,
    cx: f64,
    baseline_y: f64,
    text: &str,
    size: f64,
    max_width: f64,
    color: (f64, f64, f64, f64),
) {
    cr.select_font_face("Sans", cairo::FontSlant::Normal, cairo::FontWeight::Bold);
    let mut sz = size;
    cr.set_font_size(sz);
    if let Ok(ext) = cr.text_extents(text)
        && ext.width() > max_width
        && ext.width() > 0.0
    {
        sz = (size * (max_width / ext.width())).max(7.0);
        cr.set_font_size(sz);
    }
    let w = cr.text_extents(text).map(|e| e.width()).unwrap_or(0.0);
    cr.set_source_rgba(color.0, color.1, color.2, color.3);
    cr.move_to(cx - w * 0.5, baseline_y);
    let _ = cr.show_text(text);
}
