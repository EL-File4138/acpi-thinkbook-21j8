// SPDX-License-Identifier: GPL-2.0-only

use std::cell::{Cell, RefCell};
use std::rc::Rc;

use gtk4::prelude::*;
use gtk4::{
    Align, Box as GtkBox, Button, Label, Orientation, Overlay, Scale, ScrolledWindow, StringList,
};
use libadwaita as adw;
use libadwaita::prelude::*;

use crate::i18n::tr;
use crate::model::{
    ControllerConfig, ControllerStatus, PLATFORM_PROFILES, POLICY_FLAG_NAMES, POWER_CPL1_MAX,
    POWER_CPL1_MIN, POWER_CPL2_MAX, POWER_CPL2_MIN, PolicyConflict, PolicyDraft, PolicyField,
    PolicyRequest, PolicyStatus, PowerConfig, errno_label, profile_display_name,
};
use crate::ui::modified_bar::ModifiedBar;

#[derive(Debug, Clone)]
pub enum PolicyPowerAction {
    ApplyPolicy(PolicyRequest),
    ApplyPower {
        cpl1: u32,
        cpl2: u32,
    },
    ApplyBoth {
        policy: PolicyRequest,
        cpl1: u32,
        cpl2: u32,
    },
    ReconcilePolicy,
    RecoverPolicy,
    ReconcilePower,
}

#[derive(Clone)]
pub struct PolicyPowerPage {
    root: Overlay,
    modified_bar: ModifiedBar,
    // Policy controls & single-row technical register view
    policy_status_label: Label,
    base_combo: adw::ComboRow,
    sw_gaming: adw::SwitchRow,
    sw_vstp: adw::SwitchRow,
    sw_vapm: adw::SwitchRow,
    sw_vaqm: adw::SwitchRow,
    sw_viep: adw::SwitchRow,
    sw_vibs: adw::SwitchRow,
    intel_combo: adw::ComboRow,
    sw_sube: adw::SwitchRow,
    policy_conflict_label: Label,
    reg_debug_row: adw::ActionRow,
    policy_recovery_box: GtkBox,
    btn_reconcile_policy: Button,
    btn_recover_policy: Button,
    // Power controls & status
    power_owner_label: Label,
    power_guard_label: Label,
    cpl1_scale: Scale,
    cpl2_scale: Scale,
    cpl1_val: Label,
    cpl2_val: Label,
    btn_reconcile_power: Button,
    // State
    dirty_policy: Rc<Cell<bool>>,
    dirty_power: Rc<Cell<bool>>,
    syncing: Rc<Cell<bool>>,
    last_status: Rc<RefCell<Option<ControllerStatus>>>,
    last_busy: Rc<Cell<bool>>,
}

impl PolicyPowerPage {
    pub fn new(on_action: Rc<dyn Fn(PolicyPowerAction)>) -> Self {
        let dirty_policy = Rc::new(Cell::new(false));
        let dirty_power = Rc::new(Cell::new(false));
        let syncing = Rc::new(Cell::new(false));
        let last_status: Rc<RefCell<Option<ControllerStatus>>> = Rc::new(RefCell::new(None));
        let last_busy = Rc::new(Cell::new(false));

        let content = GtkBox::new(Orientation::Vertical, 20);
        content.set_margin_top(18);
        content.set_margin_bottom(76);
        content.set_margin_start(18);
        content.set_margin_end(18);

        let clamp = adw::Clamp::builder()
            .maximum_size(940)
            .tightening_threshold(620)
            .child(&content)
            .build();

        // === Section 1: Thermal Policy & Overlays ===
        let policy_group = adw::PreferencesGroup::builder()
            .title(tr("Thermal Policy"))
            .build();

        let policy_status_label = Label::builder().label(tr("Waiting…")).xalign(1.0).build();
        policy_status_label.add_css_class("dim-label");
        policy_status_label.add_css_class("caption");
        policy_group.set_header_suffix(Some(&policy_status_label));

        let mut base_items = vec![tr("Keep current")];
        for &p in &PLATFORM_PROFILES {
            base_items.push(profile_display_name(p));
        }
        let base_refs: Vec<&str> = base_items.iter().map(|s| s.as_str()).collect();
        let base_combo = adw::ComboRow::builder()
            .title(tr("Base profile"))
            .model(&StringList::new(&base_refs))
            .selected(0)
            .build();

        let overlays_exp = adw::ExpanderRow::builder()
            .title(tr("Firmware overlays"))
            .subtitle(tr(
                "Lenovo DYTC overlay flags and BIOS-enhanced performance (SUBE)",
            ))
            .expanded(false)
            .build();

        let sw_gaming = adw::SwitchRow::builder()
            .title(tr("Gaming mode"))
            .subtitle(tr(
                "Raises automatic EC fan ceiling to 3900 RPM (FCMO 0x08)",
            ))
            .build();
        let sw_vstp = adw::SwitchRow::builder()
            .title(tr("Thermal boost (VSTP)"))
            .subtitle(tr(
                "Sustained thermal performance overlay; raises firmware thermal envelope",
            ))
            .build();
        let sw_vapm = adw::SwitchRow::builder()
            .title(tr("Adaptive power (VAPM)"))
            .subtitle(tr(
                "Firmware adaptive power distribution across CPU and GPU; clears Intelligent cooling",
            ))
            .build();
        let sw_vaqm = adw::SwitchRow::builder()
            .title(tr("Auto quiet (VAQM)"))
            .subtitle(tr(
                "Caps automatic EC fans at 2000 RPM; owned by base profile and clears Intelligent cooling",
            ))
            .build();
        let sw_viep = adw::SwitchRow::builder()
            .title(tr("Efficiency mode (VIEP / iEPM)"))
            .subtitle(tr("Intelligent energy efficiency tuning (3500 RPM EC cap)"))
            .build();
        let sw_vibs = adw::SwitchRow::builder()
            .title(tr("Benchmark mode (VIBS)"))
            .subtitle(tr("Firmware benchmark profile flag (2000 RPM EC cap)"))
            .build();
        let intel_items = [tr("Off"), tr("Mode 1"), tr("Mode 2")];
        let intel_refs: Vec<&str> = intel_items.iter().map(|s| s.as_str()).collect();
        let intel_combo = adw::ComboRow::builder()
            .title(tr("Intelligent cooling (VAIM / SAIM)"))
            .subtitle(tr(
                "Adaptive cooling modes 1–2; cleared by firmware when VAQM or VAPM is active",
            ))
            .model(&StringList::new(&intel_refs))
            .selected(0)
            .build();
        let sw_sube = adw::SwitchRow::builder()
            .title(tr("Enhanced performance (SUBE)"))
            .subtitle(tr(
                "BIOS NVS flag raising Performance EC fan cap from 3500 to 4400 RPM (FCMO 0x0b); required by Performance base",
            ))
            .build();

        overlays_exp.add_row(&sw_gaming);
        overlays_exp.add_row(&sw_vstp);
        overlays_exp.add_row(&sw_vapm);
        overlays_exp.add_row(&sw_vaqm);
        overlays_exp.add_row(&sw_viep);
        overlays_exp.add_row(&sw_vibs);
        overlays_exp.add_row(&intel_combo);
        overlays_exp.add_row(&sw_sube);

        let policy_conflict_label = Label::builder()
            .xalign(0.0)
            .wrap(true)
            .margin_top(6)
            .margin_bottom(2)
            .visible(false)
            .build();
        policy_conflict_label.add_css_class("error");
        policy_conflict_label.add_css_class("caption");

        // Concise single-row technical register debug view
        let reg_debug_row = adw::ActionRow::builder()
            .title(tr("Firmware registers"))
            .subtitle(tr("Waiting for ACPI RegionField state…"))
            .build();
        reg_debug_row.add_css_class("property");

        let policy_recovery_box = GtkBox::new(Orientation::Horizontal, 8);
        policy_recovery_box.set_margin_top(8);
        policy_recovery_box.set_halign(Align::End);
        policy_recovery_box.set_visible(false);

        let btn_reconcile_policy = Button::with_label(&tr("Adopt State"));
        btn_reconcile_policy.set_tooltip_text(Some(&tr("Adopt current firmware register state")));
        let btn_recover_policy = Button::with_label(&tr("Run Recovery"));
        btn_recover_policy
            .set_tooltip_text(Some(&tr("Complete interrupted SUBE or Gaming transition")));
        policy_recovery_box.append(&btn_reconcile_policy);
        policy_recovery_box.append(&btn_recover_policy);

        policy_group.add(&base_combo);
        policy_group.add(&overlays_exp);
        policy_group.add(&reg_debug_row);
        policy_group.add(&policy_conflict_label);
        policy_group.add(&policy_recovery_box);
        content.append(&policy_group);

        // === Section 2: CPU Power Limits (CPL1 / CPL2) ===
        let power_group = adw::PreferencesGroup::builder()
            .title(tr("CPU Power Limits"))
            .description(tr(
                "Intel RAPL MMIO · CPL1 35–95 W · CPL2 35–115 W · CPL2 ≥ CPL1",
            ))
            .build();

        let power_owner_label = Label::builder().label(tr("Waiting…")).xalign(1.0).build();
        power_owner_label.add_css_class("dim-label");
        power_owner_label.add_css_class("caption");
        power_group.set_header_suffix(Some(&power_owner_label));

        let (cpl1_row, cpl1_scale, cpl1_val) =
            build_watt_row(&tr("Sustained (CPL1)"), POWER_CPL1_MIN, POWER_CPL1_MAX, 70);
        let (cpl2_row, cpl2_scale, cpl2_val) = build_watt_row(
            &tr("Short burst (CPL2)"),
            POWER_CPL2_MIN,
            POWER_CPL2_MAX,
            85,
        );

        let power_guard_label = Label::builder()
            .xalign(0.0)
            .wrap(true)
            .margin_top(6)
            .visible(false)
            .build();
        power_guard_label.add_css_class("warning");
        power_guard_label.add_css_class("caption");

        let power_recovery_box = GtkBox::new(Orientation::Horizontal, 8);
        power_recovery_box.set_margin_top(8);
        power_recovery_box.set_halign(Align::End);
        let btn_reconcile_power = Button::with_label(&tr("Adopt Limits"));
        btn_reconcile_power.set_tooltip_text(Some(&tr("Adopt current firmware power limits")));
        btn_reconcile_power.set_visible(false);
        power_recovery_box.append(&btn_reconcile_power);

        power_group.add(&cpl1_row);
        power_group.add(&cpl2_row);
        power_group.add(&power_guard_label);
        power_group.add(&power_recovery_box);
        content.append(&power_group);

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
            policy_status_label,
            base_combo,
            sw_gaming,
            sw_vstp,
            sw_vapm,
            sw_vaqm,
            sw_viep,
            sw_vibs,
            intel_combo,
            sw_sube,
            policy_conflict_label,
            reg_debug_row,
            policy_recovery_box,
            btn_reconcile_policy,
            btn_recover_policy,
            power_owner_label,
            power_guard_label,
            cpl1_scale,
            cpl2_scale,
            cpl1_val,
            cpl2_val,
            btn_reconcile_power,
            dirty_policy,
            dirty_power,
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

    pub fn clear_policy_dirty(&self) {
        self.dirty_policy.set(false);
        self.refresh_modified_bar();
    }

    pub fn clear_power_dirty(&self) {
        self.dirty_power.set(false);
        self.refresh_modified_bar();
    }

    pub fn policy_draft(&self) -> PolicyDraft {
        let base_idx = self.base_combo.selected() as usize;
        let base = if base_idx == 0 {
            None
        } else {
            PLATFORM_PROFILES.get(base_idx - 1).map(|s| s.to_string())
        };
        PolicyDraft {
            base,
            vstp: self.sw_vstp.is_active(),
            vapm: self.sw_vapm.is_active(),
            vaqm: self.sw_vaqm.is_active(),
            viep: self.sw_viep.is_active(),
            vibs: self.sw_vibs.is_active(),
            gaming: self.sw_gaming.is_active(),
            intelligent: self.intel_combo.selected().min(2),
            sube: self.sw_sube.is_active(),
        }
    }

    pub fn draft_policy(&self) -> Result<PolicyRequest, String> {
        self.policy_draft().to_request().map_err(|conflicts| {
            conflicts
                .into_iter()
                .map(|c| c.message)
                .collect::<Vec<_>>()
                .join("\n")
        })
    }

    fn apply_conflict_highlights(&self, conflicts: &[PolicyConflict]) {
        let has_field = |f: PolicyField| conflicts.iter().any(|c| c.fields.contains(&f));
        set_error_class(&self.base_combo, has_field(PolicyField::Base));
        set_error_class(&self.sw_vaqm, has_field(PolicyField::Vaqm));
        set_error_class(&self.sw_vapm, has_field(PolicyField::Vapm));
        set_error_class(&self.intel_combo, has_field(PolicyField::Intelligent));
        set_error_class(&self.sw_sube, has_field(PolicyField::Sube));

        if conflicts.is_empty() {
            self.policy_conflict_label.set_visible(false);
        } else {
            let text = conflicts
                .iter()
                .map(|c| c.message.as_str())
                .collect::<Vec<_>>()
                .join("\n");
            self.policy_conflict_label.set_text(&text);
            self.policy_conflict_label.set_visible(true);
        }
    }

    pub fn draft_power(&self) -> PowerConfig {
        PowerConfig {
            limits: [
                self.cpl1_scale.value().round() as u32,
                self.cpl2_scale.value().round() as u32,
            ],
        }
    }

    pub fn load_from_config(&self, cfg: &ControllerConfig) {
        self.syncing.set(true);
        if let Some(ref pol) = cfg.policy {
            let sel = pol
                .base
                .as_deref()
                .and_then(|b| PLATFORM_PROFILES.iter().position(|&p| p == b))
                .map(|i| (i + 1) as u32)
                .unwrap_or(0);
            self.base_combo.set_selected(sel);
            if let Some(v) = pol.gaming {
                self.sw_gaming.set_active(v != 0);
            }
            if let Some(v) = pol.vstp {
                self.sw_vstp.set_active(v != 0);
            }
            if let Some(v) = pol.vapm {
                self.sw_vapm.set_active(v != 0);
            }
            if let Some(v) = pol.vaqm {
                self.sw_vaqm.set_active(v != 0);
            } else if let Some(ref b) = pol.base {
                self.sw_vaqm.set_active(b == "quiet");
            }
            if let Some(v) = pol.viep {
                self.sw_viep.set_active(v != 0);
            }
            if let Some(v) = pol.vibs {
                self.sw_vibs.set_active(v != 0);
            }
            if let Some(v) = pol.intelligent {
                self.intel_combo.set_selected(v.min(2));
            }
            if let Some(v) = pol.sube {
                self.sw_sube.set_active(v != 0);
            } else if let Some(ref b) = pol.base {
                match b.as_str() {
                    "performance" => self.sw_sube.set_active(true),
                    "balanced-performance" => self.sw_sube.set_active(false),
                    _ => {}
                }
            }
            self.dirty_policy.set(true);
        }
        if let Some(ref pwr) = cfg.power {
            let w1 = pwr.limits[0].clamp(POWER_CPL1_MIN, POWER_CPL1_MAX);
            let w2 = pwr.limits[1].clamp(w1.max(POWER_CPL2_MIN), POWER_CPL2_MAX);
            self.cpl1_scale.set_value(f64::from(w1));
            self.cpl2_scale.set_value(f64::from(w2));
            self.cpl1_val.set_text(&format!("{w1} W"));
            self.cpl2_val.set_text(&format!("{w2} W"));
            self.dirty_power.set(true);
        }
        self.syncing.set(false);
        self.refresh_modified_bar();
    }

    pub fn update(&self, status: &ControllerStatus, busy: bool) {
        *self.last_status.borrow_mut() = Some(status.clone());
        self.last_busy.set(busy);

        let can_write = status.available && status.control_enabled && !busy;
        let pol = &status.policy;

        if !self.dirty_policy.get() {
            self.sync_policy_from_status(pol);
        }

        let policy_writable = can_write && !pol.dirty;
        self.base_combo.set_sensitive(policy_writable);
        self.sw_gaming.set_sensitive(policy_writable);
        self.sw_vstp.set_sensitive(policy_writable);
        self.sw_vapm.set_sensitive(policy_writable);
        self.sw_vaqm.set_sensitive(policy_writable);
        self.sw_viep.set_sensitive(policy_writable);
        self.sw_vibs.set_sensitive(policy_writable);
        self.intel_combo.set_sensitive(policy_writable);
        self.sw_sube.set_sensitive(policy_writable);

        let needs_policy_recovery =
            pol.dirty || pol.operation_error != 0 || pol.recovery_error != 0;
        self.policy_recovery_box.set_visible(needs_policy_recovery);
        self.btn_reconcile_policy
            .set_sensitive(status.available && !busy);
        self.btn_recover_policy.set_sensitive(can_write);

        // Header suffix + concise single-row technical debug readout
        let (fcmo_name, ec_cap) = pol.fcmo_interpretation();
        if status.available {
            self.policy_status_label
                .set_text(&format!("{} · {ec_cap}", pol.classification_summary()));
        } else {
            self.policy_status_label.set_text(&tr("Unavailable"));
        }

        let active_flag_names: Vec<&str> = POLICY_FLAG_NAMES
            .iter()
            .filter(|&&k| pol.flag(k))
            .map(|&k| PolicyStatus::flag_info(k).0)
            .collect();
        let flags_desc = if active_flag_names.is_empty() {
            tr("none")
        } else {
            active_flag_names.join(",")
        };
        let mut reg_line = format!(
            "FCMO 0x{:02x} ({fcmo_name} · {ec_cap}) · fn 0x{:02x}/0x{:02x} ({} → {}) · SMMC {} · SAIM {} · SMYH {} · SUBE {} · flags 0x{:04x} ({flags_desc})",
            pol.fcmo,
            pol.function,
            pol.mode,
            pol.function_interpretation(),
            pol.mode_interpretation(),
            pol.smmc_interpretation(),
            pol.saim_interpretation(),
            pol.smyh,
            pol.sube,
            pol.flags_raw,
        );
        if needs_policy_recovery {
            reg_line.push_str(&format!(
                " · {} (op: {}, rec: {})",
                if pol.dirty { "DIRTY" } else { "ERR" },
                errno_label(pol.operation_error),
                errno_label(pol.recovery_error),
            ));
        }
        self.reg_debug_row.set_subtitle(&reg_line);

        // Power status & controls
        let pwr = &status.power;
        let owner_text = if !status.available {
            tr("Unavailable")
        } else if pwr.dirty {
            tr("Dirty")
        } else if pwr.owned {
            tr("Custom")
        } else {
            tr("Firmware")
        };
        if pwr.operation_error != 0 || pwr.observation_error != 0 {
            self.power_owner_label.set_text(&format!(
                "{owner_text} · op: {}, obs: {}",
                errno_label(pwr.operation_error),
                errno_label(pwr.observation_error)
            ));
        } else {
            self.power_owner_label.set_text(&owner_text);
        }

        let fan_manual_block = status.fan.possibly_manual;
        if fan_manual_block {
            self.power_guard_label
                .set_text(&tr("Blocked while fans are in manual mode."));
            self.power_guard_label.set_visible(true);
        } else if pwr.dirty {
            self.power_guard_label.set_text(&tr(
                "Power limits changed externally. Adopt current limits first.",
            ));
            self.power_guard_label.set_visible(true);
        } else if status.available && !pwr.qualified {
            self.power_guard_label
                .set_text(&tr("Power limit writes are disabled by the driver."));
            self.power_guard_label.set_visible(true);
        } else {
            self.power_guard_label.set_visible(false);
        }

        let power_writable = can_write && pwr.qualified && !fan_manual_block && !pwr.dirty;
        self.cpl1_scale.set_sensitive(power_writable);
        self.cpl2_scale.set_sensitive(power_writable);

        let needs_power_adopt = pwr.dirty || pwr.operation_error != 0;
        self.btn_reconcile_power.set_visible(needs_power_adopt);
        self.btn_reconcile_power
            .set_sensitive(status.available && !busy);

        if !self.dirty_power.get() {
            self.sync_power_from_status(status);
        }

        self.refresh_modified_bar();
    }

    fn sync_policy_from_status(&self, pol: &PolicyStatus) {
        self.syncing.set(true);
        let sel = pol
            .inferred_base_profile()
            .and_then(|b| PLATFORM_PROFILES.iter().position(|&p| p == b))
            .map(|i| (i + 1) as u32)
            .unwrap_or(0);
        self.base_combo.set_selected(sel);
        self.sw_gaming.set_active(pol.gaming);
        self.sw_vstp.set_active(pol.flag("vstp"));
        self.sw_vapm.set_active(pol.flag("vapm"));
        self.sw_vaqm.set_active(pol.flag("vaqm"));
        self.sw_viep.set_active(pol.flag("viep"));
        self.sw_vibs.set_active(pol.flag("vibs"));
        self.intel_combo.set_selected(pol.inferred_intelligent());
        self.sw_sube.set_active(pol.sube != 0);
        self.syncing.set(false);
    }

    fn sync_power_from_status(&self, status: &ControllerStatus) {
        let w1 = status.power.limits_watts[0];
        let w2 = status.power.limits_watts[1];
        if w1 >= POWER_CPL1_MIN && w2 >= POWER_CPL2_MIN {
            self.syncing.set(true);
            self.cpl1_scale
                .set_value(f64::from(w1.clamp(POWER_CPL1_MIN, POWER_CPL1_MAX)));
            self.cpl2_scale
                .set_value(f64::from(w2.clamp(POWER_CPL2_MIN, POWER_CPL2_MAX)));
            self.cpl1_val.set_text(&format!("{w1} W"));
            self.cpl2_val.set_text(&format!("{w2} W"));
            self.syncing.set(false);
        }
    }

    fn policy_deviates(&self, pol: &PolicyStatus) -> bool {
        let live_base_sel = pol
            .inferred_base_profile()
            .and_then(|b| PLATFORM_PROFILES.iter().position(|&p| p == b))
            .map(|i| (i + 1) as u32)
            .unwrap_or(0);
        let cur_base_sel = self.base_combo.selected();
        if cur_base_sel != 0 && cur_base_sel != live_base_sel {
            return true;
        }
        self.sw_gaming.is_active() != pol.gaming
            || self.sw_vstp.is_active() != pol.flag("vstp")
            || self.sw_vapm.is_active() != pol.flag("vapm")
            || self.sw_vaqm.is_active() != pol.flag("vaqm")
            || self.sw_viep.is_active() != pol.flag("viep")
            || self.sw_vibs.is_active() != pol.flag("vibs")
            || self.intel_combo.selected().min(2) != pol.inferred_intelligent()
            || self.sw_sube.is_active() != (pol.sube != 0)
    }

    fn power_deviates(&self, status: &ControllerStatus) -> bool {
        let w1 = status.power.limits_watts[0];
        let w2 = status.power.limits_watts[1];
        if w1 < POWER_CPL1_MIN || w2 < POWER_CPL2_MIN {
            return false;
        }
        let d1 = self.cpl1_scale.value().round() as u32;
        let d2 = self.cpl2_scale.value().round() as u32;
        d1 != w1 || d2 != w2
    }

    fn refresh_modified_bar(&self) {
        let conflicts = self.policy_draft().conflicts();
        self.apply_conflict_highlights(&conflicts);

        let status_opt = self.last_status.borrow().clone();
        let Some(status) = status_opt else {
            self.modified_bar.set_error(!conflicts.is_empty());
            if conflicts.is_empty() {
                self.modified_bar.set_state(false, "", false);
            } else {
                self.modified_bar
                    .set_state(true, &tr("Conflicting policy settings"), false);
            }
            return;
        };

        let pol_changed = self.policy_deviates(&status.policy);
        let pwr_changed = self.power_deviates(&status);

        if !pol_changed {
            self.dirty_policy.set(false);
        }
        if !pwr_changed {
            self.dirty_power.set(false);
        }

        let has_conflict = !conflicts.is_empty();
        self.modified_bar.set_error(has_conflict);

        let can_write = status.available && status.control_enabled && !self.last_busy.get();
        let can_apply_pol = can_write && !status.policy.dirty && !has_conflict;
        let can_apply_pwr = can_write
            && status.power.qualified
            && !status.fan.possibly_manual
            && !status.power.dirty;

        if has_conflict {
            self.modified_bar
                .set_state(true, &tr("Conflicting policy settings"), false);
            return;
        }

        match (pol_changed, pwr_changed) {
            (true, true) => {
                self.modified_bar.set_state(
                    true,
                    &tr("Policy & power modified"),
                    can_apply_pol && can_apply_pwr,
                );
            }
            (true, false) => {
                self.modified_bar
                    .set_state(true, &tr("Thermal policy modified"), can_apply_pol);
            }
            (false, true) => {
                self.modified_bar
                    .set_state(true, &tr("Power limits modified"), can_apply_pwr);
            }
            (false, false) => {
                self.modified_bar.set_state(false, "", false);
            }
        }
    }

    fn wire_signals(&self, on_action: Rc<dyn Fn(PolicyPowerAction)>) {
        macro_rules! track_switch {
            ($sw:expr) => {{
                let p = self.clone();
                $sw.connect_active_notify(move |_| {
                    if !p.syncing.get() {
                        p.dirty_policy.set(true);
                        p.refresh_modified_bar();
                    }
                });
            }};
        }
        track_switch!(self.sw_gaming);
        track_switch!(self.sw_vstp);
        track_switch!(self.sw_vapm);
        track_switch!(self.sw_vaqm);
        track_switch!(self.sw_viep);
        track_switch!(self.sw_vibs);
        track_switch!(self.sw_sube);
        {
            let p = self.clone();
            self.base_combo.connect_selected_notify(move |combo| {
                if !p.syncing.get() {
                    // Sync base-owned switches (VAQM and SUBE for Performance/Balanced Performance)
                    // so normal base-profile switching stays valid; manual edits afterward are
                    // validated and flagged if they conflict.
                    let idx = combo.selected() as usize;
                    if idx > 0
                        && let Some(&base) = PLATFORM_PROFILES.get(idx - 1)
                    {
                        p.syncing.set(true);
                        p.sw_vaqm.set_active(base == "quiet");
                        if base == "quiet" {
                            p.intel_combo.set_selected(0);
                        }
                        match base {
                            "performance" => p.sw_sube.set_active(true),
                            "balanced-performance" => p.sw_sube.set_active(false),
                            _ => {}
                        }
                        p.syncing.set(false);
                    }
                    p.dirty_policy.set(true);
                    p.refresh_modified_bar();
                }
            });
        }
        {
            let p = self.clone();
            self.intel_combo.connect_selected_notify(move |_| {
                if !p.syncing.get() {
                    p.dirty_policy.set(true);
                    p.refresh_modified_bar();
                }
            });
        }

        // Coupled CPL1/CPL2 sliders so CPL2 >= CPL1 is always maintained
        {
            let p = self.clone();
            self.cpl1_scale.connect_value_changed(move |s| {
                let w1 = s.value().round() as u32;
                p.cpl1_val.set_text(&format!("{w1} W"));
                if !p.syncing.get() {
                    p.dirty_power.set(true);
                    if (p.cpl2_scale.value().round() as u32) < w1 {
                        p.syncing.set(true);
                        p.cpl2_scale.set_value(f64::from(w1));
                        p.syncing.set(false);
                    }
                    p.refresh_modified_bar();
                }
            });
        }
        {
            let p = self.clone();
            self.cpl2_scale.connect_value_changed(move |s| {
                let w2 = s.value().round() as u32;
                p.cpl2_val.set_text(&format!("{w2} W"));
                if !p.syncing.get() {
                    p.dirty_power.set(true);
                    if (p.cpl1_scale.value().round() as u32) > w2 {
                        p.syncing.set(true);
                        p.cpl1_scale.set_value(f64::from(w2));
                        p.syncing.set(false);
                    }
                    p.refresh_modified_bar();
                }
            });
        }

        // Recovery buttons (only shown when dirty/error)
        {
            let cb = Rc::clone(&on_action);
            self.btn_reconcile_policy.connect_clicked(move |_| {
                cb(PolicyPowerAction::ReconcilePolicy);
            });
        }
        {
            let cb = Rc::clone(&on_action);
            self.btn_recover_policy.connect_clicked(move |_| {
                cb(PolicyPowerAction::RecoverPolicy);
            });
        }
        {
            let cb = Rc::clone(&on_action);
            self.btn_reconcile_power.connect_clicked(move |_| {
                cb(PolicyPowerAction::ReconcilePower);
            });
        }

        // Floating ModifiedBar Reset & Apply
        {
            let p = self.clone();
            self.modified_bar.connect_reset(move || {
                if let Some(st) = p.last_status.borrow().clone() {
                    p.dirty_policy.set(false);
                    p.dirty_power.set(false);
                    p.sync_policy_from_status(&st.policy);
                    p.sync_power_from_status(&st);
                }
                p.refresh_modified_bar();
            });
        }
        {
            let p = self.clone();
            let cb = Rc::clone(&on_action);
            self.modified_bar.connect_apply(move || {
                let Some(st) = p.last_status.borrow().clone() else {
                    return;
                };
                let pol_changed = p.policy_deviates(&st.policy);
                let pwr_changed = p.power_deviates(&st);
                if pol_changed {
                    let Ok(pol_req) = p.draft_policy() else {
                        p.refresh_modified_bar();
                        return;
                    };
                    if pwr_changed {
                        let pw = p.draft_power();
                        cb(PolicyPowerAction::ApplyBoth {
                            policy: pol_req,
                            cpl1: pw.limits[0],
                            cpl2: pw.limits[1],
                        });
                    } else {
                        cb(PolicyPowerAction::ApplyPolicy(pol_req));
                    }
                } else if pwr_changed {
                    let pw = p.draft_power();
                    cb(PolicyPowerAction::ApplyPower {
                        cpl1: pw.limits[0],
                        cpl2: pw.limits[1],
                    });
                }
            });
        }
    }
}

fn set_error_class<W: IsA<gtk4::Widget>>(w: &W, active: bool) {
    if active {
        w.add_css_class("error");
    } else {
        w.remove_css_class("error");
    }
}

fn build_watt_row(
    title: &str,
    min_w: u32,
    max_w: u32,
    init_w: u32,
) -> (adw::ActionRow, Scale, Label) {
    let row = adw::ActionRow::builder().title(title).build();
    let scale = Scale::with_range(
        Orientation::Horizontal,
        f64::from(min_w),
        f64::from(max_w),
        1.0,
    );
    scale.set_draw_value(false);
    scale.set_size_request(210, -1);
    scale.set_hexpand(true);
    scale.set_valign(Align::Center);
    scale.set_value(f64::from(init_w));
    let val = Label::builder()
        .label(format!("{init_w} W"))
        .width_chars(6)
        .xalign(1.0)
        .valign(Align::Center)
        .build();
    val.add_css_class("numeric");
    row.add_suffix(&scale);
    row.add_suffix(&val);
    (row, scale, val)
}
