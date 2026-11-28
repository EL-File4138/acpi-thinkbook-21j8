// SPDX-License-Identifier: GPL-2.0-only

use crate::i18n::tr;
use crate::model::{ControllerConfig, ControllerStatus};
use crate::presets::{PresetStore, UserPreset, validate_preset_name};
use gtk4::prelude::*;
use libadwaita as adw;
use libadwaita::prelude::*;
use std::cell::RefCell;
use std::rc::Rc;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SnapshotSource {
    LiveHardware,
    EditorDrafts,
}

#[derive(Debug, Clone)]
pub enum PersistenceAction {
    LoadPresetIntoEditor(UserPreset),
    ApplyConfigNow(ControllerConfig),
    SaveSystemConfig {
        source: SnapshotSource,
        include_power: bool,
    },
    RestoreSystemConfig,
    ClearSystemConfig,
    SaveUserPreset {
        name: String,
        source: SnapshotSource,
        include_power: bool,
    },
    DeleteUserPreset(String),
}

#[derive(Clone)]
pub struct PersistencePage {
    root: gtk4::ScrolledWindow,
    // User presets UI
    preset_name_row: adw::EntryRow,
    preset_source_row: adw::ComboRow,
    preset_power_row: adw::SwitchRow,
    preset_error_label: gtk4::Label,
    preset_save_btn: gtk4::Button,
    preset_list: gtk4::ListBox,
    preset_path_label: gtk4::Label,
    // System saved config UI
    sys_status_label: gtk4::Label,
    sys_json_buffer: gtk4::TextBuffer,
    sys_save_live_btn: gtk4::Button,
    sys_save_draft_btn: gtk4::Button,
    sys_restore_btn: gtk4::Button,
    sys_clear_btn: gtk4::Button,
    on_action: Rc<dyn Fn(PersistenceAction)>,
    last_available: Rc<RefCell<bool>>,
    last_control_enabled: Rc<RefCell<bool>>,
}

impl PersistencePage {
    pub fn new(on_action: Rc<dyn Fn(PersistenceAction)>) -> Self {
        let content = gtk4::Box::new(gtk4::Orientation::Vertical, 18);
        content.set_margin_top(18);
        content.set_margin_bottom(24);
        content.set_margin_start(18);
        content.set_margin_end(18);

        let clamp = adw::Clamp::new();
        clamp.set_maximum_size(960);
        clamp.set_tightening_threshold(600);
        clamp.set_child(Some(&content));

        let root = gtk4::ScrolledWindow::new();
        root.set_hscrollbar_policy(gtk4::PolicyType::Never);
        root.set_child(Some(&clamp));

        let last_available = Rc::new(RefCell::new(false));
        let last_control_enabled = Rc::new(RefCell::new(false));

        // ==================== 1. User Named Presets ====================
        let preset_group = adw::PreferencesGroup::new();
        preset_group.set_title(&tr("User Presets"));
        let preset_path_label = gtk4::Label::new(Some("~/.config/thinkbook-21j8/presets.json"));
        preset_path_label.add_css_class("caption");
        preset_path_label.add_css_class("dim-label");
        preset_path_label.set_ellipsize(gtk4::pango::EllipsizeMode::Middle);
        preset_group.set_header_suffix(Some(&preset_path_label));

        let preset_name_row = adw::EntryRow::new();
        preset_name_row.set_title(&tr("Preset name"));
        preset_group.add(&preset_name_row);

        let src_items = [tr("Editor drafts"), tr("Live hardware")];
        let src_refs: Vec<&str> = src_items.iter().map(|s| s.as_str()).collect();
        let source_model = gtk4::StringList::new(&src_refs);
        let preset_source_row = adw::ComboRow::new();
        preset_source_row.set_title(&tr("Source"));
        preset_source_row.set_model(Some(&source_model));
        preset_group.add(&preset_source_row);

        let preset_power_row = adw::SwitchRow::new();
        preset_power_row.set_title(&tr("Include CPU power limits"));
        preset_power_row.set_subtitle(&tr("Omitted in Manual fan mode"));
        preset_power_row.set_active(true);
        preset_group.add(&preset_power_row);

        let preset_error_label = gtk4::Label::new(None);
        preset_error_label.add_css_class("error");
        preset_error_label.add_css_class("caption");
        preset_error_label.set_halign(gtk4::Align::Start);
        preset_error_label.set_margin_top(6);
        preset_error_label.set_visible(false);
        preset_group.add(&preset_error_label);

        let save_preset_bar = gtk4::Box::new(gtk4::Orientation::Horizontal, 8);
        save_preset_bar.set_halign(gtk4::Align::End);
        save_preset_bar.set_margin_top(8);
        let preset_save_btn = gtk4::Button::with_label(&tr("Save Preset"));
        preset_save_btn.add_css_class("suggested-action");
        preset_save_btn.set_sensitive(false);
        save_preset_bar.append(&preset_save_btn);
        preset_group.add(&save_preset_bar);

        let preset_list = gtk4::ListBox::new();
        preset_list.add_css_class("boxed-list");
        preset_list.set_selection_mode(gtk4::SelectionMode::None);
        preset_list.set_margin_top(12);
        preset_group.add(&preset_list);

        content.append(&preset_group);

        // ==================== 2. System Boot & Resume Configuration ====================
        let sys_group = adw::PreferencesGroup::new();
        sys_group.set_title(&gtk4::glib::markup_escape_text(&tr(
            "Boot & Resume Configuration",
        )));
        sys_group.set_description(Some("/etc/thinkbook-21j8/controller.json"));
        let sys_status_label = gtk4::Label::new(Some(&tr("Not saved")));
        sys_status_label.add_css_class("dim-label");
        sys_status_label.add_css_class("caption");
        sys_group.set_header_suffix(Some(&sys_status_label));

        let sys_json_buffer = gtk4::TextBuffer::new(None);
        let json_view = gtk4::TextView::with_buffer(&sys_json_buffer);
        json_view.set_editable(false);
        json_view.set_cursor_visible(false);
        json_view.set_monospace(true);
        json_view.set_top_margin(10);
        json_view.set_bottom_margin(10);
        json_view.set_left_margin(12);
        json_view.set_right_margin(12);

        let json_scroll = gtk4::ScrolledWindow::new();
        json_scroll.set_min_content_height(170);
        json_scroll.set_max_content_height(260);
        json_scroll.add_css_class("card");
        json_scroll.set_child(Some(&json_view));
        sys_group.add(&json_scroll);

        let sys_actions = gtk4::Box::new(gtk4::Orientation::Horizontal, 8);
        sys_actions.set_margin_top(10);
        let sys_clear_btn = gtk4::Button::with_label(&tr("Clear"));
        sys_clear_btn.add_css_class("destructive-action");
        let sys_restore_btn = gtk4::Button::with_label(&tr("Apply Saved"));
        let spacer = gtk4::Box::new(gtk4::Orientation::Horizontal, 0);
        spacer.set_hexpand(true);
        let sys_save_live_btn = gtk4::Button::with_label(&tr("Save Live"));
        let sys_save_draft_btn = gtk4::Button::with_label(&tr("Save Drafts"));
        sys_save_draft_btn.add_css_class("suggested-action");

        sys_actions.append(&sys_clear_btn);
        sys_actions.append(&sys_restore_btn);
        sys_actions.append(&spacer);
        sys_actions.append(&sys_save_live_btn);
        sys_actions.append(&sys_save_draft_btn);
        sys_group.add(&sys_actions);

        content.append(&sys_group);

        let page = Self {
            root,
            preset_name_row,
            preset_source_row,
            preset_power_row,
            preset_error_label,
            preset_save_btn,
            preset_list,
            preset_path_label,
            sys_status_label,
            sys_json_buffer,
            sys_save_live_btn,
            sys_save_draft_btn,
            sys_restore_btn,
            sys_clear_btn,
            on_action,
            last_available,
            last_control_enabled,
        };

        page.wire_signals();
        page
    }

    pub fn widget(&self) -> &gtk4::ScrolledWindow {
        &self.root
    }

    pub fn update_status(&self, status: &ControllerStatus, busy: bool) {
        *self.last_available.borrow_mut() = status.available;
        *self.last_control_enabled.borrow_mut() = status.control_enabled;

        let can_manage = !busy;
        self.sys_save_live_btn
            .set_sensitive(status.available && can_manage);
        self.sys_save_draft_btn.set_sensitive(can_manage);
        self.sys_restore_btn
            .set_sensitive(status.available && status.control_enabled && can_manage);
        self.sys_clear_btn.set_sensitive(can_manage);
    }

    pub fn update_saved_system_json(&self, raw: &str) {
        if raw.trim().is_empty() {
            self.sys_status_label
                .set_label(&tr("No saved configuration"));
            self.sys_json_buffer
                .set_text(&tr("// No /etc/thinkbook-21j8/controller.json saved yet."));
            self.sys_restore_btn.set_sensitive(false);
            self.sys_clear_btn.set_sensitive(false);
        } else {
            let summary = ControllerConfig::parse_json(raw)
                .map(|c| c.summary())
                .unwrap_or_else(|_| tr("Saved JSON present"));
            self.sys_status_label.set_label(&summary);
            self.sys_json_buffer.set_text(raw);
        }
    }

    pub fn update_presets(&self, store: Option<&PresetStore>, load_error: Option<&str>) {
        while let Some(child) = self.preset_list.first_child() {
            self.preset_list.remove(&child);
        }

        if let Some(err) = load_error {
            let row = adw::ActionRow::new();
            row.set_title(&tr("Preset Store Error"));
            row.set_subtitle(err);
            row.add_css_class("error");
            self.preset_list.append(&row);
            return;
        }

        let Some(store) = store else {
            return;
        };
        self.preset_path_label
            .set_label(&store.path().display().to_string());

        if store.presets().is_empty() {
            let row = adw::ActionRow::new();
            row.set_title(&tr("No presets saved"));
            self.preset_list.append(&row);
            return;
        }

        let can_apply = *self.last_available.borrow() && *self.last_control_enabled.borrow();
        for preset in store.presets() {
            let row = adw::ActionRow::new();
            row.set_title(&preset.name);
            row.set_subtitle(&preset.config.summary());

            let btn_box = gtk4::Box::new(gtk4::Orientation::Horizontal, 6);
            btn_box.set_valign(gtk4::Align::Center);

            let load_btn = gtk4::Button::with_label(&tr("Load"));
            load_btn.set_tooltip_text(Some(&tr(
                "Load into the Fans and Policy & Power tabs without changing hardware",
            )));
            let apply_btn = gtk4::Button::with_label(&tr("Apply"));
            apply_btn.add_css_class("suggested-action");
            apply_btn.set_tooltip_text(Some(&tr("Apply this preset directly to hardware")));
            apply_btn.set_sensitive(can_apply);
            let del_btn = gtk4::Button::from_icon_name("user-trash-symbolic");
            del_btn.add_css_class("flat");
            del_btn.set_tooltip_text(Some(&tr("Delete preset")));

            {
                let cb = Rc::clone(&self.on_action);
                let p_clone = preset.clone();
                load_btn.connect_clicked(move |_| {
                    cb(PersistenceAction::LoadPresetIntoEditor(p_clone.clone()));
                });
            }
            {
                let cb = Rc::clone(&self.on_action);
                let cfg_clone = preset.config.clone();
                apply_btn.connect_clicked(move |_| {
                    cb(PersistenceAction::ApplyConfigNow(cfg_clone.clone()));
                });
            }
            {
                let cb = Rc::clone(&self.on_action);
                let name_clone = preset.name.clone();
                del_btn.connect_clicked(move |_| {
                    cb(PersistenceAction::DeleteUserPreset(name_clone.clone()));
                });
            }

            btn_box.append(&load_btn);
            btn_box.append(&apply_btn);
            btn_box.append(&del_btn);
            row.add_suffix(&btn_box);
            self.preset_list.append(&row);
        }
    }

    pub fn clear_preset_name_entry(&self) {
        self.preset_name_row.set_text("");
    }

    fn current_source(&self) -> SnapshotSource {
        if self.preset_source_row.selected() == 1 {
            SnapshotSource::LiveHardware
        } else {
            SnapshotSource::EditorDrafts
        }
    }

    fn wire_signals(&self) {
        // Real-time preset name validation
        {
            let p = self.clone();
            self.preset_name_row.connect_changed(move |entry| {
                let raw = entry.text();
                if raw.is_empty() {
                    p.preset_error_label.set_visible(false);
                    p.preset_save_btn.set_sensitive(false);
                    return;
                }
                match validate_preset_name(&raw) {
                    Ok(_) => {
                        p.preset_error_label.set_visible(false);
                        p.preset_save_btn.set_sensitive(true);
                    }
                    Err(msg) => {
                        p.preset_error_label.set_label(&msg);
                        p.preset_error_label.set_visible(true);
                        p.preset_save_btn.set_sensitive(false);
                    }
                }
            });
        }

        // Save user preset
        {
            let p = self.clone();
            self.preset_save_btn.connect_clicked(move |_| {
                let raw = p.preset_name_row.text().to_string();
                match validate_preset_name(&raw) {
                    Ok(name) => {
                        (p.on_action)(PersistenceAction::SaveUserPreset {
                            name,
                            source: p.current_source(),
                            include_power: p.preset_power_row.is_active(),
                        });
                    }
                    Err(msg) => {
                        p.preset_error_label.set_label(&msg);
                        p.preset_error_label.set_visible(true);
                    }
                }
            });
        }

        // System persistence buttons
        {
            let p = self.clone();
            self.sys_save_live_btn.connect_clicked(move |_| {
                (p.on_action)(PersistenceAction::SaveSystemConfig {
                    source: SnapshotSource::LiveHardware,
                    include_power: p.preset_power_row.is_active(),
                });
            });
        }
        {
            let p = self.clone();
            self.sys_save_draft_btn.connect_clicked(move |_| {
                (p.on_action)(PersistenceAction::SaveSystemConfig {
                    source: SnapshotSource::EditorDrafts,
                    include_power: p.preset_power_row.is_active(),
                });
            });
        }
        {
            let cb = Rc::clone(&self.on_action);
            self.sys_restore_btn.connect_clicked(move |_| {
                cb(PersistenceAction::RestoreSystemConfig);
            });
        }
        {
            let cb = Rc::clone(&self.on_action);
            self.sys_clear_btn.connect_clicked(move |_| {
                cb(PersistenceAction::ClearSystemConfig);
            });
        }
    }
}
