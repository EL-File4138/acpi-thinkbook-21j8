// SPDX-License-Identifier: GPL-2.0-only

use crate::dbus::{ControllerClient, DbusError, DbusErrorKind};
use crate::i18n::{tr, tr_fmt};
use crate::model::{
    APP_ID, ControllerConfig, ControllerStatus, PolicyRequest, TelemetryHistory, TelemetrySample,
    profile_display_name,
};
use crate::prefs::{ColorSchemePref, HISTORY_WINDOWS_S, POLL_INTERVALS_MS, UiPrefs};
use crate::presets::PresetStore;
use crate::sys_telemetry::SystemTelemetrySampler;
use crate::ui::fans::{FanAction, FanDraftMode, FansPage};
use crate::ui::overview::OverviewPage;
use crate::ui::persistence::{PersistenceAction, PersistencePage, SnapshotSource};
use crate::ui::policy_power::{PolicyPowerAction, PolicyPowerPage};
use gtk4::gio;
use gtk4::glib;
use gtk4::prelude::*;
use libadwaita as adw;
use libadwaita::prelude::*;
use std::cell::{Cell, RefCell};
use std::rc::Rc;
use std::time::Duration;

struct AppCore {
    use_session_bus: bool,
    toast_overlay: adw::ToastOverlay,
    view_stack: adw::ViewStack,
    control_btn: gtk4::ToggleButton,
    syncing_control_btn: Cell<bool>,
    // Banners
    banner_daemon: adw::Banner,
    banner_unavailable: adw::Banner,
    banner_readonly: adw::Banner,
    banner_safety: adw::Banner,
    banner_policy_dirty: adw::Banner,
    banner_power_dirty: adw::Banner,
    // Pages
    overview: OverviewPage,
    fans: FansPage,
    policy_power: PolicyPowerPage,
    persistence: PersistencePage,
    // State
    client: RefCell<Option<ControllerClient>>,
    status: RefCell<ControllerStatus>,
    sys_sampler: RefCell<SystemTelemetrySampler>,
    history: Rc<RefCell<TelemetryHistory>>,
    prefs: RefCell<UiPrefs>,
    poll_source: RefCell<Option<glib::SourceId>>,
    preset_store: RefCell<Option<PresetStore>>,
    preset_load_err: RefCell<Option<String>>,
    busy: Cell<bool>,
    poll_in_flight: Cell<bool>,
    poll_ticks: Cell<u32>,
    daemon_error: RefCell<Option<String>>,
}

pub fn build_window(app: &adw::Application, use_session_bus: bool) -> adw::ApplicationWindow {
    let window = adw::ApplicationWindow::builder()
        .application(app)
        .title(tr("ThinkBook 21J8 Controller"))
        .default_width(1060)
        .default_height(820)
        .width_request(560)
        .height_request(480)
        .build();

    let view_stack = adw::ViewStack::new();
    let view_switcher = adw::ViewSwitcher::builder()
        .stack(&view_stack)
        .policy(adw::ViewSwitcherPolicy::Wide)
        .build();
    let switcher_bar = adw::ViewSwitcherBar::builder().stack(&view_stack).build();

    let header = adw::HeaderBar::new();
    header.set_title_widget(Some(&view_switcher));

    let control_btn = gtk4::ToggleButton::builder()
        .icon_name("changes-prevent-symbolic")
        .tooltip_text(tr("Enable hardware write control"))
        .sensitive(false)
        .build();
    header.pack_start(&control_btn);

    let primary_menu = gio::Menu::new();
    let prefs_section = gio::Menu::new();
    prefs_section.append(Some(&tr("_Preferences")), Some("win.preferences"));
    primary_menu.append_section(None, &prefs_section);
    let about_section = gio::Menu::new();
    about_section.append(
        Some(&tr("_About ThinkBook 21J8 Controller")),
        Some("win.about"),
    );
    primary_menu.append_section(None, &about_section);

    let menu_btn = gtk4::MenuButton::builder()
        .icon_name("open-menu-symbolic")
        .menu_model(&primary_menu)
        .primary(true)
        .tooltip_text(tr("Main Menu"))
        .build();
    header.pack_end(&menu_btn);

    let refresh_btn = gtk4::Button::from_icon_name("view-refresh-symbolic");
    refresh_btn.set_tooltip_text(Some(&tr("Refresh")));
    header.pack_end(&refresh_btn);

    // Narrow-window breakpoint switches header switcher to bottom bar
    let bp = adw::Breakpoint::new(adw::BreakpointCondition::new_length(
        adw::BreakpointConditionLengthType::MaxWidth,
        680.0,
        adw::LengthUnit::Px,
    ));
    let bar_bp = switcher_bar.clone();
    let hdr_bp = header.clone();
    let sw_bp = view_switcher.clone();
    let title_lbl = adw::WindowTitle::new("ThinkBook 21J8", "");
    let title_bp = title_lbl.clone();
    bp.connect_apply(move |_| {
        bar_bp.set_reveal(true);
        hdr_bp.set_title_widget(Some(&title_bp));
    });
    let bar_unbp = switcher_bar.clone();
    let hdr_unbp = header.clone();
    bp.connect_unapply(move |_| {
        bar_unbp.set_reveal(false);
        hdr_unbp.set_title_widget(Some(&sw_bp));
    });
    window.add_breakpoint(bp);

    // Banners
    let banner_daemon = adw::Banner::new(&tr("Daemon unavailable"));
    banner_daemon.set_button_label(Some(&tr("Reconnect")));

    let banner_unavailable = adw::Banner::new(&tr("Controller driver not loaded"));

    let banner_readonly = adw::Banner::new(&tr("Read-only mode (enable_control=0)"));
    banner_readonly.set_button_label(Some(&tr("Enable Control")));

    let banner_safety = adw::Banner::new(&tr("Thermal safety override active"));
    banner_safety.set_button_label(Some(&tr("Use Automatic")));

    let banner_policy_dirty = adw::Banner::new(&tr("Thermal policy changed externally"));
    banner_policy_dirty.set_button_label(Some(&tr("Adopt")));

    let banner_power_dirty = adw::Banner::new(&tr("Power limits changed externally"));
    banner_power_dirty.set_button_label(Some(&tr("Adopt")));

    let main_vbox = gtk4::Box::new(gtk4::Orientation::Vertical, 0);
    main_vbox.append(&banner_daemon);
    main_vbox.append(&banner_unavailable);
    main_vbox.append(&banner_readonly);
    main_vbox.append(&banner_safety);
    main_vbox.append(&banner_policy_dirty);
    main_vbox.append(&banner_power_dirty);
    main_vbox.append(&view_stack);
    view_stack.set_vexpand(true);

    let toast_overlay = adw::ToastOverlay::new();
    toast_overlay.set_child(Some(&main_vbox));

    let toolbar_view = adw::ToolbarView::new();
    toolbar_view.add_top_bar(&header);
    toolbar_view.set_content(Some(&toast_overlay));
    toolbar_view.add_bottom_bar(&switcher_bar);
    window.set_content(Some(&toolbar_view));

    let initial_prefs = UiPrefs::load_default();
    apply_color_scheme(initial_prefs.color_scheme);
    let history = Rc::new(RefCell::new(TelemetryHistory::new(
        initial_prefs.history_capacity(),
    )));

    // Late-bound core reference for page callbacks
    let core_slot: Rc<RefCell<Option<Rc<AppCore>>>> = Rc::new(RefCell::new(None));

    let on_profile_select: Rc<dyn Fn(String)> = {
        let slot = Rc::clone(&core_slot);
        Rc::new(move |profile| {
            if let Some(core) = slot.borrow().as_ref().cloned() {
                spawn_set_profile(core, profile);
            }
        })
    };

    let on_fan_action: Rc<dyn Fn(FanAction)> = {
        let slot = Rc::clone(&core_slot);
        Rc::new(move |action| {
            if let Some(core) = slot.borrow().as_ref().cloned() {
                spawn_fan_action(core, action);
            }
        })
    };

    let on_policy_power_action: Rc<dyn Fn(PolicyPowerAction)> = {
        let slot = Rc::clone(&core_slot);
        Rc::new(move |action| {
            if let Some(core) = slot.borrow().as_ref().cloned() {
                spawn_policy_power_action(core, action);
            }
        })
    };

    let on_persistence_action: Rc<dyn Fn(PersistenceAction)> = {
        let slot = Rc::clone(&core_slot);
        Rc::new(move |action| {
            if let Some(core) = slot.borrow().as_ref().cloned() {
                handle_persistence_action(core, action);
            }
        })
    };

    let overview = OverviewPage::new(Rc::clone(&history), on_profile_select);
    let fans = FansPage::new(on_fan_action);
    let policy_power = PolicyPowerPage::new(on_policy_power_action);
    let persistence = PersistencePage::new(on_persistence_action);

    let p_ov = view_stack.add_titled(overview.widget(), Some("overview"), &tr("Overview"));
    p_ov.set_icon_name(Some("utilities-system-monitor-symbolic"));

    let p_fans = view_stack.add_titled(fans.widget(), Some("fans"), &tr("Fans"));
    p_fans.set_icon_name(Some("weather-windy-symbolic"));

    let p_pp = view_stack.add_titled(
        policy_power.widget(),
        Some("policy_power"),
        &tr("Policy & Power"),
    );
    p_pp.set_icon_name(Some("power-profile-balanced-symbolic"));

    let p_pers = view_stack.add_titled(
        persistence.widget(),
        Some("persistence"),
        &tr("Presets & Boot"),
    );
    p_pers.set_icon_name(Some("document-save-symbolic"));

    let (preset_store, preset_load_err) = match PresetStore::load_default() {
        Ok(store) => (Some(store), None),
        Err(e) => (None, Some(e)),
    };

    overview.apply_prefs(&initial_prefs);

    let core = Rc::new(AppCore {
        use_session_bus,
        toast_overlay,
        view_stack,
        control_btn,
        syncing_control_btn: Cell::new(false),
        banner_daemon,
        banner_unavailable,
        banner_readonly,
        banner_safety,
        banner_policy_dirty,
        banner_power_dirty,
        overview,
        fans,
        policy_power,
        persistence,
        client: RefCell::new(None),
        status: RefCell::new(ControllerStatus::default()),
        sys_sampler: RefCell::new(SystemTelemetrySampler::new()),
        history,
        prefs: RefCell::new(initial_prefs),
        poll_source: RefCell::new(None),
        preset_store: RefCell::new(preset_store),
        preset_load_err: RefCell::new(preset_load_err),
        busy: Cell::new(false),
        poll_in_flight: Cell::new(false),
        poll_ticks: Cell::new(0),
        daemon_error: RefCell::new(None),
    });

    *core_slot.borrow_mut() = Some(Rc::clone(&core));

    // Standard GNOME window actions: Preferences (Ctrl+,) and About
    {
        let action_prefs = gio::SimpleAction::new("preferences", None);
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        action_prefs.connect_activate(move |_, _| {
            if let Some(win) = weak_win.upgrade() {
                present_preferences_dialog(&win, Rc::clone(&c));
            }
        });
        window.add_action(&action_prefs);
        app.set_accels_for_action("win.preferences", &["<Primary>comma"]);

        let action_about = gio::SimpleAction::new("about", None);
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        action_about.connect_activate(move |_, _| {
            if let Some(win) = weak_win.upgrade() {
                present_about_dialog(&win, &c);
            }
        });
        window.add_action(&action_about);
    }

    // Initial preset list render
    core.persistence.update_presets(
        core.preset_store.borrow().as_ref(),
        core.preset_load_err.borrow().as_deref(),
    );

    // Wire header & banner buttons
    {
        let c = Rc::clone(&core);
        core.control_btn.connect_toggled(move |btn| {
            if c.syncing_control_btn.get() {
                return;
            }
            let want = btn.is_active();
            spawn_set_control_enabled(Rc::clone(&c), want);
        });
    }
    {
        let c = Rc::clone(&core);
        core.banner_readonly.connect_button_clicked(move |_| {
            spawn_set_control_enabled(Rc::clone(&c), true);
        });
    }
    {
        let c = Rc::clone(&core);
        refresh_btn.connect_clicked(move |_| {
            spawn_full_refresh(Rc::clone(&c), true);
        });
    }
    {
        let c = Rc::clone(&core);
        core.banner_daemon.connect_button_clicked(move |_| {
            spawn_connect_and_load(Rc::clone(&c));
        });
    }
    {
        let c = Rc::clone(&core);
        core.banner_safety.connect_button_clicked(move |_| {
            spawn_fan_action(Rc::clone(&c), FanAction::SetAutomatic);
        });
    }
    {
        let c = Rc::clone(&core);
        core.banner_policy_dirty.connect_button_clicked(move |_| {
            spawn_policy_power_action(Rc::clone(&c), PolicyPowerAction::ReconcilePolicy);
        });
    }
    {
        let c = Rc::clone(&core);
        core.banner_power_dirty.connect_button_clicked(move |_| {
            spawn_policy_power_action(Rc::clone(&c), PolicyPowerAction::ReconcilePower);
        });
    }

    // Start initial connection & configurable periodic polling
    spawn_connect_and_load(Rc::clone(&core));
    restart_poll_timer(&window, Rc::clone(&core));

    window
}

fn apply_color_scheme(pref: ColorSchemePref) {
    let sm = adw::StyleManager::default();
    sm.set_color_scheme(match pref {
        ColorSchemePref::System => adw::ColorScheme::Default,
        ColorSchemePref::Light => adw::ColorScheme::ForceLight,
        ColorSchemePref::Dark => adw::ColorScheme::ForceDark,
    });
}

fn restart_poll_timer(window: &adw::ApplicationWindow, core: Rc<AppCore>) {
    if let Some(old) = core.poll_source.borrow_mut().take() {
        old.remove();
    }
    let interval_ms = core.prefs.borrow().poll_interval_ms.max(250);
    let weak_win = window.downgrade();
    let c = Rc::clone(&core);
    let id = glib::timeout_add_local(Duration::from_millis(u64::from(interval_ms)), move || {
        let Some(win) = weak_win.upgrade() else {
            return glib::ControlFlow::Break;
        };
        if win.is_visible() && win.is_mapped() {
            let tick = c.poll_ticks.get().wrapping_add(1);
            c.poll_ticks.set(tick);
            // Full status every ~2 s (or every tick when interval >= 2 s), light telemetry in between
            let full_every = (2000 / interval_ms).max(1);
            if tick.is_multiple_of(full_every) {
                spawn_full_refresh(Rc::clone(&c), false);
            } else {
                spawn_telemetry_refresh(Rc::clone(&c));
            }
        }
        glib::ControlFlow::Continue
    });
    *core.poll_source.borrow_mut() = Some(id);
}

fn present_about_dialog(window: &adw::ApplicationWindow, core: &AppCore) {
    let st = core.status.borrow();
    let (fcmo_name, ec_cap) = st.policy.fcmo_interpretation();
    let debug_info = format!(
        "Application: {} {}\n\
         Bus: {}\n\
         Driver available: {}\n\
         Control enabled: {}\n\
         Profile: {} (FCMO 0x{:02x}: {}, {})\n\
         Fan mode: {} (Fan 1: {} RPM, Fan 2: {} RPM)\n\
         Power limits: CPL1 {} W / CPL2 {} W (owned={}, dirty={})\n",
        APP_ID,
        env!("CARGO_PKG_VERSION"),
        if core.use_session_bus {
            "session"
        } else {
            "system"
        },
        st.available,
        st.control_enabled,
        st.policy.platform_profile,
        st.policy.fcmo,
        fcmo_name,
        ec_cap,
        st.fan.mode,
        st.fan.rpm[0],
        st.fan.rpm[1],
        st.power.limits_watts[0],
        st.power.limits_watts[1],
        st.power.owned,
        st.power.dirty,
    );

    let about = adw::AboutDialog::builder()
        .application_name(tr("ThinkBook 21J8 Controller"))
        .application_icon(APP_ID)
        .version(env!("CARGO_PKG_VERSION"))
        .developer_name("EL_File4138")
        .license_type(gtk4::License::Gpl20Only)
        .comments(tr(
            "Fan, thermal policy, and CPU power limit controller for Lenovo ThinkBook 16p Gen 4 (21J8).",
        ))
        .debug_info(debug_info)
        .debug_info_filename("thinkbook-21j8-diagnostics.txt")
        .build();
    about.present(Some(window));
}

fn present_preferences_dialog(window: &adw::ApplicationWindow, core: Rc<AppCore>) {
    let cur = core.prefs.borrow().clone();

    let dialog = adw::PreferencesDialog::builder()
        .title(tr("Preferences"))
        .build();

    let page = adw::PreferencesPage::new();

    // Group 1: Live Telemetry
    let tel_group = adw::PreferencesGroup::builder()
        .title(tr("Live Telemetry"))
        .build();

    let poll_idx = POLL_INTERVALS_MS
        .iter()
        .position(|&v| v == cur.poll_interval_ms)
        .unwrap_or(1) as u32;
    let poll_items = [tr("0.5 s"), tr("1 s"), tr("2 s"), tr("5 s")];
    let poll_refs: Vec<&str> = poll_items.iter().map(|s| s.as_str()).collect();
    let poll_row = adw::ComboRow::builder()
        .title(tr("Refresh interval"))
        .subtitle(tr(
            "How often telemetry is sampled while the window is visible",
        ))
        .model(&gtk4::StringList::new(&poll_refs))
        .selected(poll_idx)
        .build();

    let hist_idx = HISTORY_WINDOWS_S
        .iter()
        .position(|&v| v == cur.history_seconds)
        .unwrap_or(1) as u32;
    let hist_items = [tr("30 s"), tr("60 s"), tr("2 min"), tr("5 min")];
    let hist_refs: Vec<&str> = hist_items.iter().map(|s| s.as_str()).collect();
    let hist_row = adw::ComboRow::builder()
        .title(tr("History window"))
        .subtitle(tr("Time span kept in the live telemetry chart"))
        .model(&gtk4::StringList::new(&hist_refs))
        .selected(hist_idx)
        .build();

    let fill_row = adw::SwitchRow::builder()
        .title(tr("Show area fill"))
        .subtitle(tr("Fill translucent gradients under chart curves"))
        .active(cur.show_area_fill)
        .build();

    let anim_row = adw::SwitchRow::builder()
        .title(tr("Animate fans and airflow"))
        .subtitle(tr(
            "Rotate fan blades and animate airflow on the thermal map",
        ))
        .active(cur.animate_fans)
        .build();

    tel_group.add(&poll_row);
    tel_group.add(&hist_row);
    tel_group.add(&fill_row);
    tel_group.add(&anim_row);
    page.add(&tel_group);

    // Group 2: Appearance
    let app_group = adw::PreferencesGroup::builder()
        .title(tr("Appearance"))
        .build();
    let scheme_items = [tr("System"), tr("Light"), tr("Dark")];
    let scheme_refs: Vec<&str> = scheme_items.iter().map(|s| s.as_str()).collect();
    let scheme_row = adw::ComboRow::builder()
        .title(tr("Color scheme"))
        .model(&gtk4::StringList::new(&scheme_refs))
        .selected(cur.color_scheme.to_index())
        .build();
    app_group.add(&scheme_row);
    page.add(&app_group);

    dialog.add(&page);

    fn apply_and_save(
        win: &adw::ApplicationWindow,
        c: &Rc<AppCore>,
        new_prefs: UiPrefs,
        restart_timer: bool,
    ) {
        *c.prefs.borrow_mut() = new_prefs.clone();
        apply_color_scheme(new_prefs.color_scheme);
        c.history
            .borrow_mut()
            .set_capacity(new_prefs.history_capacity());
        c.overview.apply_prefs(&new_prefs);
        if restart_timer {
            restart_poll_timer(win, Rc::clone(c));
        }
        let _ = new_prefs.save_default();
    }

    {
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        poll_row.connect_selected_notify(move |r| {
            let Some(win) = weak_win.upgrade() else {
                return;
            };
            let mut p = c.prefs.borrow().clone();
            p.poll_interval_ms = POLL_INTERVALS_MS
                .get(r.selected() as usize)
                .copied()
                .unwrap_or(1000);
            apply_and_save(&win, &c, p, true);
        });
    }
    {
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        hist_row.connect_selected_notify(move |r| {
            let Some(win) = weak_win.upgrade() else {
                return;
            };
            let mut p = c.prefs.borrow().clone();
            p.history_seconds = HISTORY_WINDOWS_S
                .get(r.selected() as usize)
                .copied()
                .unwrap_or(60);
            apply_and_save(&win, &c, p, false);
        });
    }
    {
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        fill_row.connect_active_notify(move |sw| {
            let Some(win) = weak_win.upgrade() else {
                return;
            };
            let mut p = c.prefs.borrow().clone();
            p.show_area_fill = sw.is_active();
            apply_and_save(&win, &c, p, false);
        });
    }
    {
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        anim_row.connect_active_notify(move |sw| {
            let Some(win) = weak_win.upgrade() else {
                return;
            };
            let mut p = c.prefs.borrow().clone();
            p.animate_fans = sw.is_active();
            apply_and_save(&win, &c, p, false);
        });
    }
    {
        let weak_win = window.downgrade();
        let c = Rc::clone(&core);
        scheme_row.connect_selected_notify(move |r| {
            let Some(win) = weak_win.upgrade() else {
                return;
            };
            let mut p = c.prefs.borrow().clone();
            p.color_scheme = ColorSchemePref::from_index(r.selected());
            apply_and_save(&win, &c, p, false);
        });
    }

    dialog.present(Some(window));
}

fn format_dbus_error(err: &DbusError) -> String {
    match err.kind {
        DbusErrorKind::Unauthorized => tr("Authorization denied"),
        DbusErrorKind::ControlDisabled => tr("Read-only mode active (enable_control=0)"),
        DbusErrorKind::DirtyState => tr("State changed externally — adopt first"),
        DbusErrorKind::Busy => tr_fmt("Busy: {msg}", &[("msg", &err.message)]),
        DbusErrorKind::Unavailable => tr("Controller driver not loaded"),
        DbusErrorKind::DaemonUnavailable => {
            tr_fmt("Daemon unavailable: {msg}", &[("msg", &err.message)])
        }
        DbusErrorKind::InvalidArgument => {
            tr_fmt("Invalid setting: {msg}", &[("msg", &err.message)])
        }
        DbusErrorKind::Failed => err.message.clone(),
    }
}

fn show_toast(core: &AppCore, msg: &str) {
    let toast = adw::Toast::builder().title(msg).timeout(4).build();
    core.toast_overlay.add_toast(toast);
}

fn render_all(core: &AppCore) {
    let status = core.status.borrow().clone();
    let busy = core.busy.get();
    let daemon_err = core.daemon_error.borrow().clone();

    if let Some(ref err) = daemon_err {
        core.banner_daemon
            .set_title(&tr_fmt("Daemon unavailable: {msg}", &[("msg", err)]));
        core.banner_daemon.set_revealed(true);
    } else {
        core.banner_daemon.set_revealed(false);
    }

    let connected = daemon_err.is_none() && core.client.borrow().is_some();

    core.syncing_control_btn.set(true);
    core.control_btn
        .set_active(connected && status.available && status.control_enabled);
    if status.control_enabled {
        core.control_btn.set_icon_name("changes-allow-symbolic");
        core.control_btn.set_tooltip_text(Some(&tr(
            "Hardware write control enabled — click to switch to read-only",
        )));
    } else {
        core.control_btn.set_icon_name("changes-prevent-symbolic");
        core.control_btn.set_tooltip_text(Some(&tr(
            "Read-only mode — click to enable hardware write control",
        )));
    }
    core.control_btn
        .set_sensitive(connected && status.available && !busy);
    core.syncing_control_btn.set(false);

    core.banner_unavailable
        .set_revealed(connected && !status.available);
    core.banner_readonly
        .set_revealed(connected && status.available && !status.control_enabled);
    core.banner_safety
        .set_revealed(connected && status.available && status.fan.safety_override);
    core.banner_policy_dirty
        .set_revealed(connected && status.available && status.policy.dirty);
    core.banner_power_dirty
        .set_revealed(connected && status.available && status.power.dirty);

    let sys = core.sys_sampler.borrow_mut().sample();
    core.overview.update(&status, &sys, busy);
    core.fans.update(&status, busy);
    core.policy_power.update(&status, busy);
    core.persistence.update_status(&status, busy);
    core.persistence.update_presets(
        core.preset_store.borrow().as_ref(),
        core.preset_load_err.borrow().as_deref(),
    );
}

fn push_history_from_status(core: &AppCore, status: &ControllerStatus) {
    if !status.available {
        return;
    }
    let sample = TelemetrySample {
        cpu_c: status.temp_celsius(1),
        gpu_c: status.temp_celsius(2),
        fan1_rpm: status.fan.rpm[0],
        fan2_rpm: status.fan.rpm[1],
    };
    core.history.borrow_mut().push(sample);
}

fn spawn_connect_and_load(core: Rc<AppCore>) {
    glib::MainContext::default().spawn_local(async move {
        match ControllerClient::connect(core.use_session_bus).await {
            Ok(client) => {
                // Subscribe to D-Bus PropertiesChanged for immediate updates
                let core_sig = Rc::clone(&core);
                client
                    .proxy()
                    .connect_local("g-properties-changed", false, move |_| {
                        spawn_full_refresh(Rc::clone(&core_sig), false);
                        None
                    });

                *core.client.borrow_mut() = Some(client);
                *core.daemon_error.borrow_mut() = None;
                spawn_full_refresh(Rc::clone(&core), true);
            }
            Err(err) => {
                *core.client.borrow_mut() = None;
                *core.daemon_error.borrow_mut() = Some(err.to_string());
                render_all(&core);
            }
        }
    });
}

fn spawn_telemetry_refresh(core: Rc<AppCore>) {
    if core.poll_in_flight.get() {
        return;
    }
    let Some(client) = core.client.borrow().clone() else {
        return;
    };
    if !core.status.borrow().available {
        return;
    }
    core.poll_in_flight.set(true);
    glib::MainContext::default().spawn_local(async move {
        if let Ok(tel) = client.get_telemetry().await {
            {
                let mut st = core.status.borrow_mut();
                st.apply_telemetry(&tel);
            }
            let st_copy = core.status.borrow().clone();
            push_history_from_status(&core, &st_copy);
            render_all(&core);
        }
        core.poll_in_flight.set(false);
    });
}

fn spawn_full_refresh(core: Rc<AppCore>, include_saved_config: bool) {
    if core.poll_in_flight.get() && !include_saved_config {
        return;
    }
    let Some(client) = core.client.borrow().clone() else {
        spawn_connect_and_load(core);
        return;
    };
    core.poll_in_flight.set(true);
    glib::MainContext::default().spawn_local(async move {
        match client.get_status().await {
            Ok(status) => {
                *core.daemon_error.borrow_mut() = None;
                push_history_from_status(&core, &status);
                *core.status.borrow_mut() = status;
                if include_saved_config && let Ok(saved) = client.get_saved_configuration().await {
                    core.persistence.update_saved_system_json(&saved);
                }
            }
            Err(err) => {
                *core.daemon_error.borrow_mut() = Some(err.to_string());
            }
        }
        core.poll_in_flight.set(false);
        render_all(&core);
    });
}

fn run_mutation<F, Fut>(core: Rc<AppCore>, success_msg: String, refresh_saved: bool, f: F)
where
    F: FnOnce(ControllerClient) -> Fut + 'static,
    Fut: std::future::Future<Output = Result<(), DbusError>> + 'static,
{
    if core.busy.get() {
        return;
    }
    let Some(client) = core.client.borrow().clone() else {
        show_toast(&core, &tr("Not connected to thinkbook-21j8d daemon."));
        return;
    };
    core.busy.set(true);
    render_all(&core);

    glib::MainContext::default().spawn_local(async move {
        let res = f(client.clone()).await;
        core.busy.set(false);
        match res {
            Ok(()) => {
                if !success_msg.is_empty() {
                    show_toast(&core, &success_msg);
                }
            }
            Err(err) => {
                show_toast(&core, &format_dbus_error(&err));
            }
        }
        spawn_full_refresh(core, refresh_saved);
    });
}

fn spawn_set_control_enabled(core: Rc<AppCore>, enabled: bool) {
    let msg = if enabled {
        tr("Hardware write control enabled")
    } else {
        tr("Switched to read-only mode (fans automatic)")
    };
    run_mutation(core, msg, false, move |client| async move {
        client.set_control_enabled(enabled).await
    });
}

fn spawn_set_profile(core: Rc<AppCore>, profile: String) {
    let clear_vaim = profile == "quiet" && core.status.borrow().policy.flag("vaim");
    let label = if clear_vaim {
        tr("Profile switched to Quiet (Intelligent cooling disabled)")
    } else {
        tr_fmt(
            "Profile switched to {profile}",
            &[("profile", &profile_display_name(&profile))],
        )
    };
    let core_clone = Rc::clone(&core);
    if core.busy.get() {
        return;
    }
    let Some(client) = core.client.borrow().clone() else {
        show_toast(&core, &tr("Not connected to thinkbook-21j8d daemon."));
        return;
    };
    core.busy.set(true);
    render_all(&core);
    glib::MainContext::default().spawn_local(async move {
        let res = if clear_vaim {
            let req = PolicyRequest {
                base: Some(profile),
                intelligent: Some(0),
                ..Default::default()
            };
            client.set_policy(&req).await
        } else {
            client.set_platform_profile(&profile).await
        };
        core_clone.busy.set(false);
        match res {
            Ok(()) => {
                core_clone.policy_power.clear_policy_dirty();
                show_toast(&core_clone, &label);
            }
            Err(err) => show_toast(&core_clone, &format_dbus_error(&err)),
        }
        spawn_full_refresh(core_clone, false);
    });
}

fn spawn_fan_action(core: Rc<AppCore>, action: FanAction) {
    // Validate curves locally before calling D-Bus
    if let FanAction::SetCurves {
        ref fan1, ref fan2, ..
    } = action
    {
        if let Err(e) = fan1.validate("Fan 1") {
            show_toast(&core, &e);
            return;
        }
        if let Err(e) = fan2.validate("Fan 2") {
            show_toast(&core, &e);
            return;
        }
    }

    let core_after = Rc::clone(&core);
    run_mutation(
        core,
        match action {
            FanAction::SetAutomatic => tr("Fans returned to firmware automatic mode"),
            FanAction::SetManual { .. } => tr("Manual fan targets applied"),
            FanAction::SetTimed { .. } => tr("Timed manual override started"),
            FanAction::SetCurves { .. } => tr("Fan curves applied"),
        },
        false,
        move |client| async move {
            let res = match action {
                FanAction::SetAutomatic => client.set_fan_automatic().await,
                FanAction::SetManual { fan1, fan2 } => client.set_fan_targets(fan1, fan2).await,
                FanAction::SetTimed {
                    fan1,
                    fan2,
                    duration_s,
                } => client.set_fan_timed(fan1, fan2, duration_s).await,
                FanAction::SetCurves {
                    fan1,
                    fan2,
                    activate,
                } => client.set_fan_curves(&fan1, &fan2, activate).await,
            };
            if res.is_ok() {
                core_after.fans.clear_dirty();
            }
            res
        },
    );
}

fn spawn_policy_power_action(core: Rc<AppCore>, action: PolicyPowerAction) {
    match action {
        PolicyPowerAction::ApplyPolicy(ref req)
        | PolicyPowerAction::ApplyBoth {
            policy: ref req, ..
        } => {
            if let Err(e) = req.validate() {
                show_toast(&core, &e);
                return;
            }
        }
        _ => {}
    }

    let core_after = Rc::clone(&core);
    run_mutation(
        core,
        match action {
            PolicyPowerAction::ApplyPolicy(_) => tr("Thermal policy applied"),
            PolicyPowerAction::ApplyPower { .. } => tr("CPU power limits applied"),
            PolicyPowerAction::ApplyBoth { .. } => tr("Policy and power limits applied"),
            PolicyPowerAction::ReconcilePolicy => tr("Firmware policy adopted"),
            PolicyPowerAction::RecoverPolicy => tr("Policy recovery completed"),
            PolicyPowerAction::ReconcilePower => tr("Firmware power limits adopted"),
        },
        false,
        move |client| async move {
            match action {
                PolicyPowerAction::ApplyPolicy(req) => {
                    let r = client.set_policy(&req).await;
                    if r.is_ok() {
                        core_after.policy_power.clear_policy_dirty();
                    }
                    r
                }
                PolicyPowerAction::ApplyPower { cpl1, cpl2 } => {
                    let r = client.set_power_limits(cpl1, cpl2).await;
                    if r.is_ok() {
                        core_after.policy_power.clear_power_dirty();
                    }
                    r
                }
                PolicyPowerAction::ApplyBoth { policy, cpl1, cpl2 } => {
                    let r1 = client.set_policy(&policy).await;
                    if r1.is_ok() {
                        core_after.policy_power.clear_policy_dirty();
                        let r2 = client.set_power_limits(cpl1, cpl2).await;
                        if r2.is_ok() {
                            core_after.policy_power.clear_power_dirty();
                        }
                        r2
                    } else {
                        r1
                    }
                }
                PolicyPowerAction::ReconcilePolicy => {
                    let r = client.reconcile_policy().await;
                    if r.is_ok() {
                        core_after.policy_power.clear_policy_dirty();
                    }
                    r
                }
                PolicyPowerAction::RecoverPolicy => {
                    let r = client.recover_policy().await;
                    if r.is_ok() {
                        core_after.policy_power.clear_policy_dirty();
                    }
                    r
                }
                PolicyPowerAction::ReconcilePower => {
                    let r = client.reconcile_power().await;
                    if r.is_ok() {
                        core_after.policy_power.clear_power_dirty();
                    }
                    r
                }
            }
        },
    );
}

fn build_config_from_source(
    core: &AppCore,
    source: SnapshotSource,
    include_power: bool,
) -> Result<(ControllerConfig, bool), String> {
    match source {
        SnapshotSource::LiveHardware => {
            let st = core.status.borrow();
            if !st.available {
                return Err(tr(
                    "Controller is unavailable; cannot snapshot live hardware.",
                ));
            }
            let omitted_power = include_power && st.fan.mode == "manual";
            let cfg = ControllerConfig::from_live_status(&st, include_power)?;
            Ok((cfg, omitted_power))
        }
        SnapshotSource::EditorDrafts => {
            let fan_draft = core.fans.draft();
            let pol_draft = core.policy_power.draft_policy()?;
            pol_draft.validate()?;

            let (mode, targets, duration_seconds, curves) = match fan_draft.mode {
                FanDraftMode::Automatic => ("automatic".to_string(), None, None, None),
                FanDraftMode::Manual => ("manual".to_string(), Some(fan_draft.targets), None, None),
                FanDraftMode::Timed => (
                    "manual".to_string(),
                    Some(fan_draft.targets),
                    Some(fan_draft.duration_s),
                    None,
                ),
                FanDraftMode::Curve => {
                    fan_draft.curves[0].validate("Fan 1")?;
                    fan_draft.curves[1].validate("Fan 2")?;
                    (
                        "curve".to_string(),
                        None,
                        None,
                        Some([
                            fan_draft.curves[0].to_config_curve(),
                            fan_draft.curves[1].to_config_curve(),
                        ]),
                    )
                }
            };

            let omitted_power = include_power && mode == "manual";
            let power = if include_power && mode != "manual" {
                let pw = core.policy_power.draft_power();
                pw.validate()?;
                Some(pw)
            } else {
                None
            };

            let cfg = ControllerConfig {
                schema: 1,
                mode,
                targets,
                duration_seconds,
                curves,
                policy: Some(pol_draft),
                power,
            };
            cfg.validate()?;
            Ok((cfg, omitted_power))
        }
    }
}

fn handle_persistence_action(core: Rc<AppCore>, action: PersistenceAction) {
    match action {
        PersistenceAction::LoadPresetIntoEditor(preset) => {
            if let Err(e) = preset.config.validate() {
                show_toast(
                    &core,
                    &tr_fmt(
                        "Invalid preset '{name}': {err}",
                        &[("name", &preset.name), ("err", &e)],
                    ),
                );
                return;
            }
            core.fans.load_from_config(&preset.config);
            core.policy_power.load_from_config(&preset.config);
            show_toast(
                &core,
                &tr_fmt(
                    "Loaded '{name}' into editors (review and Apply to write hardware)",
                    &[("name", &preset.name)],
                ),
            );
            core.view_stack.set_visible_child_name("fans");
        }
        PersistenceAction::ApplyConfigNow(cfg) => {
            let json = match cfg.to_pretty_json() {
                Ok(j) => j,
                Err(e) => {
                    show_toast(&core, &e);
                    return;
                }
            };
            let core_after = Rc::clone(&core);
            run_mutation(
                core,
                tr("Preset applied to hardware"),
                false,
                move |client| async move {
                    let res = client.apply_configuration(&json).await;
                    if res.is_ok() {
                        core_after.fans.clear_dirty();
                        core_after.policy_power.clear_policy_dirty();
                        core_after.policy_power.clear_power_dirty();
                    }
                    res
                },
            );
        }
        PersistenceAction::SaveUserPreset {
            name,
            source,
            include_power,
        } => {
            let (cfg, omitted_power) = match build_config_from_source(&core, source, include_power)
            {
                Ok(pair) => pair,
                Err(e) => {
                    show_toast(&core, &e);
                    return;
                }
            };
            let mut store_ref = core.preset_store.borrow_mut();
            if store_ref.is_none() {
                match PresetStore::load_default() {
                    Ok(s) => {
                        *store_ref = Some(s);
                        *core.preset_load_err.borrow_mut() = None;
                    }
                    Err(e) => {
                        show_toast(&core, &e);
                        return;
                    }
                }
            }
            if let Some(store) = store_ref.as_mut() {
                match store.upsert(&name, cfg) {
                    Ok(saved_name) => {
                        core.persistence.clear_preset_name_entry();
                        let note = if omitted_power {
                            tr_fmt(
                                "Saved preset '{name}' (power omitted in manual mode)",
                                &[("name", &saved_name)],
                            )
                        } else {
                            tr_fmt("Saved preset '{name}'", &[("name", &saved_name)])
                        };
                        drop(store_ref);
                        show_toast(&core, &note);
                        render_all(&core);
                    }
                    Err(e) => {
                        drop(store_ref);
                        show_toast(&core, &e);
                    }
                }
            }
        }
        PersistenceAction::DeleteUserPreset(name) => {
            let res = {
                let mut store_ref = core.preset_store.borrow_mut();
                store_ref.as_mut().map(|s| s.remove(&name))
            };
            match res {
                Some(Ok(true)) => {
                    show_toast(
                        &core,
                        &tr_fmt("Deleted preset '{name}'", &[("name", &name)]),
                    );
                    render_all(&core);
                }
                Some(Ok(false)) => show_toast(&core, &tr("Preset not found")),
                Some(Err(e)) => show_toast(&core, &e),
                None => show_toast(&core, &tr("Preset store unavailable")),
            }
        }
        PersistenceAction::SaveSystemConfig {
            source,
            include_power,
        } => {
            let (cfg, omitted_power) = match build_config_from_source(&core, source, include_power)
            {
                Ok(pair) => pair,
                Err(e) => {
                    show_toast(&core, &e);
                    return;
                }
            };
            let json = match cfg.to_pretty_json() {
                Ok(j) => j,
                Err(e) => {
                    show_toast(&core, &e);
                    return;
                }
            };
            let msg = if omitted_power {
                tr("Saved system configuration (power omitted in manual mode)")
            } else {
                tr("Saved /etc/thinkbook-21j8/controller.json")
            };
            run_mutation(core, msg, true, move |client| async move {
                client.save_configuration(&json).await
            });
        }
        PersistenceAction::RestoreSystemConfig => {
            let core_after = Rc::clone(&core);
            run_mutation(
                core,
                tr("Restored saved system configuration"),
                true,
                move |client| async move {
                    let res = client.restore_configuration().await;
                    if res.is_ok() {
                        core_after.fans.clear_dirty();
                        core_after.policy_power.clear_policy_dirty();
                        core_after.policy_power.clear_power_dirty();
                    }
                    res
                },
            );
        }
        PersistenceAction::ClearSystemConfig => {
            run_mutation(
                core,
                tr("Cleared /etc/thinkbook-21j8/controller.json"),
                true,
                move |client| async move { client.clear_configuration().await },
            );
        }
    }
}
