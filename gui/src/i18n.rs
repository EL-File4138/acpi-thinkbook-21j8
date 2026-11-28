// SPDX-License-Identifier: GPL-2.0-only

use std::ffi::{CStr, CString, c_char, c_int};
use std::path::{Path, PathBuf};
use std::sync::Once;

pub const GETTEXT_DOMAIN: &str = "thinkbook-21j8-gui";

const LC_ALL: c_int = 6;

unsafe extern "C" {
    fn setlocale(category: c_int, locale: *const c_char) -> *const c_char;
    fn bindtextdomain(domainname: *const c_char, dirname: *const c_char) -> *const c_char;
    fn bind_textdomain_codeset(domainname: *const c_char, codeset: *const c_char) -> *const c_char;
    fn textdomain(domainname: *const c_char) -> *const c_char;
    fn dgettext(domainname: *const c_char, msgid: *const c_char) -> *const c_char;
}

static INIT_ONCE: Once = Once::new();

fn has_compiled_catalogs(dir: &Path) -> bool {
    let Ok(entries) = std::fs::read_dir(dir) else {
        return false;
    };
    for entry in entries.flatten() {
        let mo = entry
            .path()
            .join("LC_MESSAGES")
            .join(format!("{GETTEXT_DOMAIN}.mo"));
        if mo.is_file() {
            return true;
        }
    }
    false
}

fn resolve_locale_dir() -> PathBuf {
    if let Ok(env_dir) = std::env::var("TB21J8_LOCALE_DIR") {
        let trimmed = env_dir.trim();
        if !trimmed.is_empty() {
            let p = PathBuf::from(trimmed);
            if p.is_dir() {
                return p;
            }
        }
    }

    if let Ok(exe) = std::env::current_exe()
        && let Some(exe_dir) = exe.parent()
    {
        // Installed prefix layout: <prefix>/bin/thinkbook-21j8-gui -> <prefix>/share/locale
        if let Some(prefix) = exe_dir.parent() {
            let installed = prefix.join("share").join("locale");
            if has_compiled_catalogs(&installed) {
                return installed;
            }
            // Cargo target layout: gui/target/{debug,release}/thinkbook-21j8-gui -> gui/target/locale
            let target_locale = prefix.join("locale");
            if has_compiled_catalogs(&target_locale) {
                return target_locale;
            }
        }
        let sibling = exe_dir.join("locale");
        if has_compiled_catalogs(&sibling) {
            return sibling;
        }
    }

    for candidate in [
        Path::new("gui/target/locale"),
        Path::new("target/locale"),
        Path::new("/usr/share/locale"),
    ] {
        if candidate.is_dir()
            && (candidate == Path::new("/usr/share/locale") || has_compiled_catalogs(candidate))
        {
            return candidate.to_path_buf();
        }
    }

    PathBuf::from(option_env!("TB21J8_LOCALEDIR").unwrap_or("/usr/share/locale"))
}

/// Initializes process locale and binds the GNU gettext catalog for the GUI.
pub fn init() {
    INIT_ONCE.call_once(|| {
        let locale_dir = resolve_locale_dir();
        let Ok(domain_c) = CString::new(GETTEXT_DOMAIN) else {
            return;
        };
        let Ok(dir_c) = CString::new(locale_dir.to_string_lossy().as_bytes()) else {
            return;
        };
        let utf8_c = c"UTF-8";
        let empty_c = c"";
        unsafe {
            setlocale(LC_ALL, empty_c.as_ptr());
            bindtextdomain(domain_c.as_ptr(), dir_c.as_ptr());
            bind_textdomain_codeset(domain_c.as_ptr(), utf8_c.as_ptr());
            textdomain(domain_c.as_ptr());
        }
    });
}

/// Translates a message string using the active gettext catalog.
pub fn tr(msgid: &str) -> String {
    if msgid.is_empty() {
        return String::new();
    }
    let Ok(domain_c) = CString::new(GETTEXT_DOMAIN) else {
        return msgid.to_string();
    };
    let Ok(msg_c) = CString::new(msgid) else {
        return msgid.to_string();
    };
    let ptr = unsafe { dgettext(domain_c.as_ptr(), msg_c.as_ptr()) };
    if ptr.is_null() {
        return msgid.to_string();
    }
    unsafe { CStr::from_ptr(ptr) }
        .to_string_lossy()
        .into_owned()
}

/// Translates a template string and substitutes named `{key}` placeholders.
pub fn tr_fmt(msgid: &str, args: &[(&str, &str)]) -> String {
    let mut out = tr(msgid);
    for (k, v) in args {
        let needle = format!("{{{k}}}");
        out = out.replace(&needle, v);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn empty_msgid_never_returns_po_header() {
        assert_eq!(tr(""), "");
    }

    #[test]
    fn tr_fmt_substitutes_and_reorders_placeholders() {
        let s = tr_fmt(
            "Fan 1 {f1} RPM · Fan 2 {f2} RPM",
            &[("f2", "3200"), ("f1", "2800")],
        );
        assert_eq!(s, "Fan 1 2800 RPM · Fan 2 3200 RPM");
    }
}
