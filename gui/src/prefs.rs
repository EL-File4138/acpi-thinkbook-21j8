// SPDX-License-Identifier: GPL-2.0-only

use serde::{Deserialize, Serialize};
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};

pub const POLL_INTERVALS_MS: [u32; 4] = [500, 1000, 2000, 5000];
pub const HISTORY_WINDOWS_S: [u32; 4] = [30, 60, 120, 300];

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "lowercase")]
pub enum ColorSchemePref {
    #[default]
    System,
    Light,
    Dark,
}

impl ColorSchemePref {
    pub fn to_index(self) -> u32 {
        match self {
            Self::System => 0,
            Self::Light => 1,
            Self::Dark => 2,
        }
    }

    pub fn from_index(idx: u32) -> Self {
        match idx {
            1 => Self::Light,
            2 => Self::Dark,
            _ => Self::System,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct UiPrefs {
    pub poll_interval_ms: u32,
    pub history_seconds: u32,
    pub show_area_fill: bool,
    pub animate_fans: bool,
    pub color_scheme: ColorSchemePref,
}

impl Default for UiPrefs {
    fn default() -> Self {
        Self {
            poll_interval_ms: 1000,
            history_seconds: 60,
            show_area_fill: true,
            animate_fans: true,
            color_scheme: ColorSchemePref::System,
        }
    }
}

impl UiPrefs {
    pub fn sanitize(&mut self) {
        if !POLL_INTERVALS_MS.contains(&self.poll_interval_ms) {
            self.poll_interval_ms = 1000;
        }
        if !HISTORY_WINDOWS_S.contains(&self.history_seconds) {
            self.history_seconds = 60;
        }
    }

    pub fn history_capacity(&self) -> usize {
        let cap =
            (u64::from(self.history_seconds) * 1000) / u64::from(self.poll_interval_ms.max(250));
        (cap as usize).clamp(10, 600)
    }

    pub fn default_path() -> Result<PathBuf, String> {
        if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME")
            && !xdg.is_empty()
        {
            return Ok(PathBuf::from(xdg).join("thinkbook-21j8").join("ui.json"));
        }
        let home = std::env::var("HOME")
            .map_err(|_| "HOME environment variable is not set".to_string())?;
        Ok(PathBuf::from(home)
            .join(".config")
            .join("thinkbook-21j8")
            .join("ui.json"))
    }

    pub fn load_default() -> Self {
        let Ok(path) = Self::default_path() else {
            return Self::default();
        };
        Self::load_from(&path).unwrap_or_default()
    }

    pub fn load_from(path: &Path) -> Result<Self, String> {
        if !path.exists() {
            return Ok(Self::default());
        }
        let meta = fs::symlink_metadata(path).map_err(|e| format!("stat failed: {e}"))?;
        if meta.file_type().is_symlink() || !meta.file_type().is_file() {
            return Err("preferences path must be a regular file".to_string());
        }
        let raw = fs::read_to_string(path).map_err(|e| format!("read failed: {e}"))?;
        let mut prefs: Self =
            serde_json::from_str(&raw).map_err(|e| format!("invalid preferences JSON: {e}"))?;
        prefs.sanitize();
        Ok(prefs)
    }

    pub fn save_default(&self) -> Result<(), String> {
        let path = Self::default_path()?;
        self.save_to(&path)
    }

    pub fn save_to(&self, path: &Path) -> Result<(), String> {
        let mut clean = self.clone();
        clean.sanitize();

        let parent = path
            .parent()
            .ok_or_else(|| "preferences path has no parent directory".to_string())?;
        if parent.exists() {
            let pmeta =
                fs::symlink_metadata(parent).map_err(|e| format!("stat dir failed: {e}"))?;
            if pmeta.file_type().is_symlink() || !pmeta.file_type().is_dir() {
                return Err("preferences directory must be a real directory".to_string());
            }
        } else {
            fs::create_dir_all(parent).map_err(|e| format!("mkdir failed: {e}"))?;
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
        }

        if let Ok(meta) = fs::symlink_metadata(path)
            && meta.file_type().is_symlink()
        {
            return Err("refusing to overwrite symlink preferences file".to_string());
        }

        let json =
            serde_json::to_string_pretty(&clean).map_err(|e| format!("serialize failed: {e}"))?;
        let tmp_name = format!(".ui.json.tmp.{}", std::process::id());
        let tmp_path = parent.join(tmp_name);
        let _ = fs::remove_file(&tmp_path);

        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .custom_flags(0o400000) // O_NOFOLLOW on Linux x86_64/aarch64
            .open(&tmp_path)
            .map_err(|e| format!("create temp file failed: {e}"))?;
        file.write_all(json.as_bytes())
            .and_then(|_| file.write_all(b"\n"))
            .and_then(|_| file.sync_all())
            .map_err(|e| {
                let _ = fs::remove_file(&tmp_path);
                format!("write failed: {e}")
            })?;
        drop(file);

        fs::rename(&tmp_path, path).map_err(|e| {
            let _ = fs::remove_file(&tmp_path);
            format!("rename failed: {e}")
        })?;
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn prefs_roundtrip_and_sanitize() {
        let dir = std::env::temp_dir().join(format!("tb21j8-prefs-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let path = dir.join("ui.json");

        let prefs = UiPrefs {
            poll_interval_ms: 500,
            history_seconds: 120,
            show_area_fill: false,
            animate_fans: false,
            color_scheme: ColorSchemePref::Dark,
        };
        prefs.save_to(&path).expect("save prefs");
        let loaded = UiPrefs::load_from(&path).expect("load prefs");
        assert_eq!(loaded, prefs);
        assert_eq!(loaded.history_capacity(), 240);

        let mut invalid = UiPrefs {
            poll_interval_ms: 777,
            history_seconds: 999,
            ..Default::default()
        };
        invalid.sanitize();
        assert_eq!(invalid.poll_interval_ms, 1000);
        assert_eq!(invalid.history_seconds, 60);

        let _ = fs::remove_dir_all(&dir);
    }
}
