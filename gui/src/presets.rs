// SPDX-License-Identifier: GPL-2.0-only

use crate::i18n::{tr, tr_fmt};
use crate::model::ControllerConfig;
use serde::{Deserialize, Serialize};
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};

pub const PRESET_SCHEMA: u32 = 1;
pub const MAX_PRESET_NAME_CHARS: usize = 64;
pub const MAX_PRESET_COUNT: usize = 64;
pub const MAX_PRESET_FILE_BYTES: u64 = 262_144;

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct UserPreset {
    pub name: String,
    pub config: ControllerConfig,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct PresetStoreFile {
    pub schema: u32,
    pub presets: Vec<UserPreset>,
}

impl Default for PresetStoreFile {
    fn default() -> Self {
        Self {
            schema: PRESET_SCHEMA,
            presets: Vec::new(),
        }
    }
}

/// Validates and normalizes a user-supplied preset name.
///
/// Rejects empty strings, overly long names, control characters, path separators,
/// and leading dots to keep preset names safe in UI, logs, and storage.
pub fn validate_preset_name(raw: &str) -> Result<String, String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return Err(tr("Enter a preset name."));
    }
    let char_count = trimmed.chars().count();
    if char_count > MAX_PRESET_NAME_CHARS {
        return Err(tr_fmt(
            "Use {max} characters or fewer for the preset name.",
            &[("max", &MAX_PRESET_NAME_CHARS.to_string())],
        ));
    }
    if trimmed.starts_with('.') {
        return Err(tr(
            "Start the preset name with a letter or number, not a period.",
        ));
    }
    for ch in trimmed.chars() {
        if ch.is_control() || ch == '/' || ch == '\\' || ch == '\0' {
            return Err(tr(
                "Remove slashes and control characters from the preset name.",
            ));
        }
    }
    Ok(trimmed.to_string())
}

pub fn default_presets_path() -> Result<PathBuf, String> {
    if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME")
        && !xdg.trim().is_empty()
    {
        let p = PathBuf::from(xdg);
        if p.is_absolute() {
            return Ok(p.join("thinkbook-21j8").join("presets.json"));
        }
    }
    let home = std::env::var("HOME")
        .map_err(|_| "Cannot locate configuration directory: HOME is not set.".to_string())?;
    let p = PathBuf::from(home);
    if !p.is_absolute() {
        return Err("HOME is not an absolute path.".to_string());
    }
    Ok(p.join(".config")
        .join("thinkbook-21j8")
        .join("presets.json"))
}

fn check_not_symlink(path: &Path) -> Result<(), String> {
    match fs::symlink_metadata(path) {
        Ok(meta) => {
            if meta.file_type().is_symlink() {
                return Err(format!("Refusing to use symlink path: {}", path.display()));
            }
            Ok(())
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(e) => Err(format!("Failed to inspect {}: {e}", path.display())),
    }
}

#[derive(Debug, Clone)]
pub struct PresetStore {
    path: PathBuf,
    presets: Vec<UserPreset>,
}

impl PresetStore {
    pub fn load_default() -> Result<Self, String> {
        let path = default_presets_path()?;
        Self::load_from_path(path)
    }

    pub fn load_from_path(path: PathBuf) -> Result<Self, String> {
        check_not_symlink(&path)?;
        if !path.exists() {
            return Ok(Self {
                path,
                presets: Vec::new(),
            });
        }
        let meta = fs::symlink_metadata(&path)
            .map_err(|e| format!("Failed to stat {}: {e}", path.display()))?;
        if !meta.file_type().is_file() {
            return Err(format!(
                "Presets path is not a regular file: {}",
                path.display()
            ));
        }
        if meta.len() > MAX_PRESET_FILE_BYTES {
            return Err(format!(
                "Presets file exceeds maximum size ({MAX_PRESET_FILE_BYTES} bytes)."
            ));
        }

        let content =
            fs::read_to_string(&path).map_err(|e| format!("Failed to read presets file: {e}"))?;
        let parsed: PresetStoreFile = serde_json::from_str(&content)
            .map_err(|e| format!("Invalid presets file JSON: {e}"))?;

        if parsed.schema != PRESET_SCHEMA {
            return Err(format!(
                "Unsupported presets file schema {}.",
                parsed.schema
            ));
        }
        if parsed.presets.len() > MAX_PRESET_COUNT {
            return Err(format!(
                "Presets file contains too many entries (max {MAX_PRESET_COUNT})."
            ));
        }

        let mut seen_lower = std::collections::HashSet::new();
        let mut validated = Vec::with_capacity(parsed.presets.len());
        for entry in parsed.presets {
            let clean_name = validate_preset_name(&entry.name)?;
            let key = clean_name.to_lowercase();
            if !seen_lower.insert(key) {
                return Err(format!(
                    "Duplicate preset name '{clean_name}' in presets file."
                ));
            }
            entry
                .config
                .validate()
                .map_err(|e| format!("Preset '{clean_name}' is invalid: {e}"))?;
            validated.push(UserPreset {
                name: clean_name,
                config: entry.config,
            });
        }

        Ok(Self {
            path,
            presets: validated,
        })
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    pub fn presets(&self) -> &[UserPreset] {
        &self.presets
    }

    pub fn upsert(&mut self, raw_name: &str, config: ControllerConfig) -> Result<String, String> {
        let name = validate_preset_name(raw_name)?;
        config.validate()?;
        let lower = name.to_lowercase();

        let mut next = self.presets.clone();
        if let Some(existing) = next.iter_mut().find(|p| p.name.to_lowercase() == lower) {
            existing.name = name.clone();
            existing.config = config;
        } else {
            if next.len() >= MAX_PRESET_COUNT {
                return Err(format!(
                    "Preset limit reached ({MAX_PRESET_COUNT}). Delete an unused preset first."
                ));
            }
            next.push(UserPreset {
                name: name.clone(),
                config,
            });
            next.sort_by_key(|a| a.name.to_lowercase());
        }

        self.write_atomic(&next)?;
        self.presets = next;
        Ok(name)
    }

    pub fn remove(&mut self, name: &str) -> Result<bool, String> {
        let lower = name.trim().to_lowercase();
        let mut next = self.presets.clone();
        let before = next.len();
        next.retain(|p| p.name.to_lowercase() != lower);
        if next.len() == before {
            return Ok(false);
        }
        self.write_atomic(&next)?;
        self.presets = next;
        Ok(true)
    }

    fn write_atomic(&self, presets: &[UserPreset]) -> Result<(), String> {
        let parent = self
            .path
            .parent()
            .ok_or_else(|| "Invalid presets path (no parent directory).".to_string())?;

        // Ensure directory chain exists; keep our app config dir private (0700).
        if !parent.exists() {
            if let Some(grandparent) = parent.parent()
                && !grandparent.exists()
            {
                fs::create_dir_all(grandparent)
                    .map_err(|e| format!("Failed to create {}: {e}", grandparent.display()))?;
            }
            let mut builder = fs::DirBuilder::new();
            builder.mode(0o700);
            builder
                .create(parent)
                .map_err(|e| format!("Failed to create {}: {e}", parent.display()))?;
        }
        check_not_symlink(parent)?;
        check_not_symlink(&self.path)?;

        let payload = PresetStoreFile {
            schema: PRESET_SCHEMA,
            presets: presets.to_vec(),
        };
        let mut json = serde_json::to_string_pretty(&payload)
            .map_err(|e| format!("Failed to serialize presets: {e}"))?;
        json.push('\n');
        if (json.len() as u64) > MAX_PRESET_FILE_BYTES {
            return Err(format!(
                "Serialized presets exceed maximum size ({MAX_PRESET_FILE_BYTES} bytes)."
            ));
        }

        let pid = std::process::id();
        let mut tmp_path = None;
        let mut file = None;
        for attempt in 0..32u32 {
            let candidate = parent.join(format!(".presets.json.tmp.{pid}.{attempt}"));
            match OpenOptions::new()
                .write(true)
                .create_new(true)
                .custom_flags(libc_o_nofollow())
                .mode(0o600)
                .open(&candidate)
            {
                Ok(f) => {
                    tmp_path = Some(candidate);
                    file = Some(f);
                    break;
                }
                Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(e) => {
                    return Err(format!("Failed to create temporary presets file: {e}"));
                }
            }
        }
        let tmp_path = tmp_path.ok_or_else(|| "Failed to allocate temporary file.".to_string())?;
        let mut file = file.unwrap();

        let write_result = (|| -> Result<(), String> {
            file.set_permissions(fs::Permissions::from_mode(0o600))
                .map_err(|e| format!("Failed to set preset file mode: {e}"))?;
            file.write_all(json.as_bytes())
                .map_err(|e| format!("Failed to write temporary presets file: {e}"))?;
            file.sync_all()
                .map_err(|e| format!("Failed to sync temporary presets file: {e}"))?;
            drop(file);
            fs::rename(&tmp_path, &self.path)
                .map_err(|e| format!("Failed to replace presets file: {e}"))?;
            if let Ok(dir) = fs::File::open(parent) {
                let _ = dir.sync_all();
            }
            Ok(())
        })();

        if write_result.is_err() {
            let _ = fs::remove_file(&tmp_path);
        }
        write_result
    }
}

#[cfg(target_os = "linux")]
fn libc_o_nofollow() -> i32 {
    0o400000 // O_NOFOLLOW on Linux x86_64/aarch64
}

#[cfg(not(target_os = "linux"))]
fn libc_o_nofollow() -> i32 {
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::{PolicyRequest, PowerConfig};
    use std::os::unix::fs::symlink;

    fn sample_config() -> ControllerConfig {
        ControllerConfig {
            schema: 1,
            mode: "automatic".to_string(),
            targets: None,
            duration_seconds: None,
            curves: None,
            policy: Some(PolicyRequest {
                base: Some("balanced".to_string()),
                ..Default::default()
            }),
            power: Some(PowerConfig { limits: [65, 85] }),
        }
    }

    fn temp_dir(tag: &str) -> PathBuf {
        let dir =
            std::env::temp_dir().join(format!("tb21j8-gui-test-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn preset_name_validation_rules() {
        assert_eq!(
            validate_preset_name("  Quiet Study  ").unwrap(),
            "Quiet Study"
        );
        assert!(validate_preset_name("").is_err());
        assert!(validate_preset_name("   ").is_err());
        assert!(validate_preset_name(".hidden").is_err());
        assert!(validate_preset_name("../escape").is_err());
        assert!(validate_preset_name("bad/name").is_err());
        assert!(validate_preset_name("bad\\name").is_err());
        assert!(validate_preset_name("line\nbreak").is_err());
        assert!(validate_preset_name(&"a".repeat(65)).is_err());
        assert!(validate_preset_name(&"a".repeat(64)).is_ok());
    }

    #[test]
    fn preset_store_roundtrip_upsert_and_delete() {
        let dir = temp_dir("roundtrip");
        let path = dir.join("presets.json");

        let mut store = PresetStore::load_from_path(path.clone()).unwrap();
        assert!(store.presets().is_empty());

        store.upsert("Quiet Work", sample_config()).unwrap();
        let mut cfg2 = sample_config();
        cfg2.power = Some(PowerConfig { limits: [85, 105] });
        store.upsert("Gaming", cfg2.clone()).unwrap();
        // Case-insensitive update replaces existing entry cleanly.
        store.upsert("gaming", sample_config()).unwrap();

        let reloaded = PresetStore::load_from_path(path.clone()).unwrap();
        assert_eq!(reloaded.presets().len(), 2);
        assert_eq!(reloaded.presets()[0].name, "gaming");
        assert_eq!(reloaded.presets()[1].name, "Quiet Work");

        let meta = fs::metadata(&path).unwrap();
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);

        let mut store = reloaded;
        assert!(store.remove("QUIET WORK").unwrap());
        assert_eq!(store.presets().len(), 1);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn preset_store_refuses_symlink_and_invalid_config() {
        let dir = temp_dir("safety");
        let real = dir.join("real.json");
        fs::write(&real, "{}").unwrap();
        let link = dir.join("presets.json");
        symlink(&real, &link).unwrap();

        assert!(PresetStore::load_from_path(link).is_err());

        let bad_path = dir.join("bad.json");
        fs::write(
            &bad_path,
            r#"{"schema":1,"presets":[{"name":"Bad","config":{"schema":1,"mode":"manual","targets":[3000,3000],"power":{"limits":[70,85]}}}]}"#,
        )
        .unwrap();
        assert!(PresetStore::load_from_path(bad_path).is_err());

        let _ = fs::remove_dir_all(&dir);
    }
}
