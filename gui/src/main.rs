// SPDX-License-Identifier: GPL-2.0-only

mod dbus;
mod i18n;
mod model;
mod prefs;
mod presets;
mod sys_telemetry;
mod ui;
mod widgets;

use crate::i18n::tr;
use crate::model::APP_ID;
use gtk4::gio;
use gtk4::glib;
use gtk4::prelude::*;
use libadwaita as adw;

fn main() -> glib::ExitCode {
    i18n::init();

    let mut use_session_bus = false;
    let mut gtk_args = Vec::new();
    for (idx, arg) in std::env::args().enumerate() {
        if idx > 0 && arg == "--session" {
            use_session_bus = true;
        } else if idx > 0 && (arg == "-h" || arg == "--help") {
            println!(
                "{}",
                tr("Usage: thinkbook-21j8-gui [--session]\n\n\
                 Desktop GUI for the ThinkBook 21J8 hardware controller.\n\
                 Options:\n  --session    Connect to a session-bus test daemon instead of system bus")
            );
            return glib::ExitCode::SUCCESS;
        } else {
            gtk_args.push(arg);
        }
    }

    let app_flags = if use_session_bus {
        gio::ApplicationFlags::NON_UNIQUE
    } else {
        gio::ApplicationFlags::FLAGS_NONE
    };
    let app = adw::Application::builder()
        .application_id(APP_ID)
        .flags(app_flags)
        .build();

    app.connect_startup(|_| {
        let provider = gtk4::CssProvider::new();
        provider.load_from_string(
            "
            .tb21j8-chart, .tb21j8-curve-canvas {
                border-radius: 8px;
            }
            .numeric {
                font-variant-numeric: tabular-nums;
            }
            .tb21j8-modified-bar {
                background-color: @popover_bg_color;
                color: @popover_fg_color;
                border-radius: 999px;
                border: 1px solid alpha(@window_fg_color, 0.14);
                box-shadow: 0 4px 16px alpha(black, 0.28);
                padding: 6px 8px 6px 16px;
            }
            ",
        );
        if let Some(display) = gtk4::gdk::Display::default() {
            gtk4::style_context_add_provider_for_display(
                &display,
                &provider,
                gtk4::STYLE_PROVIDER_PRIORITY_APPLICATION,
            );
        }
    });

    app.connect_activate(move |app| {
        if let Some(win) = app.active_window() {
            win.present();
            return;
        }
        let win = ui::window::build_window(app, use_session_bus);
        win.present();
    });

    app.run_with_args(&gtk_args)
}
