// SPDX-License-Identifier: GPL-2.0-only

use crate::i18n::tr;
use gtk4::prelude::*;
use gtk4::{Align, Box as GtkBox, Button, Label, Orientation, Revealer, RevealerTransitionType};

/// Floating pill bar overlaid at the bottom of a page when controls deviate from live hardware.
#[derive(Clone)]
pub struct ModifiedBar {
    revealer: Revealer,
    dot: Label,
    label: Label,
    reset_btn: Button,
    apply_btn: Button,
}

impl ModifiedBar {
    pub fn new() -> Self {
        let revealer = Revealer::builder()
            .transition_type(RevealerTransitionType::SlideUp)
            .transition_duration(180)
            .reveal_child(false)
            .halign(Align::Center)
            .valign(Align::End)
            .margin_bottom(18)
            .margin_start(16)
            .margin_end(16)
            .build();

        let pill = GtkBox::new(Orientation::Horizontal, 10);
        pill.add_css_class("tb21j8-modified-bar");
        pill.set_valign(Align::Center);

        let dot = Label::new(Some("●"));
        dot.add_css_class("accent");
        dot.add_css_class("caption");

        let label = Label::builder().label(tr("Modified")).xalign(0.0).build();
        label.add_css_class("heading");

        let reset_btn = Button::with_label(&tr("Reset"));
        reset_btn.add_css_class("pill");
        reset_btn.add_css_class("flat");

        let apply_btn = Button::with_label(&tr("Apply"));
        apply_btn.add_css_class("pill");
        apply_btn.add_css_class("suggested-action");

        pill.append(&dot);
        pill.append(&label);
        pill.append(&reset_btn);
        pill.append(&apply_btn);

        revealer.set_child(Some(&pill));

        Self {
            revealer,
            dot,
            label,
            reset_btn,
            apply_btn,
        }
    }

    pub fn widget(&self) -> &Revealer {
        &self.revealer
    }

    pub fn set_state(&self, visible: bool, text: &str, can_apply: bool) {
        if !text.is_empty() {
            self.label.set_text(text);
        }
        self.apply_btn.set_sensitive(can_apply);
        self.revealer.set_reveal_child(visible);
    }

    pub fn set_error(&self, is_error: bool) {
        if is_error {
            self.dot.remove_css_class("accent");
            self.dot.add_css_class("error");
            self.label.add_css_class("error");
        } else {
            self.dot.remove_css_class("error");
            self.dot.add_css_class("accent");
            self.label.remove_css_class("error");
        }
    }

    pub fn connect_reset<F: Fn() + 'static>(&self, f: F) {
        self.reset_btn.connect_clicked(move |_| f());
    }

    pub fn connect_apply<F: Fn() + 'static>(&self, f: F) {
        self.apply_btn.connect_clicked(move |_| f());
    }
}
