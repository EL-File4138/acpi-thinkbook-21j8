// SPDX-License-Identifier: GPL-2.0-only

use std::cell::{Cell, RefCell};
use std::rc::Rc;
use std::time::Duration;

use gtk4::glib;
use gtk4::prelude::*;
use gtk4::{
    Box as GtkBox, GestureClick, Label, Orientation, PositionType, PropagationPhase, Scale,
    ScrolledWindow,
};
use libadwaita as adw;
use libadwaita::prelude::*;

use crate::i18n::tr;
use crate::model::{ControllerStatus, PLATFORM_PROFILES, TelemetryHistory, profile_display_name};
use crate::prefs::UiPrefs;
use crate::sys_telemetry::SystemTelemetry;
use crate::widgets::chassis_view::ChassisView;
use crate::widgets::telemetry_chart::TelemetryChart;

fn stage_label(idx: usize) -> String {
    match idx {
        0 => tr("Low Power"),
        1 => tr("Quiet"),
        2 => tr("Balanced"),
        3 => tr("Balanced Perf"),
        4 => tr("Performance"),
        _ => tr("Balanced"),
    }
}

fn profile_to_index(profile: &str) -> Option<usize> {
    PLATFORM_PROFILES.iter().position(|&p| p == profile)
}

pub struct OverviewPage {
    root: ScrolledWindow,
    profile_scale: Scale,
    profile_status: Label,
    chassis_view: ChassisView,
    chart: TelemetryChart,
    syncing: Rc<Cell<bool>>,
    dragging: Rc<Cell<bool>>,
    live_profile: Rc<RefCell<String>>,
    pending_timer: Rc<RefCell<Option<glib::SourceId>>>,
}

impl OverviewPage {
    pub fn new(
        history: Rc<RefCell<TelemetryHistory>>,
        on_profile_select: Rc<dyn Fn(String)>,
    ) -> Self {
        let syncing = Rc::new(Cell::new(false));
        let dragging = Rc::new(Cell::new(false));
        let live_profile = Rc::new(RefCell::new(String::new()));
        let pending_timer: Rc<RefCell<Option<glib::SourceId>>> = Rc::new(RefCell::new(None));

        let content = GtkBox::new(Orientation::Vertical, 18);
        content.set_margin_top(18);
        content.set_margin_bottom(24);
        content.set_margin_start(18);
        content.set_margin_end(18);

        let clamp = adw::Clamp::builder()
            .maximum_size(1080)
            .tightening_threshold(620)
            .child(&content)
            .build();

        // 1. Performance Profile — staged 5-stop slider
        let profile_group = adw::PreferencesGroup::builder()
            .title(tr("Performance Profile"))
            .build();

        let profile_status = Label::builder()
            .label(tr("Connecting…"))
            .xalign(1.0)
            .build();
        profile_status.add_css_class("dim-label");
        profile_status.add_css_class("caption");
        profile_group.set_header_suffix(Some(&profile_status));

        let profile_scale = Scale::with_range(Orientation::Horizontal, 0.0, 4.0, 1.0);
        profile_scale.set_draw_value(false);
        profile_scale.set_round_digits(0);
        profile_scale.set_increments(1.0, 1.0);
        profile_scale.set_hexpand(true);
        profile_scale.set_margin_top(10);
        profile_scale.set_margin_bottom(10);
        profile_scale.set_margin_start(48);
        profile_scale.set_margin_end(48);
        for idx in 0..PLATFORM_PROFILES.len() {
            let lbl = stage_label(idx);
            profile_scale.add_mark(idx as f64, PositionType::Bottom, Some(&lbl));
        }

        let profile_card = GtkBox::new(Orientation::Vertical, 0);
        profile_card.add_css_class("card");
        profile_card.append(&profile_scale);
        profile_group.add(&profile_card);
        content.append(&profile_group);

        // Commit helper: fires on_profile_select only if snapped stage differs from live profile
        let commit_stage: Rc<dyn Fn(usize)> = {
            let live_p = Rc::clone(&live_profile);
            let cb = Rc::clone(&on_profile_select);
            Rc::new(move |idx: usize| {
                if let Some(&target) = PLATFORM_PROFILES.get(idx)
                    && live_p.borrow().as_str() != target
                {
                    cb(target.to_string());
                }
            })
        };

        // Pointer drag/click tracking so dragging across stops triggers only one commit on release
        let click = GestureClick::new();
        click.set_propagation_phase(PropagationPhase::Capture);
        {
            let drag = Rc::clone(&dragging);
            let timer = Rc::clone(&pending_timer);
            click.connect_pressed(move |_, _, _, _| {
                drag.set(true);
                if let Some(id) = timer.borrow_mut().take() {
                    id.remove();
                }
            });
        }
        {
            let drag = Rc::clone(&dragging);
            let scale_c = profile_scale.clone();
            let commit = Rc::clone(&commit_stage);
            let sync_c = Rc::clone(&syncing);
            click.connect_released(move |_, _, _, _| {
                let drag_i = Rc::clone(&drag);
                let scale_i = scale_c.clone();
                let commit_i = Rc::clone(&commit);
                let sync_i = Rc::clone(&sync_c);
                glib::idle_add_local_once(move || {
                    drag_i.set(false);
                    if !sync_i.get() {
                        let idx = scale_i.value().round().clamp(0.0, 4.0) as usize;
                        commit_i(idx);
                    }
                });
            });
        }
        {
            let drag = Rc::clone(&dragging);
            click.connect_stopped(move |_| {
                drag.set(false);
            });
        }
        profile_scale.add_controller(click);

        // Value change: snap to integer stops and debounce keyboard navigation
        {
            let sync_c = Rc::clone(&syncing);
            let drag = Rc::clone(&dragging);
            let timer = Rc::clone(&pending_timer);
            let commit = Rc::clone(&commit_stage);
            let status_lbl = profile_status.clone();
            profile_scale.connect_value_changed(move |s| {
                let raw = s.value();
                let snapped = raw.round().clamp(0.0, 4.0);
                if (raw - snapped).abs() > 1e-4 {
                    sync_c.set(true);
                    s.set_value(snapped);
                    sync_c.set(false);
                }
                if sync_c.get() {
                    return;
                }
                let idx = snapped as usize;
                status_lbl.set_text(&stage_label(idx));

                if !drag.get() {
                    if let Some(id) = timer.borrow_mut().take() {
                        id.remove();
                    }
                    let commit_t = Rc::clone(&commit);
                    let timer_t = Rc::clone(&timer);
                    let id = glib::timeout_add_local_once(Duration::from_millis(350), move || {
                        *timer_t.borrow_mut() = None;
                        commit_t(idx);
                    });
                    *timer.borrow_mut() = Some(id);
                }
            });
        }

        // 2. Internal Thermal Map (D-Face layout with live callouts for fans, power, all 7 sensors)
        let chassis_group = adw::PreferencesGroup::builder()
            .title(tr("Thermal Map"))
            .build();
        let chassis_view = ChassisView::new();
        chassis_group.add(chassis_view.widget());
        content.append(&chassis_group);

        // 3. Rolling Live Telemetry Chart
        let chart_group = adw::PreferencesGroup::builder()
            .title(tr("Live Telemetry"))
            .build();
        let chart = TelemetryChart::new(history);
        chart_group.add(chart.widget());
        content.append(&chart_group);

        let root = ScrolledWindow::builder()
            .hscrollbar_policy(gtk4::PolicyType::Never)
            .child(&clamp)
            .build();

        Self {
            root,
            profile_scale,
            profile_status,
            chassis_view,
            chart,
            syncing,
            dragging,
            live_profile,
            pending_timer,
        }
    }

    pub fn widget(&self) -> &ScrolledWindow {
        &self.root
    }

    pub fn apply_prefs(&self, prefs: &UiPrefs) {
        self.chassis_view.set_animate_fans(prefs.animate_fans);
        self.chart.set_show_area_fill(prefs.show_area_fill);
        self.chart.set_sample_interval_ms(prefs.poll_interval_ms);
    }

    pub fn update(&self, status: &ControllerStatus, sys: &SystemTelemetry, busy: bool) {
        let can_write = status.available && status.control_enabled && !status.policy.dirty && !busy;
        self.profile_scale.set_sensitive(can_write);

        let current_prof = status.policy.platform_profile.as_str();
        *self.live_profile.borrow_mut() = current_prof.to_string();

        // Sync slider position from live hardware unless the user is actively dragging/stepping
        if !self.dragging.get() && self.pending_timer.borrow().is_none() {
            let target_idx = profile_to_index(current_prof)
                .or_else(|| {
                    status
                        .policy
                        .inferred_base_profile()
                        .and_then(profile_to_index)
                })
                .unwrap_or(2);
            self.syncing.set(true);
            self.profile_scale.set_value(target_idx as f64);
            self.syncing.set(false);
        }

        let (_, ec_cap) = status.policy.fcmo_interpretation();
        if !status.available {
            self.profile_status.set_text(&tr("Driver unavailable"));
        } else if current_prof == "custom" {
            self.profile_status
                .set_text(&status.policy.classification_summary());
        } else {
            self.profile_status.set_text(&format!(
                "{} · {ec_cap}",
                profile_display_name(current_prof)
            ));
        }

        self.chassis_view.set_status(status, sys);
        self.chart.queue_draw();
    }
}
