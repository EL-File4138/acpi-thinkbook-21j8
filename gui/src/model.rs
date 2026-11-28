// SPDX-License-Identifier: GPL-2.0-only

use crate::i18n::{tr, tr_fmt};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, VecDeque};

pub const APP_ID: &str = "io.github.el_file4138.ThinkBook21J8";
pub const BUS_NAME: &str = "io.github.el_file4138.ThinkBook21J8";
pub const OBJECT_PATH: &str = "/io/github/el_file4138/ThinkBook21J8";
pub const INTERFACE_NAME: &str = "io.github.el_file4138.ThinkBook21J8.Controller1";

pub const FAN_COUNT: usize = 2;
pub const TEMP_COUNT: usize = 7;
pub const FAN_RPM_MAX: u32 = 4600;
pub const DURATION_MIN: u32 = 1;
pub const DURATION_MAX: u32 = 86400;
pub const CURVE_MIN_POINTS: usize = 2;
pub const CURVE_MAX_POINTS: usize = 8;
pub const CURVE_TEMP_MIN_MC: i32 = 0;
pub const CURVE_TEMP_MAX_MC: i32 = 150_000;
pub const CURVE_HYST_MAX_MC: u32 = 20_000;
pub const CURVE_DELAY_MAX_MS: u32 = 60_000;
pub const POWER_CPL1_MIN: u32 = 35;
pub const POWER_CPL1_MAX: u32 = 95;
pub const POWER_CPL2_MIN: u32 = 35;
pub const POWER_CPL2_MAX: u32 = 115;
pub const MAX_CONFIG_BYTES: usize = 65_536;

pub const PLATFORM_PROFILES: [&str; 5] = [
    "low-power",
    "quiet",
    "balanced",
    "balanced-performance",
    "performance",
];

pub const TEMP_DEFAULT_LABELS: [&str; TEMP_COUNT] =
    ["CPUT", "GPUT", "CPUS", "GPUS", "RTMP", "SBTS", "MPTS"];

pub const POLICY_FLAG_NAMES: [&str; 11] = [
    "vstd", "vfbc", "vmyh", "vstp", "vapm", "vaqm", "viep", "vibs", "vaaa", "vmmc", "vaim",
];

pub fn temp_channel_meta(channel: u32) -> (&'static str, String) {
    match channel {
        1 => ("CPUT", tr("CPU package DTS")),
        2 => ("GPUT", tr("GPU die DTS")),
        3 => ("CPUS", tr("CPU board thermistor")),
        4 => ("GPUS", tr("GPU board thermistor")),
        5 => ("RTMP", tr("Battery charger thermistor")),
        6 => ("SBTS", tr("Chassis ambient sensor")),
        7 => ("MPTS", tr("USB 5V rail thermistor")),
        _ => ("Temp", tr("Thermal sensor")),
    }
}

pub fn errno_label(code: i32) -> String {
    if code == 0 {
        return tr("None (0)");
    }
    let abs = code.unsigned_abs();
    let name = match abs {
        1 => tr("EPERM (operation not permitted)"),
        5 => tr("EIO (firmware I/O error)"),
        11 => tr("EAGAIN (unstable reading, retry)"),
        16 => tr("EBUSY (busy or blocked by active mode)"),
        19 => tr("ENODEV (device or bridge unavailable)"),
        22 => tr("EINVAL (invalid argument)"),
        95 => tr("EOPNOTSUPP (unsupported firmware command)"),
        117 => tr("EUCLEAN (firmware state mismatch / dirty)"),
        _ => tr("kernel error"),
    };
    format!("{code} — {name}")
}

pub fn profile_display_name(profile: &str) -> String {
    match profile {
        "low-power" => tr("Low Power"),
        "quiet" => tr("Quiet"),
        "balanced" => tr("Balanced"),
        "balanced-performance" => tr("Balanced Performance"),
        "performance" => tr("Performance"),
        "custom" => tr("Custom"),
        _ => tr("Unknown"),
    }
}

pub fn is_valid_base_profile(profile: &str) -> bool {
    PLATFORM_PROFILES.contains(&profile)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TempReading {
    pub channel: u32,
    pub label: String,
    pub millidegrees: i32,
    pub valid: bool,
}

impl TempReading {
    pub fn celsius(&self) -> f64 {
        f64::from(self.millidegrees) / 1000.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct CurvePoint {
    pub temp_mc: i32,
    pub rpm: u32,
}

impl CurvePoint {
    pub fn temp_c(self) -> f64 {
        f64::from(self.temp_mc) / 1000.0
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Curve {
    pub configured: bool,
    pub source: u32,
    pub hysteresis_mc: u32,
    pub rise_ms: u32,
    pub fall_ms: u32,
    pub points: Vec<CurvePoint>,
}

impl Curve {
    pub fn default_for_fan(fan_index: usize) -> Self {
        let source = if fan_index == 0 { 1 } else { 2 };
        let points = if fan_index == 0 {
            vec![
                CurvePoint {
                    temp_mc: 50_000,
                    rpm: 2200,
                },
                CurvePoint {
                    temp_mc: 70_000,
                    rpm: 3200,
                },
                CurvePoint {
                    temp_mc: 85_000,
                    rpm: 4400,
                },
            ]
        } else {
            vec![
                CurvePoint {
                    temp_mc: 50_000,
                    rpm: 2200,
                },
                CurvePoint {
                    temp_mc: 65_000,
                    rpm: 3200,
                },
                CurvePoint {
                    temp_mc: 75_000,
                    rpm: 4400,
                },
            ]
        };
        Self {
            configured: true,
            source,
            hysteresis_mc: 3000,
            rise_ms: 2000,
            fall_ms: 5000,
            points,
        }
    }

    pub fn validate(&self, label: &str) -> Result<(), String> {
        if !(1..=TEMP_COUNT as u32).contains(&self.source) {
            return Err(format!("{label}: sensor source must be 1..={TEMP_COUNT}"));
        }
        if self.hysteresis_mc > CURVE_HYST_MAX_MC {
            return Err(format!(
                "{label}: hysteresis must be 0..={CURVE_HYST_MAX_MC} mC"
            ));
        }
        if self.rise_ms > CURVE_DELAY_MAX_MS {
            return Err(format!(
                "{label}: rise delay must be 0..={CURVE_DELAY_MAX_MS} ms"
            ));
        }
        if self.fall_ms > CURVE_DELAY_MAX_MS {
            return Err(format!(
                "{label}: fall delay must be 0..={CURVE_DELAY_MAX_MS} ms"
            ));
        }
        if !(CURVE_MIN_POINTS..=CURVE_MAX_POINTS).contains(&self.points.len()) {
            return Err(format!(
                "{label}: curve requires {CURVE_MIN_POINTS}..={CURVE_MAX_POINTS} points"
            ));
        }
        for (idx, pt) in self.points.iter().enumerate() {
            if !(CURVE_TEMP_MIN_MC..=CURVE_TEMP_MAX_MC).contains(&pt.temp_mc) {
                return Err(format!(
                    "{label}: point {} temperature out of range (0..=150 C)",
                    idx + 1
                ));
            }
            if pt.rpm > FAN_RPM_MAX {
                return Err(format!(
                    "{label}: point {} RPM out of range (0..={FAN_RPM_MAX})",
                    idx + 1
                ));
            }
            if idx > 0 {
                let prev = self.points[idx - 1];
                if pt.temp_mc <= prev.temp_mc {
                    return Err(format!(
                        "{label}: point {} temperature must be strictly increasing",
                        idx + 1
                    ));
                }
                if pt.rpm < prev.rpm {
                    return Err(format!(
                        "{label}: point {} RPM must be non-decreasing",
                        idx + 1
                    ));
                }
            }
        }
        Ok(())
    }

    pub fn to_config_curve(&self) -> ConfigCurve {
        ConfigCurve {
            source: self.source,
            hysteresis_mc: self.hysteresis_mc,
            rise_ms: self.rise_ms,
            fall_ms: self.fall_ms,
            points: self
                .points
                .iter()
                .map(|p| [p.temp_mc, p.rpm as i32])
                .collect(),
        }
    }

    pub fn from_config_curve(cfg: &ConfigCurve) -> Result<Self, String> {
        let mut points = Vec::with_capacity(cfg.points.len());
        for pair in &cfg.points {
            if pair[1] < 0 {
                return Err("curve point RPM must be non-negative".to_string());
            }
            points.push(CurvePoint {
                temp_mc: pair[0],
                rpm: pair[1] as u32,
            });
        }
        let c = Self {
            configured: true,
            source: cfg.source,
            hysteresis_mc: cfg.hysteresis_mc,
            rise_ms: cfg.rise_ms,
            fall_ms: cfg.fall_ms,
            points,
        };
        c.validate("curve")?;
        Ok(c)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FanStatus {
    pub mode: String,
    pub rpm: [u32; FAN_COUNT],
    pub targets: [u32; FAN_COUNT],
    pub applied: [i32; FAN_COUNT],
    pub session_remaining_ms: u64,
    pub safety_override: bool,
    pub possibly_manual: bool,
    pub curve_generation: u32,
    pub curves: [Curve; FAN_COUNT],
    pub last_error: i32,
    pub recovery_error: i32,
}

impl Default for FanStatus {
    fn default() -> Self {
        Self {
            mode: "automatic".to_string(),
            rpm: [0, 0],
            targets: [0, 0],
            applied: [-1, -1],
            session_remaining_ms: 0,
            safety_override: false,
            possibly_manual: false,
            curve_generation: 0,
            curves: [Curve::default_for_fan(0), Curve::default_for_fan(1)],
            last_error: 0,
            recovery_error: 0,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct PolicyStatus {
    pub platform_profile: String,
    pub platform_profile_choices: Vec<String>,
    pub fcmo: u32,
    pub sube: u32,
    pub function: u32,
    pub mode: u32,
    pub flags_raw: u32,
    pub flags: BTreeMap<String, bool>,
    pub gaming: bool,
    pub smyh: u32,
    pub smmc: u32,
    pub saim: u32,
    pub dirty: bool,
    pub operation_error: i32,
    pub recovery_error: i32,
}

impl PolicyStatus {
    pub fn flag(&self, key: &str) -> bool {
        self.flags.get(key).copied().unwrap_or(false)
    }

    pub fn inferred_base_profile(&self) -> Option<&'static str> {
        if is_valid_base_profile(&self.platform_profile) {
            return PLATFORM_PROFILES
                .iter()
                .copied()
                .find(|&p| p == self.platform_profile);
        }
        let vmmc = self.flag("vmmc");
        let vaqm = self.flag("vaqm");
        if vmmc {
            match self.smmc {
                0x03 => Some("low-power"),
                0x02 => {
                    if self.sube != 0 {
                        Some("performance")
                    } else {
                        Some("balanced-performance")
                    }
                }
                _ => None,
            }
        } else if self.smmc == 0x0f {
            if vaqm {
                Some("quiet")
            } else {
                Some("balanced")
            }
        } else {
            None
        }
    }

    pub fn inferred_intelligent(&self) -> u32 {
        if self.flag("vaim") {
            match self.saim {
                2 => 2,
                _ => 1,
            }
        } else {
            0
        }
    }

    /// Returns `(mode_name, ec_auto_fan_cap)` for the `FCMO` EC fan-table selector.
    pub fn fcmo_interpretation(&self) -> (String, String) {
        match self.fcmo {
            0x00 => (tr("Balanced"), tr("3000 / 2900 RPM cap")),
            0x01 => (tr("Performance (SUBE=0)"), tr("3500 RPM cap")),
            0x02 => (tr("Low Power"), tr("2000 RPM cap")),
            0x03 => (tr("Intelligent / Performance"), tr("3500 RPM cap")),
            0x04 => (tr("Auto Quiet"), tr("2000 RPM cap")),
            0x06 => (tr("Efficiency (iEPM)"), tr("3500 RPM cap")),
            0x07 => (tr("Benchmark"), tr("2000 RPM cap")),
            0x08 => (tr("Gaming"), tr("3900 RPM cap")),
            0x09 => (tr("Performance Variant"), tr("3500 RPM cap")),
            0x0a => (tr("Quiet Variant"), tr("2000 RPM cap")),
            0x0b => (tr("Enhanced Performance (SUBE=1)"), tr("4400 RPM cap")),
            _ => (tr("Unknown Table"), tr("Undocumented cap")),
        }
    }

    pub fn function_interpretation(&self) -> String {
        match self.function {
            0x00 => tr("Standard (STD)"),
            0x02 => tr("Fan Boost (VFBC)"),
            0x03 => tr("Hidden Mode (VMYH)"),
            0x04 => tr("Thermal Boost (VSTP)"),
            0x05 => tr("Adaptive Power (VAPM)"),
            0x06 => tr("Auto Quiet (VAQM)"),
            0x07 => tr("Efficiency (VIEP)"),
            0x08 => tr("Benchmark (VIBS)"),
            0x0a => tr("Hidden Flag (VAAA)"),
            0x0b => tr("Multi-Mode Control (VMMC)"),
            0x0d => tr("Intelligent Cooling (VAIM)"),
            _ => tr("Unknown"),
        }
    }

    pub fn mode_interpretation(&self) -> String {
        match self.function {
            0x0b => match self.mode {
                0x02 => tr("Performance"),
                0x03 => tr("Low Power"),
                0x0f => tr("Balanced"),
                _ => tr("Other"),
            },
            0x0d => match self.mode {
                0x01 => tr("Mode 1"),
                0x02 => tr("Mode 2"),
                0x0f => tr("Off"),
                _ => tr("Other"),
            },
            0x03 => match self.mode {
                0x00 | 0x0f => tr("Off"),
                _ => tr("Active"),
            },
            _ => match self.mode {
                0x0f => tr("Default"),
                _ => tr("Active"),
            },
        }
    }

    pub fn smmc_interpretation(&self) -> String {
        match self.smmc {
            0x02 => tr("Performance (0x2)"),
            0x03 => tr("Low Power (0x3)"),
            0x0f => tr("Balanced (0xf)"),
            _ => tr("Other"),
        }
    }

    pub fn saim_interpretation(&self) -> String {
        match self.saim {
            0 => tr("Off"),
            1 => tr("Mode 1"),
            2 => tr("Mode 2"),
            _ => tr("Other"),
        }
    }

    pub fn flag_info(flag: &str) -> (&'static str, String) {
        match flag {
            "vstd" => ("VSTD", tr("Standard bit")),
            "vfbc" => ("VFBC", tr("Fan boost")),
            "vmyh" => ("VMYH", tr("Hidden mode")),
            "vstp" => ("VSTP", tr("Thermal boost")),
            "vapm" => ("VAPM", tr("Adaptive power")),
            "vaqm" => ("VAQM", tr("Auto quiet")),
            "viep" => ("VIEP", tr("Efficiency")),
            "vibs" => ("VIBS", tr("Benchmark")),
            "vaaa" => ("VAAA", tr("Hidden flag")),
            "vmmc" => ("VMMC", tr("Multi-mode")),
            "vaim" => ("VAIM", tr("Intelligent cooling")),
            _ => ("Flag", tr("Status bit")),
        }
    }

    /// Concise explanation of how the kernel classifies the current register state.
    pub fn classification_summary(&self) -> String {
        if self.dirty {
            return tr("Diverged from last write — adopt state first");
        }
        let prof = self.platform_profile.as_str();
        if is_valid_base_profile(prof) {
            return tr_fmt(
                "Canonical {profile} profile",
                &[("profile", &profile_display_name(prof))],
            );
        }
        if prof == "custom" {
            let mut reasons: Vec<String> = Vec::new();
            if self.gaming {
                reasons.push(tr("Gaming"));
            }
            for (k, label) in [
                ("vstp", "VSTP"),
                ("vapm", "VAPM"),
                ("viep", "VIEP"),
                ("vibs", "VIBS"),
                ("vaim", "Intelligent"),
                ("vfbc", "VFBC"),
                ("vmyh", "VMYH"),
                ("vaaa", "VAAA"),
            ] {
                if self.flag(k) {
                    reasons.push(if k == "vaim" {
                        tr("Intelligent")
                    } else {
                        label.to_string()
                    });
                }
            }
            if self.flag("vaqm") && self.flag("vmmc") {
                reasons.push("VAQM+VMMC".to_string());
            }
            if self.smyh != 0 {
                reasons.push("SMYH".to_string());
            }
            if self.saim != 0 && !self.flag("vaim") {
                reasons.push("SAIM".to_string());
            }
            let base = self
                .inferred_base_profile()
                .map(profile_display_name)
                .unwrap_or_else(|| tr("Unknown base"));
            if reasons.is_empty() {
                return tr_fmt(
                    "Custom ({base} · FCMO 0x{fcmo})",
                    &[("base", &base), ("fcmo", &format!("{:02x}", self.fcmo))],
                );
            }
            return tr_fmt(
                "Custom ({base} + {reasons})",
                &[("base", &base), ("reasons", &reasons.join(", "))],
            );
        }
        tr("Waiting for firmware state")
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct PowerStatus {
    pub qualified: bool,
    pub limits_watts: [u32; 2],
    pub owned: bool,
    pub dirty: bool,
    pub operation_error: i32,
    pub observation_error: i32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TelemetrySnapshot {
    pub fan_rpm: [u32; FAN_COUNT],
    pub temperatures: Vec<TempReading>,
}

impl Default for TelemetrySnapshot {
    fn default() -> Self {
        let temperatures = (0..TEMP_COUNT)
            .map(|i| TempReading {
                channel: (i + 1) as u32,
                label: TEMP_DEFAULT_LABELS[i].to_string(),
                millidegrees: 0,
                valid: false,
            })
            .collect();
        Self {
            fan_rpm: [0, 0],
            temperatures,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ControllerStatus {
    pub available: bool,
    pub control_enabled: bool,
    pub fan: FanStatus,
    pub temperatures: Vec<TempReading>,
    pub policy: PolicyStatus,
    pub power: PowerStatus,
}

impl Default for ControllerStatus {
    fn default() -> Self {
        Self {
            available: false,
            control_enabled: false,
            fan: FanStatus::default(),
            temperatures: TelemetrySnapshot::default().temperatures,
            policy: PolicyStatus::default(),
            power: PowerStatus::default(),
        }
    }
}

impl ControllerStatus {
    pub fn apply_telemetry(&mut self, t: &TelemetrySnapshot) {
        self.fan.rpm = t.fan_rpm;
        self.temperatures = t.temperatures.clone();
    }

    pub fn temp_celsius(&self, channel: u32) -> Option<f64> {
        self.temperatures
            .iter()
            .find(|t| t.channel == channel && t.valid)
            .map(TempReading::celsius)
    }
}

#[derive(Debug, Clone, Copy)]
pub struct TelemetrySample {
    pub cpu_c: Option<f64>,
    pub gpu_c: Option<f64>,
    pub fan1_rpm: u32,
    pub fan2_rpm: u32,
}

#[derive(Debug, Clone)]
pub struct TelemetryHistory {
    capacity: usize,
    total_pushed: u64,
    samples: VecDeque<TelemetrySample>,
}

impl TelemetryHistory {
    pub fn new(capacity: usize) -> Self {
        Self {
            capacity: capacity.max(2),
            total_pushed: 0,
            samples: VecDeque::with_capacity(capacity.max(2)),
        }
    }

    pub fn push(&mut self, sample: TelemetrySample) {
        if self.samples.len() >= self.capacity {
            self.samples.pop_front();
        }
        self.samples.push_back(sample);
        self.total_pushed = self.total_pushed.saturating_add(1);
    }

    pub fn samples(&self) -> &VecDeque<TelemetrySample> {
        &self.samples
    }

    pub fn capacity(&self) -> usize {
        self.capacity
    }

    pub fn set_capacity(&mut self, capacity: usize) {
        self.capacity = capacity.max(2);
        while self.samples.len() > self.capacity {
            self.samples.pop_front();
        }
    }

    /// 0-based sequence index of the latest pushed sample, if any.
    pub fn latest_seq(&self) -> Option<u64> {
        self.total_pushed.checked_sub(1)
    }
}

/* ---------- Schema-1 Configuration (mirrors daemon/controller_core.c) ---------- */

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ConfigCurve {
    pub source: u32,
    pub hysteresis_mc: u32,
    pub rise_ms: u32,
    pub fall_ms: u32,
    pub points: Vec<[i32; 2]>,
}

#[derive(Debug, Clone, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct PolicyRequest {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub base: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub vstp: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub vapm: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub vaqm: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub viep: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub vibs: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub gaming: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub intelligent: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub sube: Option<u32>,
}

impl PolicyRequest {
    pub fn is_empty(&self) -> bool {
        self.base.is_none()
            && self.vstp.is_none()
            && self.vapm.is_none()
            && self.vaqm.is_none()
            && self.viep.is_none()
            && self.vibs.is_none()
            && self.gaming.is_none()
            && self.intelligent.is_none()
            && self.sube.is_none()
    }

    pub fn validate(&self) -> Result<(), String> {
        if self.is_empty() {
            return Err("policy request must specify at least one setting".to_string());
        }
        if let Some(ref base) = self.base
            && !is_valid_base_profile(base)
        {
            return Err(format!("invalid base profile '{base}'"));
        }
        for (name, val) in [
            ("vstp", self.vstp),
            ("vapm", self.vapm),
            ("vaqm", self.vaqm),
            ("viep", self.viep),
            ("vibs", self.vibs),
            ("gaming", self.gaming),
            ("sube", self.sube),
        ] {
            if let Some(v) = val
                && v > 1
            {
                return Err(format!("policy.{name} must be 0 or 1"));
            }
        }
        if let Some(v) = self.intelligent
            && v > 2
        {
            return Err("policy.intelligent must be 0, 1, or 2".to_string());
        }
        if self.base.is_some() && self.vaqm.is_some() {
            return Err(tr(
                "Base profile owns Auto Quiet (VAQM); omit VAQM or keep the current base profile.",
            ));
        }
        if self.base.as_deref() == Some("performance") && self.sube == Some(0) {
            return Err(tr(
                "Performance profile requires Enhanced Performance (SUBE) enabled.",
            ));
        }
        if self.base.as_deref() == Some("balanced-performance") && self.sube == Some(1) {
            return Err(tr(
                "Balanced Performance requires Enhanced Performance (SUBE) disabled.",
            ));
        }
        if self.intelligent.unwrap_or(0) >= 1
            && (self.base.as_deref() == Some("quiet") || self.vaqm == Some(1))
        {
            return Err(tr(
                "Intelligent cooling (VAIM) is cleared by firmware when Auto Quiet (VAQM) is active.",
            ));
        }
        if self.intelligent.unwrap_or(0) >= 1 && self.vapm == Some(1) {
            return Err(tr(
                "Intelligent cooling (VAIM) is cleared by firmware when Adaptive Power (VAPM) is active.",
            ));
        }
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PolicyField {
    Base,
    Vaqm,
    Vapm,
    Intelligent,
    Sube,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PolicyConflict {
    pub fields: Vec<PolicyField>,
    pub message: String,
}

/// Interactive GUI policy draft covering both the selected base profile and every overlay toggle.
/// Checked against firmware (`dsdt.dsl`) and kernel (`profile_transaction.c`) conflict rules
/// before building a wire `PolicyRequest`.
#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct PolicyDraft {
    pub base: Option<String>,
    pub vstp: bool,
    pub vapm: bool,
    pub vaqm: bool,
    pub viep: bool,
    pub vibs: bool,
    pub gaming: bool,
    pub intelligent: u32,
    pub sube: bool,
}

impl PolicyDraft {
    pub fn conflicts(&self) -> Vec<PolicyConflict> {
        let mut out = Vec::new();
        if let Some(ref base) = self.base {
            if base == "quiet" && !self.vaqm {
                out.push(PolicyConflict {
                    fields: vec![PolicyField::Base, PolicyField::Vaqm],
                    message: tr(
                        "Quiet base profile enables Auto Quiet (VAQM) automatically; turn VAQM on or pick another base profile.",
                    ),
                });
            } else if base != "quiet" && self.vaqm {
                out.push(PolicyConflict {
                    fields: vec![PolicyField::Base, PolicyField::Vaqm],
                    message: tr_fmt(
                        "Auto Quiet (VAQM) cannot be enabled under {profile} (firmware clears VAQM); turn VAQM off, or select Quiet or Keep current.",
                        &[("profile", &profile_display_name(base))],
                    ),
                });
            }
            if base == "performance" && !self.sube {
                out.push(PolicyConflict {
                    fields: vec![PolicyField::Base, PolicyField::Sube],
                    message: tr(
                        "Performance base profile requires Enhanced Performance (SUBE) enabled; turn SUBE on or select Balanced Performance.",
                    ),
                });
            }
            if base == "balanced-performance" && self.sube {
                out.push(PolicyConflict {
                    fields: vec![PolicyField::Base, PolicyField::Sube],
                    message: tr(
                        "Balanced Performance requires Enhanced Performance (SUBE) disabled; turn SUBE off or select Performance.",
                    ),
                });
            }
        }
        if self.intelligent >= 1 && (self.base.as_deref() == Some("quiet") || self.vaqm) {
            let mut fields = vec![PolicyField::Intelligent, PolicyField::Vaqm];
            if self.base.as_deref() == Some("quiet") {
                fields.push(PolicyField::Base);
            }
            out.push(PolicyConflict {
                fields,
                message: tr(
                    "Intelligent cooling (VAIM) is cleared by firmware when Auto Quiet (VAQM) is active; disable one of them.",
                ),
            });
        }
        if self.intelligent >= 1 && self.vapm {
            out.push(PolicyConflict {
                fields: vec![PolicyField::Intelligent, PolicyField::Vapm],
                message: tr(
                    "Intelligent cooling (VAIM) is cleared by firmware when Adaptive Power (VAPM) is active; disable one of them.",
                ),
            });
        }
        out
    }

    pub fn to_request(&self) -> Result<PolicyRequest, Vec<PolicyConflict>> {
        let conflicts = self.conflicts();
        if !conflicts.is_empty() {
            return Err(conflicts);
        }
        Ok(PolicyRequest {
            base: self.base.clone(),
            vstp: Some(u32::from(self.vstp)),
            vapm: Some(u32::from(self.vapm)),
            vaqm: if self.base.is_none() {
                Some(u32::from(self.vaqm))
            } else {
                None
            },
            viep: Some(u32::from(self.viep)),
            vibs: Some(u32::from(self.vibs)),
            gaming: Some(u32::from(self.gaming)),
            intelligent: Some(self.intelligent.min(2)),
            sube: Some(u32::from(self.sube)),
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct PowerConfig {
    pub limits: [u32; 2],
}

impl PowerConfig {
    pub fn validate(&self) -> Result<(), String> {
        validate_power_limits(self.limits[0], self.limits[1])
    }
}

pub fn validate_power_limits(cpl1: u32, cpl2: u32) -> Result<(), String> {
    if !(POWER_CPL1_MIN..=POWER_CPL1_MAX).contains(&cpl1) {
        return Err(format!(
            "CPL1 must be {POWER_CPL1_MIN}..={POWER_CPL1_MAX} W"
        ));
    }
    if !(POWER_CPL2_MIN..=POWER_CPL2_MAX).contains(&cpl2) {
        return Err(format!(
            "CPL2 must be {POWER_CPL2_MIN}..={POWER_CPL2_MAX} W"
        ));
    }
    if cpl2 < cpl1 {
        return Err("CPL2 must be greater than or equal to CPL1".to_string());
    }
    Ok(())
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ControllerConfig {
    pub schema: u32,
    pub mode: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub targets: Option<[u32; 2]>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub duration_seconds: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub curves: Option<[ConfigCurve; 2]>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub policy: Option<PolicyRequest>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub power: Option<PowerConfig>,
}

impl ControllerConfig {
    pub fn parse_json(raw: &str) -> Result<Self, String> {
        if raw.len() > MAX_CONFIG_BYTES {
            return Err(format!(
                "configuration exceeds maximum size ({MAX_CONFIG_BYTES} bytes)"
            ));
        }
        let cfg: Self =
            serde_json::from_str(raw).map_err(|e| format!("invalid JSON configuration: {e}"))?;
        cfg.validate()?;
        Ok(cfg)
    }

    pub fn to_pretty_json(&self) -> Result<String, String> {
        self.validate()?;
        serde_json::to_string_pretty(self)
            .map_err(|e| format!("failed to format configuration JSON: {e}"))
    }

    pub fn validate(&self) -> Result<(), String> {
        if self.schema != 1 {
            return Err(format!("unsupported configuration schema {}", self.schema));
        }
        match self.mode.as_str() {
            "automatic" => {
                if self.targets.is_some()
                    || self.duration_seconds.is_some()
                    || self.curves.is_some()
                {
                    return Err(
                        "automatic mode forbids targets, duration_seconds, and curves".to_string(),
                    );
                }
            }
            "manual" => {
                if self.curves.is_some() {
                    return Err("manual mode forbids curves".to_string());
                }
                if self.power.is_some() {
                    return Err(
                        "manual fan mode cannot be combined with power limits (kernel returns EBUSY)"
                            .to_string(),
                    );
                }
                let targets = self
                    .targets
                    .ok_or_else(|| "manual mode requires targets".to_string())?;
                if targets[0] > FAN_RPM_MAX || targets[1] > FAN_RPM_MAX {
                    return Err(format!("fan targets must be 0..={FAN_RPM_MAX} RPM"));
                }
                if let Some(dur) = self.duration_seconds
                    && !(DURATION_MIN..=DURATION_MAX).contains(&dur)
                {
                    return Err(format!(
                        "duration_seconds must be {DURATION_MIN}..={DURATION_MAX}"
                    ));
                }
            }
            "curve" => {
                if self.targets.is_some() || self.duration_seconds.is_some() {
                    return Err("curve mode forbids targets and duration_seconds".to_string());
                }
                let curves = self
                    .curves
                    .as_ref()
                    .ok_or_else(|| "curve mode requires two curves".to_string())?;
                Curve::from_config_curve(&curves[0]).map_err(|e| format!("fan 1: {e}"))?;
                Curve::from_config_curve(&curves[1]).map_err(|e| format!("fan 2: {e}"))?;
            }
            other => {
                return Err(format!(
                    "invalid mode '{other}' (expected automatic, manual, or curve)"
                ));
            }
        }
        if let Some(ref policy) = self.policy {
            policy.validate()?;
        }
        if let Some(ref power) = self.power {
            power.validate()?;
        }
        Ok(())
    }

    pub fn from_live_status(
        status: &ControllerStatus,
        include_power: bool,
    ) -> Result<Self, String> {
        let mode = match status.fan.mode.as_str() {
            "manual" | "timed" => "manual",
            "curve" => "curve",
            _ => "automatic",
        }
        .to_string();

        let (targets, duration_seconds, curves) = match mode.as_str() {
            "manual" => {
                let dur = if status.fan.session_remaining_ms > 0 {
                    Some(
                        status
                            .fan
                            .session_remaining_ms
                            .div_ceil(1000)
                            .clamp(1, u64::from(DURATION_MAX)) as u32,
                    )
                } else {
                    None
                };
                (Some(status.fan.targets), dur, None)
            }
            "curve" => {
                if !status.fan.curves[0].configured || !status.fan.curves[1].configured {
                    return Err("cannot snapshot curve mode: curves are not configured".to_string());
                }
                (
                    None,
                    None,
                    Some([
                        status.fan.curves[0].to_config_curve(),
                        status.fan.curves[1].to_config_curve(),
                    ]),
                )
            }
            _ => (None, None, None),
        };

        let policy = status.policy.inferred_base_profile().map(|base| {
            let vapm = status.policy.flag("vapm");
            let mut intel = status.policy.inferred_intelligent();
            if intel >= 1 && (base == "quiet" || vapm) {
                intel = 0;
            }
            let sube = match base {
                "performance" => 1,
                "balanced-performance" => 0,
                _ => u32::from(status.policy.sube != 0),
            };
            PolicyRequest {
                base: Some(base.to_string()),
                vstp: Some(u32::from(status.policy.flag("vstp"))),
                vapm: Some(u32::from(vapm)),
                // Base profile owns VAQM; omit explicit vaqm when base is set.
                vaqm: None,
                viep: Some(u32::from(status.policy.flag("viep"))),
                vibs: Some(u32::from(status.policy.flag("vibs"))),
                gaming: Some(u32::from(status.policy.gaming)),
                intelligent: Some(intel),
                sube: Some(sube),
            }
        });

        let power = if include_power
            && mode != "manual"
            && status.power.qualified
            && validate_power_limits(status.power.limits_watts[0], status.power.limits_watts[1])
                .is_ok()
        {
            Some(PowerConfig {
                limits: status.power.limits_watts,
            })
        } else {
            None
        };

        let cfg = Self {
            schema: 1,
            mode,
            targets,
            duration_seconds,
            curves,
            policy,
            power,
        };
        cfg.validate()?;
        Ok(cfg)
    }

    pub fn summary(&self) -> String {
        let mut parts = Vec::new();
        match self.mode.as_str() {
            "automatic" => parts.push(tr("Fans: Automatic")),
            "manual" => {
                let t = self.targets.unwrap_or([0, 0]);
                if let Some(d) = self.duration_seconds {
                    parts.push(tr_fmt(
                        "Fans: Timed {f1} / {f2} RPM ({secs}s)",
                        &[
                            ("f1", &t[0].to_string()),
                            ("f2", &t[1].to_string()),
                            ("secs", &d.to_string()),
                        ],
                    ));
                } else {
                    parts.push(tr_fmt(
                        "Fans: Manual {f1} / {f2} RPM",
                        &[("f1", &t[0].to_string()), ("f2", &t[1].to_string())],
                    ));
                }
            }
            "curve" => parts.push(tr("Fans: Custom Curves")),
            _ => {}
        }
        if let Some(ref p) = self.policy
            && let Some(ref base) = p.base
        {
            parts.push(tr_fmt(
                "Profile: {profile}",
                &[("profile", &profile_display_name(base))],
            ));
        }
        if let Some(ref pw) = self.power {
            parts.push(tr_fmt(
                "CPL: {cpl1} / {cpl2} W",
                &[
                    ("cpl1", &pw.limits[0].to_string()),
                    ("cpl2", &pw.limits[1].to_string()),
                ],
            ));
        }
        parts.join("  •  ")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn valid_curve_config_roundtrip() {
        let json = r#"{
          "schema": 1,
          "mode": "curve",
          "policy": {"base": "performance", "gaming": 0},
          "power": {"limits": [85, 105]},
          "curves": [
            {
              "source": 1,
              "hysteresis_mc": 3000,
              "rise_ms": 2000,
              "fall_ms": 5000,
              "points": [[50000, 2200], [70000, 3200], [85000, 4400]]
            },
            {
              "source": 2,
              "hysteresis_mc": 3000,
              "rise_ms": 2000,
              "fall_ms": 5000,
              "points": [[50000, 2200], [65000, 3200], [75000, 4400]]
            }
          ]
        }"#;
        let cfg = ControllerConfig::parse_json(json).expect("valid config");
        let pretty = cfg.to_pretty_json().expect("pretty json");
        let reparsed = ControllerConfig::parse_json(&pretty).expect("reparsed");
        assert_eq!(cfg, reparsed);
    }

    #[test]
    fn rejects_manual_plus_power() {
        let json = r#"{
          "schema": 1,
          "mode": "manual",
          "targets": [3200, 3400],
          "power": {"limits": [70, 85]}
        }"#;
        let err = ControllerConfig::parse_json(json).unwrap_err();
        assert!(err.contains("manual"), "{err}");
    }

    #[test]
    fn rejects_unknown_keys() {
        let json = r#"{"schema": 1, "mode": "automatic", "extra": 123}"#;
        assert!(ControllerConfig::parse_json(json).is_err());
    }

    #[test]
    fn rejects_power_cpl2_below_cpl1() {
        assert!(validate_power_limits(85, 70).is_err());
        assert!(validate_power_limits(34, 85).is_err());
        assert!(validate_power_limits(96, 115).is_err());
        assert!(validate_power_limits(95, 116).is_err());
        assert!(validate_power_limits(35, 35).is_ok());
        assert!(validate_power_limits(95, 115).is_ok());
    }

    #[test]
    fn rejects_contradictory_policy() {
        // Explicit vaqm combined with any base profile is rejected (base owns VAQM)
        let req = PolicyRequest {
            base: Some("performance".to_string()),
            vaqm: Some(1),
            ..Default::default()
        };
        assert!(req.validate().is_err());

        let req_q = PolicyRequest {
            base: Some("quiet".to_string()),
            vaqm: Some(0),
            ..Default::default()
        };
        assert!(req_q.validate().is_err());

        // SUBE contradictions with Performance / Balanced Performance
        let req_sube0 = PolicyRequest {
            base: Some("performance".to_string()),
            sube: Some(0),
            ..Default::default()
        };
        assert!(req_sube0.validate().is_err());

        let req_sube1 = PolicyRequest {
            base: Some("balanced-performance".to_string()),
            sube: Some(1),
            ..Default::default()
        };
        assert!(req_sube1.validate().is_err());

        // Intelligent cooling cleared by firmware when Quiet/VAQM or VAPM is active
        let req_iq = PolicyRequest {
            base: Some("quiet".to_string()),
            intelligent: Some(1),
            ..Default::default()
        };
        assert!(req_iq.validate().is_err());

        let req_iv = PolicyRequest {
            vapm: Some(1),
            intelligent: Some(2),
            ..Default::default()
        };
        assert!(req_iv.validate().is_err());

        // Interactive PolicyDraft conflict detection (e.g. VAQM under Performance + SUBE)
        let draft = PolicyDraft {
            base: Some("performance".to_string()),
            vaqm: true,
            sube: true,
            ..Default::default()
        };
        let conflicts = draft.conflicts();
        assert_eq!(conflicts.len(), 1);
        assert!(conflicts[0].fields.contains(&PolicyField::Vaqm));
        assert!(draft.to_request().is_err());

        // Valid Performance + SUBE + VAQM off builds clean PolicyRequest with vaqm omitted
        let ok_draft = PolicyDraft {
            base: Some("performance".to_string()),
            vaqm: false,
            sube: true,
            ..Default::default()
        };
        let wire = ok_draft.to_request().expect("valid performance draft");
        assert_eq!(wire.vaqm, None);
        assert_eq!(wire.sube, Some(1));
        assert!(wire.validate().is_ok());
    }

    #[test]
    fn curve_rejects_non_monotonic() {
        let mut c = Curve::default_for_fan(0);
        c.points[1].temp_mc = c.points[0].temp_mc;
        assert!(c.validate("fan1").is_err());

        let mut c2 = Curve::default_for_fan(0);
        c2.points[2].rpm = c2.points[1].rpm - 100;
        assert!(c2.validate("fan1").is_err());
    }

    #[test]
    fn policy_interpretation_describes_canonical_and_custom() {
        let mut pol = PolicyStatus {
            platform_profile: "performance".to_string(),
            fcmo: 0x0b,
            sube: 1,
            function: 0x0b,
            mode: 0x02,
            smmc: 0x02,
            ..Default::default()
        };
        pol.flags.insert("vmmc".to_string(), true);
        assert_eq!(pol.fcmo_interpretation().0, "Enhanced Performance (SUBE=1)");
        assert_eq!(pol.mode_interpretation(), "Performance");
        assert!(
            pol.classification_summary()
                .contains("Canonical Performance")
        );

        pol.platform_profile = "custom".to_string();
        pol.gaming = true;
        assert_eq!(pol.inferred_base_profile(), Some("performance"));
        assert!(pol.classification_summary().contains("Gaming"));

        pol.sube = 0;
        assert_eq!(pol.inferred_base_profile(), Some("balanced-performance"));
        pol.smmc = 0x03;
        assert_eq!(pol.inferred_base_profile(), Some("low-power"));
        pol.flags.insert("vmmc".to_string(), false);
        pol.smmc = 0x0f;
        assert_eq!(pol.inferred_base_profile(), Some("balanced"));
        pol.flags.insert("vaqm".to_string(), true);
        assert_eq!(pol.inferred_base_profile(), Some("quiet"));
    }

    #[test]
    fn telemetry_history_tracks_rolling_sequence() {
        let mut h = TelemetryHistory::new(4);
        assert_eq!(h.latest_seq(), None);
        for i in 0..6u32 {
            h.push(TelemetrySample {
                cpu_c: Some(50.0),
                gpu_c: Some(40.0),
                fan1_rpm: i * 100,
                fan2_rpm: i * 100,
            });
        }
        assert_eq!(h.samples().len(), 4);
        assert_eq!(h.latest_seq(), Some(5));
    }
}
