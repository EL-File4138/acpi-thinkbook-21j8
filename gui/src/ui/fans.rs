// SPDX-License-Identifier: GPL-2.0-only

use std::cell::{Cell, RefCell};
use std::rc::Rc;

use gtk4::prelude::*;
use gtk4::{
    Adjustment, Align, Box as GtkBox, Button, Label, Orientation, Overlay, Scale, ScrolledWindow,
    Separator, SpinButton, Stack, StackSwitcher, StackTransitionType, StringList, ToggleButton,
};
use libadwaita as adw;
use libadwaita::prelude::*;

use crate::i18n::{tr, tr_fmt};
use crate::model::{
    CURVE_MIN_POINTS, ControllerConfig, ControllerStatus, Curve, DURATION_MAX, DURATION_MIN,
    FAN_RPM_MAX, TEMP_COUNT, temp_channel_meta,
};
use crate::ui::modified_bar::ModifiedBar;
use crate::widgets::curve_editor::{CurveEditor, CurvePointType};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FanDraftMode {
    Automatic,
    Manual,
    Timed,
    Curve,
}

#[derive(Debug, Clone)]
pub struct FanDraft {
    pub mode: FanDraftMode,
    pub targets: [u32; 2],
    pub duration_s: u32,
    pub curves: [Curve; 2],
}

#[derive(Debug, Clone)]
#[allow(clippy::enum_variant_names)]
pub enum FanAction {
    SetAutomatic,
    SetManual {
        fan1: u32,
        fan2: u32,
    },
    SetTimed {
        fan1: u32,
        fan2: u32,
        duration_s: u32,
    },
    SetCurves {
        fan1: Curve,
        fan2: Curve,
        activate: bool,
    },
}

#[derive(Clone)]
struct CurvePanel {
    editor: CurveEditor,
    source_row: adw::ComboRow,
    hyst_row: adw::SpinRow,
    rise_row: adw::SpinRow,
    fall_row: adw::SpinRow,
    input_spin: SpinButton,
    output_spin: SpinButton,
    smooth_btn: ToggleButton,
    corner_btn: ToggleButton,
    reset_btn: Button,
    syncing_point: Rc<Cell<bool>>,
}

impl CurvePanel {
    fn sync_selected_controls(&self, editable: bool) {
        self.syncing_point.set(true);
        if let Some((_idx, _total, pt, kind)) = self.editor.selected_point() {
            self.input_spin.set_value(pt.temp_c());
            self.output_spin.set_value(f64::from(pt.rpm));
            self.smooth_btn.set_active(kind == CurvePointType::Smooth);
            self.corner_btn.set_active(kind == CurvePointType::Corner);
            self.input_spin.set_sensitive(editable);
            self.output_spin.set_sensitive(editable);
            self.smooth_btn.set_sensitive(editable);
            self.corner_btn.set_sensitive(editable);
        } else {
            self.input_spin.set_sensitive(false);
            self.output_spin.set_sensitive(false);
            self.smooth_btn.set_sensitive(false);
            self.corner_btn.set_sensitive(false);
        }
        self.syncing_point.set(false);
    }
}

#[derive(Clone)]
pub struct FansPage {
    root: Overlay,
    modified_bar: ModifiedBar,
    status_label: Label,
    mode_stack: Stack,
    auto_row: adw::ActionRow,
    btn_auto: Button,
    fan1_scale: Scale,
    fan2_scale: Scale,
    fan1_val: Label,
    fan2_val: Label,
    link_fans: adw::SwitchRow,
    timed_switch: adw::SwitchRow,
    timed_row: adw::SpinRow,
    curve_panels: [CurvePanel; 2],
    draft_mode: Rc<Cell<FanDraftMode>>,
    user_picked_tab: Rc<Cell<bool>>,
    dirty_manual: Rc<Cell<bool>>,
    dirty_curves: Rc<Cell<bool>>,
    syncing: Rc<Cell<bool>>,
    last_status: Rc<RefCell<Option<ControllerStatus>>>,
    last_busy: Rc<Cell<bool>>,
}

impl FansPage {
    pub fn new(on_action: Rc<dyn Fn(FanAction)>) -> Self {
        let draft_mode = Rc::new(Cell::new(FanDraftMode::Automatic));
        let user_picked_tab = Rc::new(Cell::new(false));
        let dirty_manual = Rc::new(Cell::new(false));
        let dirty_curves = Rc::new(Cell::new(false));
        let syncing = Rc::new(Cell::new(false));
        let last_status: Rc<RefCell<Option<ControllerStatus>>> = Rc::new(RefCell::new(None));
        let last_busy = Rc::new(Cell::new(false));

        let content = GtkBox::new(Orientation::Vertical, 14);
        content.set_margin_top(16);
        content.set_margin_bottom(76);
        content.set_margin_start(18);
        content.set_margin_end(18);

        let clamp = adw::Clamp::builder()
            .maximum_size(940)
            .tightening_threshold(620)
            .child(&content)
            .build();

        // Top mode switcher bar + compact live status line
        let mode_stack = Stack::builder()
            .transition_type(StackTransitionType::Crossfade)
            .transition_duration(120)
            .vhomogeneous(false)
            .build();

        let mode_switcher = StackSwitcher::builder()
            .stack(&mode_stack)
            .halign(Align::Center)
            .build();

        let status_label = Label::builder()
            .label(tr("Waiting for status…"))
            .halign(Align::Center)
            .build();
        status_label.add_css_class("dim-label");
        status_label.add_css_class("caption");
        status_label.add_css_class("numeric");

        content.append(&mode_switcher);
        content.append(&status_label);

        // ==================== Tab 1: Automatic ====================
        let auto_page = GtkBox::new(Orientation::Vertical, 12);
        let auto_group = adw::PreferencesGroup::builder()
            .title(tr("Firmware Control"))
            .build();
        let auto_row = adw::ActionRow::builder()
            .title(tr("Automatic fan control"))
            .subtitle(tr("Embedded controller manages fan speeds"))
            .build();
        let btn_auto = Button::builder()
            .label(tr("Use Automatic"))
            .valign(Align::Center)
            .build();
        btn_auto.add_css_class("suggested-action");
        {
            let cb = Rc::clone(&on_action);
            let dm = draft_mode.clone();
            btn_auto.connect_clicked(move |_| {
                dm.set(FanDraftMode::Automatic);
                cb(FanAction::SetAutomatic);
            });
        }
        auto_row.add_suffix(&btn_auto);
        auto_group.add(&auto_row);
        auto_page.append(&auto_group);
        mode_stack.add_titled(&auto_page, Some("automatic"), &tr("Automatic"));

        // ==================== Tab 2: Manual / Timed ====================
        let manual_page = GtkBox::new(Orientation::Vertical, 12);
        let manual_group = adw::PreferencesGroup::builder()
            .title(tr("Manual Speed Override"))
            .description(tr(
                "100 RPM steps (0 stops fan). Bypasses firmware thermal escalation.",
            ))
            .build();

        let (fan1_row, fan1_scale, fan1_val) = build_rpm_row(&tr("Fan 1 (CPU)"));
        let (fan2_row, fan2_scale, fan2_val) = build_rpm_row(&tr("Fan 2 (GPU)"));

        let link_fans = adw::SwitchRow::builder()
            .title(tr("Link fans"))
            .active(false)
            .build();

        let timed_switch = adw::SwitchRow::builder()
            .title(tr("Auto-revert timer"))
            .subtitle(tr("Return to automatic control after duration"))
            .active(false)
            .build();

        let timed_adj = Adjustment::new(
            30.0,
            f64::from(DURATION_MIN),
            f64::from(DURATION_MAX),
            5.0,
            30.0,
            0.0,
        );
        let timed_row = adw::SpinRow::builder()
            .title(tr("Duration (seconds)"))
            .adjustment(&timed_adj)
            .climb_rate(1.0)
            .digits(0)
            .sensitive(false)
            .build();

        manual_group.add(&fan1_row);
        manual_group.add(&fan2_row);
        manual_group.add(&link_fans);
        manual_group.add(&timed_switch);
        manual_group.add(&timed_row);
        manual_page.append(&manual_group);
        mode_stack.add_titled(&manual_page, Some("manual"), &tr("Manual"));

        // ==================== Tab 3: Curves (Fan 1 / Fan 2 switcher) ====================
        let curves_page = GtkBox::new(Orientation::Vertical, 12);
        let curves_group = adw::PreferencesGroup::builder()
            .title(tr("Fan Curves"))
            .build();

        let fan_toggle_box = GtkBox::new(Orientation::Horizontal, 0);
        fan_toggle_box.add_css_class("linked");
        let fan1_tab_btn = ToggleButton::with_label(&tr("Fan 1 (CPU)"));
        fan1_tab_btn.set_active(true);
        let fan2_tab_btn = ToggleButton::with_label(&tr("Fan 2 (GPU)"));
        fan2_tab_btn.set_group(Some(&fan1_tab_btn));
        fan_toggle_box.append(&fan1_tab_btn);
        fan_toggle_box.append(&fan2_tab_btn);
        curves_group.set_header_suffix(Some(&fan_toggle_box));

        let (p1_box, panel1) = build_curve_panel(0, (0.21, 0.52, 0.89));
        let (p2_box, panel2) = build_curve_panel(1, (0.18, 0.72, 0.54));

        let curve_stack = Stack::builder()
            .transition_type(StackTransitionType::Crossfade)
            .transition_duration(100)
            .build();
        curve_stack.add_named(&p1_box, Some("fan1"));
        curve_stack.add_named(&p2_box, Some("fan2"));

        {
            let cs = curve_stack.clone();
            fan1_tab_btn.connect_toggled(move |b| {
                if b.is_active() {
                    cs.set_visible_child_name("fan1");
                }
            });
        }
        {
            let cs = curve_stack.clone();
            fan2_tab_btn.connect_toggled(move |b| {
                if b.is_active() {
                    cs.set_visible_child_name("fan2");
                }
            });
        }

        curves_group.add(&curve_stack);
        curves_page.append(&curves_group);
        mode_stack.add_titled(&curves_page, Some("curve"), &tr("Curves"));

        content.append(&mode_stack);

        let scrolled = ScrolledWindow::builder()
            .hscrollbar_policy(gtk4::PolicyType::Never)
            .child(&clamp)
            .build();

        let modified_bar = ModifiedBar::new();
        let root = Overlay::new();
        root.set_child(Some(&scrolled));
        root.add_overlay(modified_bar.widget());

        let page = Self {
            root,
            modified_bar,
            status_label,
            mode_stack,
            auto_row,
            btn_auto,
            fan1_scale,
            fan2_scale,
            fan1_val,
            fan2_val,
            link_fans,
            timed_switch,
            timed_row,
            curve_panels: [panel1, panel2],
            draft_mode,
            user_picked_tab,
            dirty_manual,
            dirty_curves,
            syncing,
            last_status,
            last_busy,
        };

        page.wire_signals(on_action);
        page
    }

    pub fn widget(&self) -> &Overlay {
        &self.root
    }

    pub fn clear_dirty(&self) {
        self.dirty_manual.set(false);
        self.dirty_curves.set(false);
        self.refresh_modified_bar();
    }

    pub fn draft(&self) -> FanDraft {
        FanDraft {
            mode: self.draft_mode.get(),
            targets: [
                quantize_100(self.fan1_scale.value()),
                quantize_100(self.fan2_scale.value()),
            ],
            duration_s: (self.timed_row.value().round() as i32)
                .clamp(DURATION_MIN as i32, DURATION_MAX as i32) as u32,
            curves: [
                self.curve_panels[0].editor.curve(),
                self.curve_panels[1].editor.curve(),
            ],
        }
    }

    pub fn load_from_config(&self, cfg: &ControllerConfig) {
        self.syncing.set(true);
        self.user_picked_tab.set(true);
        match cfg.mode.as_str() {
            "automatic" => {
                self.draft_mode.set(FanDraftMode::Automatic);
                self.mode_stack.set_visible_child_name("automatic");
            }
            "manual" => {
                if let Some(tgts) = cfg.targets {
                    self.fan1_scale.set_value(f64::from(tgts[0]));
                    self.fan2_scale.set_value(f64::from(tgts[1]));
                    self.fan1_val.set_text(&format!("{} RPM", tgts[0]));
                    self.fan2_val.set_text(&format!("{} RPM", tgts[1]));
                    self.dirty_manual.set(true);
                }
                if let Some(dur) = cfg.duration_seconds {
                    self.timed_switch.set_active(true);
                    self.timed_row.set_value(f64::from(dur));
                    self.draft_mode.set(FanDraftMode::Timed);
                } else {
                    self.timed_switch.set_active(false);
                    self.draft_mode.set(FanDraftMode::Manual);
                }
                self.mode_stack.set_visible_child_name("manual");
            }
            "curve" => {
                if let Some(ref curves) = cfg.curves {
                    for (i, cfg_c) in curves.iter().enumerate() {
                        if let Ok(c) = Curve::from_config_curve(cfg_c) {
                            apply_curve_to_widgets(
                                &c,
                                &self.curve_panels[i].editor,
                                &self.curve_panels[i].source_row,
                                &self.curve_panels[i].hyst_row,
                                &self.curve_panels[i].rise_row,
                                &self.curve_panels[i].fall_row,
                            );
                        }
                    }
                    self.dirty_curves.set(true);
                }
                self.draft_mode.set(FanDraftMode::Curve);
                self.mode_stack.set_visible_child_name("curve");
            }
            _ => {}
        }
        self.syncing.set(false);
        self.refresh_modified_bar();
    }

    pub fn update(&self, status: &ControllerStatus, busy: bool) {
        *self.last_status.borrow_mut() = Some(status.clone());
        self.last_busy.set(busy);
        let can_write = status.available && status.control_enabled && !busy;

        let f1_rpm = status.fan.rpm[0];
        let f2_rpm = status.fan.rpm[1];
        let is_auto = status.fan.mode == "automatic" && !status.fan.safety_override;
        let f1_s = f1_rpm.to_string();
        let f2_s = f2_rpm.to_string();
        let mode_text = match status.fan.mode.as_str() {
            "timed" => tr_fmt(
                "Active: Timed ({secs} s) · Fan 1 {f1} RPM · Fan 2 {f2} RPM",
                &[
                    (
                        "secs",
                        &status.fan.session_remaining_ms.div_ceil(1000).to_string(),
                    ),
                    ("f1", &f1_s),
                    ("f2", &f2_s),
                ],
            ),
            "curve" => tr_fmt(
                "Active: Curve (gen {gen}) · Fan 1 {f1} RPM · Fan 2 {f2} RPM",
                &[
                    ("gen", &status.fan.curve_generation.to_string()),
                    ("f1", &f1_s),
                    ("f2", &f2_s),
                ],
            ),
            "manual" => tr_fmt(
                "Active: Manual · Fan 1 {f1} RPM · Fan 2 {f2} RPM",
                &[("f1", &f1_s), ("f2", &f2_s)],
            ),
            _ => tr_fmt(
                "Active: Automatic · Fan 1 {f1} RPM · Fan 2 {f2} RPM",
                &[("f1", &f1_s), ("f2", &f2_s)],
            ),
        };
        self.status_label.set_text(&mode_text);

        if is_auto {
            self.auto_row
                .set_subtitle(&tr("Embedded controller is active"));
        } else {
            self.auto_row
                .set_subtitle(&tr("Switch back to embedded controller fan table"));
        }
        self.btn_auto.set_sensitive(can_write && !is_auto);

        self.fan1_scale.set_sensitive(can_write);
        self.fan2_scale.set_sensitive(can_write);
        self.link_fans.set_sensitive(can_write);
        self.timed_switch.set_sensitive(can_write);
        self.timed_row
            .set_sensitive(can_write && self.timed_switch.is_active());

        // Auto-select the active tab once on first load before the user navigates manually
        if !self.user_picked_tab.get() && status.available {
            self.syncing.set(true);
            let tab = match status.fan.mode.as_str() {
                "manual" | "timed" => "manual",
                "curve" => "curve",
                _ => "automatic",
            };
            self.mode_stack.set_visible_child_name(tab);
            self.draft_mode.set(match status.fan.mode.as_str() {
                "manual" => FanDraftMode::Manual,
                "timed" => FanDraftMode::Timed,
                "curve" => FanDraftMode::Curve,
                _ => FanDraftMode::Automatic,
            });
            self.syncing.set(false);
        }

        if !self.dirty_manual.get() {
            self.sync_manual_from_status(status);
        }

        for (i, panel) in self.curve_panels.iter().enumerate() {
            panel.editor.set_editable(can_write);
            panel.source_row.set_sensitive(can_write);
            panel.hyst_row.set_sensitive(can_write);
            panel.rise_row.set_sensitive(can_write);
            panel.fall_row.set_sensitive(can_write);
            panel.reset_btn.set_sensitive(can_write);

            if !self.dirty_curves.get() && status.fan.curves[i].points.len() >= CURVE_MIN_POINTS {
                self.syncing.set(true);
                apply_curve_to_widgets(
                    &status.fan.curves[i],
                    &panel.editor,
                    &panel.source_row,
                    &panel.hyst_row,
                    &panel.rise_row,
                    &panel.fall_row,
                );
                self.syncing.set(false);
            }

            panel.sync_selected_controls(can_write);

            let cur_curve = panel.editor.curve();
            let live_t = status.temp_celsius(cur_curve.source);
            panel.editor.set_live(live_t, Some(status.fan.rpm[i]));
        }

        self.refresh_modified_bar();
    }

    fn sync_manual_from_status(&self, status: &ControllerStatus) {
        self.syncing.set(true);
        let is_manual_or_timed = status.fan.mode == "manual" || status.fan.mode == "timed";
        let t1 = if is_manual_or_timed {
            if status.fan.applied[0] >= 0 {
                status.fan.applied[0] as u32
            } else {
                status.fan.targets[0]
            }
        } else {
            status.fan.rpm[0]
        };
        let t2 = if is_manual_or_timed {
            if status.fan.applied[1] >= 0 {
                status.fan.applied[1] as u32
            } else {
                status.fan.targets[1]
            }
        } else {
            status.fan.rpm[1]
        };
        let q1 = ((t1 + 50) / 100 * 100).min(FAN_RPM_MAX);
        let q2 = ((t2 + 50) / 100 * 100).min(FAN_RPM_MAX);
        self.fan1_scale.set_value(f64::from(q1));
        self.fan2_scale.set_value(f64::from(q2));
        self.fan1_val.set_text(&format!("{q1} RPM"));
        self.fan2_val.set_text(&format!("{q2} RPM"));
        self.timed_switch.set_active(status.fan.mode == "timed");
        self.syncing.set(false);
    }

    fn sync_curves_from_status(&self, status: &ControllerStatus) {
        self.syncing.set(true);
        for (i, panel) in self.curve_panels.iter().enumerate() {
            let c = if status.fan.curves[i].points.len() >= CURVE_MIN_POINTS {
                status.fan.curves[i].clone()
            } else {
                Curve::default_for_fan(i)
            };
            apply_curve_to_widgets(
                &c,
                &panel.editor,
                &panel.source_row,
                &panel.hyst_row,
                &panel.rise_row,
                &panel.fall_row,
            );
        }
        self.syncing.set(false);
    }

    fn manual_deviates(&self, status: &ControllerStatus) -> bool {
        if !self.dirty_manual.get() {
            return false;
        }
        let f1 = quantize_100(self.fan1_scale.value());
        let f2 = quantize_100(self.fan2_scale.value());
        let timed = self.timed_switch.is_active();
        if timed {
            status.fan.mode != "timed"
                || status.fan.targets != [f1, f2]
                || (self.timed_row.value().round() as u64)
                    != status.fan.session_remaining_ms.div_ceil(1000)
        } else {
            status.fan.mode != "manual" || status.fan.targets != [f1, f2]
        }
    }

    fn curves_deviate(&self, status: &ControllerStatus) -> bool {
        if !self.dirty_curves.get() {
            return false;
        }
        if status.fan.mode != "curve" {
            return true;
        }
        for (i, panel) in self.curve_panels.iter().enumerate() {
            let draft = panel.editor.curve();
            let live = &status.fan.curves[i];
            if !curves_equal(&draft, live) {
                return true;
            }
        }
        false
    }

    fn refresh_modified_bar(&self) {
        let status_opt = self.last_status.borrow().clone();
        let Some(status) = status_opt else {
            self.modified_bar.set_state(false, "", false);
            return;
        };
        let can_apply = status.available && status.control_enabled && !self.last_busy.get();
        let tab = self
            .mode_stack
            .visible_child_name()
            .map(|s| s.to_string())
            .unwrap_or_default();

        match tab.as_str() {
            "manual" if self.manual_deviates(&status) => {
                let text = if self.timed_switch.is_active() {
                    tr("Timed override modified")
                } else {
                    tr("Manual fan targets modified")
                };
                self.modified_bar.set_state(true, &text, can_apply);
            }
            "curve" if self.curves_deviate(&status) => {
                self.modified_bar
                    .set_state(true, &tr("Fan curves modified"), can_apply);
            }
            _ => {
                self.modified_bar.set_state(false, "", false);
            }
        }
    }

    fn wire_signals(&self, on_action: Rc<dyn Fn(FanAction)>) {
        // Manual sliders & timer
        {
            let p = self.clone();
            self.fan1_scale.connect_value_changed(move |s| {
                let q = quantize_100(s.value());
                p.fan1_val.set_text(&format!("{q} RPM"));
                if !p.syncing.get() {
                    p.dirty_manual.set(true);
                    p.draft_mode.set(if p.timed_switch.is_active() {
                        FanDraftMode::Timed
                    } else {
                        FanDraftMode::Manual
                    });
                    if p.link_fans.is_active() {
                        p.syncing.set(true);
                        p.fan2_scale.set_value(f64::from(q));
                        p.syncing.set(false);
                    }
                    p.refresh_modified_bar();
                }
            });
        }
        {
            let p = self.clone();
            self.fan2_scale.connect_value_changed(move |s| {
                let q = quantize_100(s.value());
                p.fan2_val.set_text(&format!("{q} RPM"));
                if !p.syncing.get() {
                    p.dirty_manual.set(true);
                    p.draft_mode.set(if p.timed_switch.is_active() {
                        FanDraftMode::Timed
                    } else {
                        FanDraftMode::Manual
                    });
                    if p.link_fans.is_active() {
                        p.syncing.set(true);
                        p.fan1_scale.set_value(f64::from(q));
                        p.syncing.set(false);
                    }
                    p.refresh_modified_bar();
                }
            });
        }
        {
            let p = self.clone();
            self.timed_switch.connect_active_notify(move |sw| {
                let active = sw.is_active();
                p.timed_row.set_sensitive(active && sw.is_sensitive());
                if !p.syncing.get() {
                    p.dirty_manual.set(true);
                    p.draft_mode.set(if active {
                        FanDraftMode::Timed
                    } else {
                        FanDraftMode::Manual
                    });
                    p.refresh_modified_bar();
                }
            });
        }
        {
            let p = self.clone();
            self.timed_row.connect_value_notify(move |_| {
                if !p.syncing.get() {
                    p.dirty_manual.set(true);
                    p.draft_mode.set(FanDraftMode::Timed);
                    p.refresh_modified_bar();
                }
            });
        }

        // Mode tab switch
        {
            let p = self.clone();
            self.mode_stack
                .connect_visible_child_name_notify(move |st| {
                    if !p.syncing.get() {
                        p.user_picked_tab.set(true);
                        if let Some(name) = st.visible_child_name() {
                            p.draft_mode.set(match name.as_str() {
                                "manual" => {
                                    if p.timed_switch.is_active() {
                                        FanDraftMode::Timed
                                    } else {
                                        FanDraftMode::Manual
                                    }
                                }
                                "curve" => FanDraftMode::Curve,
                                _ => FanDraftMode::Automatic,
                            });
                        }
                        p.refresh_modified_bar();
                    }
                });
        }

        // Wire both curve panels to dirty tracking + floating bar
        for (idx, panel) in self.curve_panels.iter().enumerate() {
            {
                let p = self.clone();
                panel.editor.connect_changed(move |_| {
                    if !p.syncing.get() {
                        p.dirty_curves.set(true);
                        p.draft_mode.set(FanDraftMode::Curve);
                        p.refresh_modified_bar();
                    }
                });
            }
            {
                let p = self.clone();
                let panel_c = panel.clone();
                panel.source_row.connect_selected_notify(move |r| {
                    if !p.syncing.get() {
                        p.dirty_curves.set(true);
                        p.draft_mode.set(FanDraftMode::Curve);
                        panel_c.editor.set_source_channel(r.selected() + 1);
                        p.refresh_modified_bar();
                    }
                });
            }
            {
                let p = self.clone();
                let panel_c = panel.clone();
                panel.hyst_row.connect_value_notify(move |h| {
                    if !p.syncing.get() {
                        p.dirty_curves.set(true);
                        p.draft_mode.set(FanDraftMode::Curve);
                        panel_c
                            .editor
                            .set_hysteresis_mc((h.value() * 1000.0).round() as u32);
                        p.refresh_modified_bar();
                    }
                });
            }
            {
                let p = self.clone();
                let panel_c = panel.clone();
                panel.rise_row.connect_value_notify(move |r| {
                    if !p.syncing.get() {
                        p.dirty_curves.set(true);
                        p.draft_mode.set(FanDraftMode::Curve);
                        panel_c.editor.set_delays(
                            r.value().round() as u32,
                            panel_c.fall_row.value().round() as u32,
                        );
                        p.refresh_modified_bar();
                    }
                });
            }
            {
                let p = self.clone();
                let panel_c = panel.clone();
                panel.fall_row.connect_value_notify(move |f| {
                    if !p.syncing.get() {
                        p.dirty_curves.set(true);
                        p.draft_mode.set(FanDraftMode::Curve);
                        panel_c.editor.set_delays(
                            panel_c.rise_row.value().round() as u32,
                            f.value().round() as u32,
                        );
                        p.refresh_modified_bar();
                    }
                });
            }
            {
                let p = self.clone();
                let panel_c = panel.clone();
                panel.reset_btn.connect_clicked(move |_| {
                    let def = Curve::default_for_fan(idx);
                    p.syncing.set(true);
                    apply_curve_to_widgets(
                        &def,
                        &panel_c.editor,
                        &panel_c.source_row,
                        &panel_c.hyst_row,
                        &panel_c.rise_row,
                        &panel_c.fall_row,
                    );
                    p.syncing.set(false);
                    p.dirty_curves.set(true);
                    p.draft_mode.set(FanDraftMode::Curve);
                    p.refresh_modified_bar();
                });
            }
        }

        // Floating ModifiedBar Reset & Apply
        {
            let p = self.clone();
            self.modified_bar.connect_reset(move || {
                let status_opt = p.last_status.borrow().clone();
                let tab = p
                    .mode_stack
                    .visible_child_name()
                    .map(|s| s.to_string())
                    .unwrap_or_default();
                if let Some(st) = status_opt {
                    match tab.as_str() {
                        "manual" => {
                            p.dirty_manual.set(false);
                            p.sync_manual_from_status(&st);
                        }
                        "curve" => {
                            p.dirty_curves.set(false);
                            p.sync_curves_from_status(&st);
                        }
                        _ => {}
                    }
                }
                p.refresh_modified_bar();
            });
        }
        {
            let p = self.clone();
            let cb = Rc::clone(&on_action);
            self.modified_bar.connect_apply(move || {
                let tab = p
                    .mode_stack
                    .visible_child_name()
                    .map(|s| s.to_string())
                    .unwrap_or_default();
                match tab.as_str() {
                    "manual" => {
                        let f1 = quantize_100(p.fan1_scale.value());
                        let f2 = quantize_100(p.fan2_scale.value());
                        if p.timed_switch.is_active() {
                            p.draft_mode.set(FanDraftMode::Timed);
                            let secs = (p.timed_row.value().round() as i32)
                                .clamp(DURATION_MIN as i32, DURATION_MAX as i32)
                                as u32;
                            cb(FanAction::SetTimed {
                                fan1: f1,
                                fan2: f2,
                                duration_s: secs,
                            });
                        } else {
                            p.draft_mode.set(FanDraftMode::Manual);
                            cb(FanAction::SetManual { fan1: f1, fan2: f2 });
                        }
                    }
                    "curve" => {
                        p.draft_mode.set(FanDraftMode::Curve);
                        cb(FanAction::SetCurves {
                            fan1: p.curve_panels[0].editor.curve(),
                            fan2: p.curve_panels[1].editor.curve(),
                            activate: true,
                        });
                    }
                    _ => {}
                }
            });
        }
    }
}

fn curves_equal(a: &Curve, b: &Curve) -> bool {
    a.source == b.source
        && a.hysteresis_mc == b.hysteresis_mc
        && a.rise_ms == b.rise_ms
        && a.fall_ms == b.fall_ms
        && a.points == b.points
}

fn build_rpm_row(title: &str) -> (adw::ActionRow, Scale, Label) {
    let row = adw::ActionRow::builder().title(title).build();
    let scale = Scale::with_range(Orientation::Horizontal, 0.0, f64::from(FAN_RPM_MAX), 100.0);
    scale.set_draw_value(false);
    scale.set_size_request(210, -1);
    scale.set_hexpand(true);
    scale.set_valign(Align::Center);
    let val = Label::builder()
        .label("0 RPM")
        .width_chars(9)
        .xalign(1.0)
        .valign(Align::Center)
        .build();
    val.add_css_class("numeric");
    row.add_suffix(&scale);
    row.add_suffix(&val);
    (row, scale, val)
}

fn build_curve_panel(fan_index: usize, accent: (f64, f64, f64)) -> (GtkBox, CurvePanel) {
    let box_v = GtkBox::new(Orientation::Vertical, 12);
    box_v.set_margin_top(4);

    let default_curve = Curve::default_for_fan(fan_index);
    let editor = CurveEditor::new(default_curve.clone(), accent);

    // Unified single card: curve graph + hairline separator + attached point controls footer
    let graph_card = GtkBox::new(Orientation::Vertical, 0);
    graph_card.add_css_class("card");
    graph_card.append(editor.widget());
    graph_card.append(&Separator::new(Orientation::Horizontal));

    let footer = GtkBox::new(Orientation::Horizontal, 8);
    footer.set_margin_top(6);
    footer.set_margin_bottom(6);
    footer.set_margin_start(10);
    footer.set_margin_end(10);

    let sel_lbl = Label::new(Some(&tr("Point")));
    sel_lbl.add_css_class("dim-label");
    sel_lbl.add_css_class("caption");

    let input_spin = SpinButton::new(
        Some(&Adjustment::new(50.0, 20.0, 100.0, 1.0, 5.0, 0.0)),
        1.0,
        0,
    );
    input_spin.set_width_chars(3);
    let deg_lbl = Label::new(Some("°C"));
    deg_lbl.add_css_class("dim-label");
    deg_lbl.add_css_class("caption");

    let output_spin = SpinButton::new(
        Some(&Adjustment::new(
            2200.0,
            0.0,
            f64::from(FAN_RPM_MAX),
            100.0,
            500.0,
            0.0,
        )),
        100.0,
        0,
    );
    output_spin.set_width_chars(4);
    let rpm_lbl = Label::new(Some("RPM"));
    rpm_lbl.add_css_class("dim-label");
    rpm_lbl.add_css_class("caption");

    let type_box = GtkBox::new(Orientation::Horizontal, 0);
    type_box.add_css_class("linked");
    let smooth_btn = ToggleButton::with_label(&tr("Smooth"));
    smooth_btn.set_active(true);
    let corner_btn = ToggleButton::with_label(&tr("Corner"));
    corner_btn.set_group(Some(&smooth_btn));
    type_box.append(&smooth_btn);
    type_box.append(&corner_btn);

    let spacer = GtkBox::new(Orientation::Horizontal, 0);
    spacer.set_hexpand(true);

    let reset_btn = Button::with_label(&tr("Defaults"));
    reset_btn.add_css_class("flat");
    reset_btn.set_tooltip_text(Some(&tr("Load default curve points for this fan")));

    footer.append(&sel_lbl);
    footer.append(&input_spin);
    footer.append(&deg_lbl);
    footer.append(&output_spin);
    footer.append(&rpm_lbl);
    footer.append(&type_box);
    footer.append(&spacer);
    footer.append(&reset_btn);
    graph_card.append(&footer);
    box_v.append(&graph_card);

    let hint = Label::builder()
        .label(tr(
            "Click curve to add · Drag outside grid or press Delete to remove · Shift locks axis",
        ))
        .xalign(0.0)
        .build();
    hint.add_css_class("dim-label");
    hint.add_css_class("caption");
    box_v.append(&hint);

    // Curve Source & Timing Parameters (boxed list)
    let params_list = gtk4::ListBox::new();
    params_list.add_css_class("boxed-list");
    params_list.set_selection_mode(gtk4::SelectionMode::None);

    let labels: Vec<String> = (1..=TEMP_COUNT as u32)
        .map(|ch| {
            let (code, desc) = temp_channel_meta(ch);
            format!("{code} — {desc}")
        })
        .collect();
    let label_refs: Vec<&str> = labels.iter().map(|s| s.as_str()).collect();
    let source_model = StringList::new(&label_refs);
    let source_row = adw::ComboRow::builder()
        .title(tr("Temperature sensor"))
        .model(&source_model)
        .selected(default_curve.source.saturating_sub(1))
        .build();

    let hyst_row = adw::SpinRow::builder()
        .title(tr("Spin-down hysteresis (°C)"))
        .adjustment(&Adjustment::new(3.0, 0.0, 20.0, 0.5, 1.0, 0.0))
        .climb_rate(0.5)
        .digits(1)
        .build();

    let rise_row = adw::SpinRow::builder()
        .title(tr("Ramp-up delay (ms)"))
        .adjustment(&Adjustment::new(2000.0, 0.0, 60000.0, 250.0, 1000.0, 0.0))
        .climb_rate(250.0)
        .digits(0)
        .build();

    let fall_row = adw::SpinRow::builder()
        .title(tr("Ramp-down delay (ms)"))
        .adjustment(&Adjustment::new(5000.0, 0.0, 60000.0, 250.0, 1000.0, 0.0))
        .climb_rate(250.0)
        .digits(0)
        .build();

    params_list.append(&source_row);
    params_list.append(&hyst_row);
    params_list.append(&rise_row);
    params_list.append(&fall_row);
    box_v.append(&params_list);

    let syncing_point = Rc::new(Cell::new(false));

    // Sync inline footer whenever graph selection or coordinates change
    {
        let ed = editor.clone();
        let ispin = input_spin.clone();
        let ospin = output_spin.clone();
        let sbtn = smooth_btn.clone();
        let cbtn = corner_btn.clone();
        let sp = syncing_point.clone();
        editor.connect_selection_changed(move || {
            sp.set(true);
            if let Some((_idx, _total, pt, kind)) = ed.selected_point() {
                ispin.set_value(pt.temp_c());
                ospin.set_value(f64::from(pt.rpm));
                sbtn.set_active(kind == CurvePointType::Smooth);
                cbtn.set_active(kind == CurvePointType::Corner);
            }
            sp.set(false);
        });
    }

    // Wire inline footer controls -> CurveEditor
    {
        let ed = editor.clone();
        let ospin = output_spin.clone();
        let sbtn = smooth_btn.clone();
        let sp = syncing_point.clone();
        input_spin.connect_value_changed(move |s| {
            if !sp.get() {
                let kind = if sbtn.is_active() {
                    CurvePointType::Smooth
                } else {
                    CurvePointType::Corner
                };
                ed.update_selected_point(s.value(), ospin.value().round() as u32, kind);
            }
        });
    }
    {
        let ed = editor.clone();
        let ispin = input_spin.clone();
        let sbtn = smooth_btn.clone();
        let sp = syncing_point.clone();
        output_spin.connect_value_changed(move |s| {
            if !sp.get() {
                let kind = if sbtn.is_active() {
                    CurvePointType::Smooth
                } else {
                    CurvePointType::Corner
                };
                ed.update_selected_point(ispin.value(), s.value().round() as u32, kind);
            }
        });
    }
    {
        let ed = editor.clone();
        let ispin = input_spin.clone();
        let ospin = output_spin.clone();
        let sp = syncing_point.clone();
        smooth_btn.connect_toggled(move |b| {
            if !sp.get() && b.is_active() {
                ed.update_selected_point(
                    ispin.value(),
                    ospin.value().round() as u32,
                    CurvePointType::Smooth,
                );
            }
        });
    }
    {
        let ed = editor.clone();
        let ispin = input_spin.clone();
        let ospin = output_spin.clone();
        let sp = syncing_point.clone();
        corner_btn.connect_toggled(move |b| {
            if !sp.get() && b.is_active() {
                ed.update_selected_point(
                    ispin.value(),
                    ospin.value().round() as u32,
                    CurvePointType::Corner,
                );
            }
        });
    }

    let panel = CurvePanel {
        editor,
        source_row,
        hyst_row,
        rise_row,
        fall_row,
        input_spin,
        output_spin,
        smooth_btn,
        corner_btn,
        reset_btn,
        syncing_point,
    };
    (box_v, panel)
}

fn apply_curve_to_widgets(
    curve: &Curve,
    editor: &CurveEditor,
    source_row: &adw::ComboRow,
    hyst_row: &adw::SpinRow,
    rise_row: &adw::SpinRow,
    fall_row: &adw::SpinRow,
) {
    editor.set_curve(curve.clone());
    source_row.set_selected(curve.source.saturating_sub(1).min(TEMP_COUNT as u32 - 1));
    hyst_row.set_value(f64::from(curve.hysteresis_mc) / 1000.0);
    rise_row.set_value(f64::from(curve.rise_ms));
    fall_row.set_value(f64::from(curve.fall_ms));
}

fn quantize_100(v: f64) -> u32 {
    let clamped = v.clamp(0.0, f64::from(FAN_RPM_MAX));
    (((clamped / 100.0).round() as u32) * 100).min(FAN_RPM_MAX)
}
