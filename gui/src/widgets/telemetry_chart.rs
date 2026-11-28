use std::cell::{Cell, RefCell};
use std::f64::consts::PI;
use std::rc::Rc;

use gtk4::DrawingArea;
use gtk4::cairo;
use gtk4::prelude::*;

use crate::i18n::{tr, tr_fmt};
use crate::model::{FAN_RPM_MAX, TelemetryHistory};

#[derive(Clone)]
pub struct TelemetryChart {
    area: DrawingArea,
    show_area_fill: Rc<Cell<bool>>,
    sample_interval_ms: Rc<Cell<u32>>,
}

impl TelemetryChart {
    pub fn new(history: Rc<RefCell<TelemetryHistory>>) -> Self {
        let show_area_fill = Rc::new(Cell::new(true));
        let sample_interval_ms = Rc::new(Cell::new(1000));

        let area = DrawingArea::builder()
            .hexpand(true)
            .vexpand(false)
            .content_height(210)
            .build();
        area.set_size_request(280, 190);
        area.add_css_class("card");

        let fill_c = Rc::clone(&show_area_fill);
        let int_c = Rc::clone(&sample_interval_ms);
        area.set_draw_func(move |w, cr, width, height| {
            let fg = w.color();
            let hist = history.borrow();
            draw_chart(
                cr,
                width as f64,
                height as f64,
                fg,
                &hist,
                fill_c.get(),
                int_c.get(),
            );
        });

        Self {
            area,
            show_area_fill,
            sample_interval_ms,
        }
    }

    pub fn widget(&self) -> &DrawingArea {
        &self.area
    }

    pub fn set_show_area_fill(&self, show: bool) {
        self.show_area_fill.set(show);
        self.area.queue_draw();
    }

    pub fn set_sample_interval_ms(&self, interval_ms: u32) {
        self.sample_interval_ms.set(interval_ms.max(250));
        self.area.queue_draw();
    }

    pub fn queue_draw(&self) {
        self.area.queue_draw();
    }
}

fn format_rolling_tick(secs: u64) -> String {
    let mins = secs / 60;
    let rem = secs % 60;
    if mins == 0 {
        format!("{rem}s")
    } else {
        format!("{mins}:{rem:02}")
    }
}

fn draw_chart(
    cr: &cairo::Context,
    width: f64,
    height: f64,
    fg: gtk4::gdk::RGBA,
    history: &TelemetryHistory,
    show_area_fill: bool,
    sample_interval_ms: u32,
) {
    let left = 46.0;
    let right = 56.0;
    let top = 28.0;
    let bottom = 26.0;
    let plot_w = (width - left - right).max(1.0);
    let plot_h = (height - top - bottom).max(1.0);

    let r = fg.red() as f64;
    let g = fg.green() as f64;
    let b = fg.blue() as f64;
    let dark = (r + g + b) / 3.0 > 0.5;

    let cap = history.capacity().max(2);
    let samples = history.samples();
    let latest_seq = history.latest_seq();

    // Subtle plot backdrop
    cr.set_source_rgba(r, g, b, if dark { 0.03 } else { 0.025 });
    cr.rectangle(left, top, plot_w, plot_h);
    let _ = cr.fill();

    // Horizontal gridlines & left (°C) / right (RPM) axis labels
    cr.select_font_face("Sans", cairo::FontSlant::Normal, cairo::FontWeight::Normal);
    cr.set_font_size(10.0);
    for i in 0..=4 {
        let frac = i as f64 / 4.0;
        let y = top + plot_h * (1.0 - frac);

        cr.set_source_rgba(r, g, b, if i == 0 { 0.22 } else { 0.10 });
        cr.set_line_width(1.0);
        cr.move_to(left, y);
        cr.line_to(left + plot_w, y);
        let _ = cr.stroke();

        let temp_val = 20.0 + frac * 80.0;
        let rpm_val = (frac * FAN_RPM_MAX as f64).round() as u32;
        cr.set_source_rgba(r, g, b, 0.72);
        let t_lbl = format!("{temp_val:.0}°");
        if let Ok(ext) = cr.text_extents(&t_lbl) {
            cr.move_to(left - ext.width() - 7.0, y + 3.5);
            let _ = cr.show_text(&t_lbl);
        }
        cr.move_to(left + plot_w + 7.0, y + 3.5);
        let _ = cr.show_text(&format!("{rpm_val}"));
    }

    // Rolling vertical gridlines & horizontal time axis labels scaled to actual seconds
    let span = (cap - 1) as f64;
    let step_sec = f64::from(sample_interval_ms.max(250)) / 1000.0;
    let total_sec = span * step_sec;
    let tick_sec: i64 = if total_sec <= 35.0 {
        5
    } else if total_sec <= 90.0 {
        10
    } else if total_sec <= 180.0 {
        30
    } else {
        60
    };
    let right_sec = latest_seq.map(|s| s as f64 * step_sec).unwrap_or(total_sec);
    let left_sec = right_sec - total_sec;
    let first_tick = if left_sec <= 0.0 {
        0i64
    } else {
        ((left_sec / tick_sec as f64).ceil() as i64) * tick_sec
    };

    let mut tick = first_tick;
    while (tick as f64) <= right_sec + 1e-6 {
        let frac = (tick as f64 - left_sec) / total_sec.max(1.0);
        if (0.0..=1.0).contains(&frac) {
            let x = left + frac * plot_w;
            cr.set_source_rgba(r, g, b, 0.11);
            cr.set_line_width(1.0);
            cr.set_dash(&[3.0, 3.0], 0.0);
            cr.move_to(x, top);
            cr.line_to(x, top + plot_h);
            let _ = cr.stroke();
            cr.set_dash(&[], 0.0);

            // Small axis tick mark
            cr.set_source_rgba(r, g, b, 0.28);
            cr.move_to(x, top + plot_h);
            cr.line_to(x, top + plot_h + 4.0);
            let _ = cr.stroke();

            // Rolling timestamp label (skip if too close to pinned "Now" label on right edge)
            if x < left + plot_w - 28.0 {
                let lbl = format_rolling_tick(tick as u64);
                cr.set_source_rgba(r, g, b, 0.65);
                if let Ok(ext) = cr.text_extents(&lbl) {
                    let tx = (x - ext.width() * 0.5).clamp(left, left + plot_w - ext.width());
                    cr.move_to(tx, top + plot_h + 16.0);
                    let _ = cr.show_text(&lbl);
                }
            }
        }
        tick += tick_sec;
    }

    // Pinned "Now" marker on the right end of the horizontal axis
    let now_lbl = tr("Now");
    cr.set_source_rgba(r, g, b, 0.78);
    if let Ok(ext) = cr.text_extents(&now_lbl) {
        cr.move_to(left + plot_w - ext.width(), top + plot_h + 16.0);
        let _ = cr.show_text(&now_lbl);
    }

    // Plot border
    cr.set_source_rgba(r, g, b, 0.18);
    cr.set_line_width(1.0);
    cr.rectangle(left, top, plot_w, plot_h);
    let _ = cr.stroke();

    // Top legend with live readouts
    let last = samples.back();
    let cpu_lbl = last
        .and_then(|s| s.cpu_c)
        .map(|v| format!("CPU {v:.0}°C"))
        .unwrap_or_else(|| "CPU °C".to_string());
    let gpu_lbl = last
        .and_then(|s| s.gpu_c)
        .map(|v| format!("GPU {v:.0}°C"))
        .unwrap_or_else(|| "GPU °C".to_string());
    let f1_lbl = last
        .map(|s| tr_fmt("Fan 1 {rpm} RPM", &[("rpm", &s.fan1_rpm.to_string())]))
        .unwrap_or_else(|| tr("Fan 1 RPM"));
    let f2_lbl = last
        .map(|s| tr_fmt("Fan 2 {rpm} RPM", &[("rpm", &s.fan2_rpm.to_string())]))
        .unwrap_or_else(|| tr("Fan 2 RPM"));

    let legend: [(&str, (f64, f64, f64)); 4] = [
        (&cpu_lbl, (0.90, 0.29, 0.24)),
        (&gpu_lbl, (0.95, 0.57, 0.16)),
        (&f1_lbl, (0.21, 0.52, 0.89)),
        (&f2_lbl, (0.18, 0.72, 0.54)),
    ];
    let mut lx = left;
    cr.set_font_size(10.5);
    for (label, (lr, lg, lb)) in legend {
        cr.set_source_rgba(lr, lg, lb, 0.95);
        cr.arc(lx + 4.0, 14.0, 3.6, 0.0, 2.0 * PI);
        let _ = cr.fill();
        cr.set_source_rgba(r, g, b, 0.85);
        cr.move_to(lx + 11.0, 17.5);
        let _ = cr.show_text(label);
        let adv = cr
            .text_extents(label)
            .map(|e| e.x_advance())
            .unwrap_or(62.0);
        lx += adv + 22.0;
    }

    if samples.is_empty() {
        cr.set_source_rgba(r, g, b, 0.55);
        cr.set_font_size(12.0);
        let msg = tr("Collecting live telemetry…");
        if let Ok(ext) = cr.text_extents(&msg) {
            cr.move_to(
                left + (plot_w - ext.width()) * 0.5,
                top + plot_h * 0.5 + ext.height() * 0.5,
            );
            let _ = cr.show_text(&msg);
        }
        return;
    }

    let n = samples.len();
    let x_for = |idx: usize| -> f64 {
        let pos = cap - n + idx;
        left + (pos as f64 / span) * plot_w
    };
    let y_temp = |temp_c: f64| -> f64 {
        let clamped = temp_c.clamp(20.0, 100.0);
        top + plot_h * (1.0 - (clamped - 20.0) / 80.0)
    };
    let y_rpm = |rpm: u32| -> f64 {
        let clamped = (rpm as f64).clamp(0.0, FAN_RPM_MAX as f64);
        top + plot_h * (1.0 - clamped / FAN_RPM_MAX as f64)
    };

    // Clip series & area fills to plot frame
    let _ = cr.save();
    cr.rectangle(left, top, plot_w, plot_h);
    cr.clip();

    // Draw fan RPM series first (subtle cool area fills in background)
    let fan2_pts: Vec<(f64, f64)> = samples
        .iter()
        .enumerate()
        .map(|(i, s)| (x_for(i), y_rpm(s.fan2_rpm)))
        .collect();
    draw_filled_series(
        cr,
        &fan2_pts,
        top,
        plot_h,
        (0.18, 0.72, 0.54),
        1.6,
        if show_area_fill { 0.16 } else { 0.0 },
        dark,
    );

    let fan1_pts: Vec<(f64, f64)> = samples
        .iter()
        .enumerate()
        .map(|(i, s)| (x_for(i), y_rpm(s.fan1_rpm)))
        .collect();
    draw_filled_series(
        cr,
        &fan1_pts,
        top,
        plot_h,
        (0.21, 0.52, 0.89),
        1.8,
        if show_area_fill { 0.18 } else { 0.0 },
        dark,
    );

    // Draw GPU & CPU temperature series on top
    let gpu_pts: Vec<(f64, f64)> = samples
        .iter()
        .enumerate()
        .filter_map(|(i, s)| s.gpu_c.map(|t| (x_for(i), y_temp(t))))
        .collect();
    draw_filled_series(
        cr,
        &gpu_pts,
        top,
        plot_h,
        (0.95, 0.57, 0.16),
        2.0,
        if show_area_fill { 0.22 } else { 0.0 },
        dark,
    );

    let cpu_pts: Vec<(f64, f64)> = samples
        .iter()
        .enumerate()
        .filter_map(|(i, s)| s.cpu_c.map(|t| (x_for(i), y_temp(t))))
        .collect();
    draw_filled_series(
        cr,
        &cpu_pts,
        top,
        plot_h,
        (0.90, 0.29, 0.24),
        2.2,
        if show_area_fill { 0.26 } else { 0.0 },
        dark,
    );

    let _ = cr.restore();
}

#[allow(clippy::too_many_arguments)]
fn draw_filled_series(
    cr: &cairo::Context,
    pts: &[(f64, f64)],
    top: f64,
    plot_h: f64,
    rgb: (f64, f64, f64),
    line_width: f64,
    top_alpha: f64,
    dark: bool,
) {
    if pts.is_empty() {
        return;
    }
    let baseline = top + plot_h;
    let alpha_scale = if dark { 1.0 } else { 0.85 };

    if pts.len() >= 2 && top_alpha > 0.0 {
        // Gradient area fill below the curve
        cr.new_path();
        cr.move_to(pts[0].0, baseline);
        for &(x, y) in pts {
            cr.line_to(x, y);
        }
        cr.line_to(pts[pts.len() - 1].0, baseline);
        cr.close_path();

        let grad = cairo::LinearGradient::new(0.0, top, 0.0, baseline);
        grad.add_color_stop_rgba(0.0, rgb.0, rgb.1, rgb.2, top_alpha * alpha_scale);
        grad.add_color_stop_rgba(1.0, rgb.0, rgb.1, rgb.2, 0.015);
        let _ = cr.set_source(&grad);
        let _ = cr.fill();

        // Crisp curve stroke
        cr.new_path();
        cr.move_to(pts[0].0, pts[0].1);
        for &(x, y) in &pts[1..] {
            cr.line_to(x, y);
        }
        cr.set_source_rgba(rgb.0, rgb.1, rgb.2, 0.96);
        cr.set_line_width(line_width);
        cr.set_line_join(cairo::LineJoin::Round);
        let _ = cr.stroke();
    }

    // Live endpoint dot
    let (lx, ly) = pts[pts.len() - 1];
    cr.arc(lx, ly, 3.0, 0.0, 2.0 * PI);
    cr.set_source_rgba(rgb.0, rgb.1, rgb.2, 1.0);
    let _ = cr.fill();
}
