// SPDX-License-Identifier: GPL-2.0-only

use crate::model::{
    BUS_NAME, ControllerStatus, Curve, CurvePoint, FAN_COUNT, FanStatus, INTERFACE_NAME,
    OBJECT_PATH, POLICY_FLAG_NAMES, PolicyRequest, PolicyStatus, PowerStatus, TEMP_COUNT,
    TEMP_DEFAULT_LABELS, TelemetrySnapshot, TempReading,
};
use gtk4::gio;
use gtk4::glib;
use gtk4::prelude::*;
use std::collections::BTreeMap;

const DEFAULT_TIMEOUT_MS: i32 = 15_000;
const AUTH_TIMEOUT_MS: i32 = 120_000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DbusErrorKind {
    Unauthorized,
    InvalidArgument,
    Unavailable,
    Busy,
    ControlDisabled,
    DirtyState,
    DaemonUnavailable,
    Failed,
}

#[derive(Debug, Clone)]
pub struct DbusError {
    pub kind: DbusErrorKind,
    pub message: String,
}

impl DbusError {
    pub fn from_glib(err: &glib::Error) -> Self {
        let remote = gio::DBusError::remote_error(err)
            .map(|s| s.to_string())
            .unwrap_or_default();

        let kind = match remote.as_str() {
            "io.github.el_file4138.ThinkBook21J8.Error.Unauthorized" => DbusErrorKind::Unauthorized,
            "io.github.el_file4138.ThinkBook21J8.Error.InvalidArgument" => {
                DbusErrorKind::InvalidArgument
            }
            "io.github.el_file4138.ThinkBook21J8.Error.Unavailable" => DbusErrorKind::Unavailable,
            "io.github.el_file4138.ThinkBook21J8.Error.Busy" => DbusErrorKind::Busy,
            "io.github.el_file4138.ThinkBook21J8.Error.ControlDisabled" => {
                DbusErrorKind::ControlDisabled
            }
            "io.github.el_file4138.ThinkBook21J8.Error.DirtyState" => DbusErrorKind::DirtyState,
            "org.freedesktop.DBus.Error.ServiceUnknown"
            | "org.freedesktop.DBus.Error.NameHasNoOwner"
            | "org.freedesktop.DBus.Error.Spawn.ServiceNotFound"
            | "org.freedesktop.DBus.Error.Spawn.ExecFailed"
            | "org.freedesktop.DBus.Error.NoReply" => DbusErrorKind::DaemonUnavailable,
            _ => DbusErrorKind::Failed,
        };

        let raw_msg = err.message().to_string();
        let cleaned = strip_gdbus_prefix(&raw_msg);
        Self {
            kind,
            message: cleaned,
        }
    }
}

impl std::fmt::Display for DbusError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.message)
    }
}

fn strip_gdbus_prefix(msg: &str) -> String {
    if let Some(rest) = msg.strip_prefix("GDBus.Error:")
        && let Some((_name, detail)) = rest.split_once(": ")
    {
        return detail.trim().to_string();
    }
    msg.trim().to_string()
}

#[derive(Clone)]
pub struct ControllerClient {
    proxy: gio::DBusProxy,
}

impl ControllerClient {
    pub async fn connect(use_session_bus: bool) -> Result<Self, DbusError> {
        let bus_type = if use_session_bus {
            gio::BusType::Session
        } else {
            gio::BusType::System
        };
        let proxy = gio::DBusProxy::for_bus_future(
            bus_type,
            gio::DBusProxyFlags::NONE,
            None,
            BUS_NAME,
            OBJECT_PATH,
            INTERFACE_NAME,
        )
        .await
        .map_err(|e| DbusError::from_glib(&e))?;
        Ok(Self { proxy })
    }

    pub fn proxy(&self) -> &gio::DBusProxy {
        &self.proxy
    }

    pub async fn get_status(&self) -> Result<ControllerStatus, DbusError> {
        let reply = self
            .proxy
            .call_future(
                "GetStatus",
                None,
                gio::DBusCallFlags::NONE,
                DEFAULT_TIMEOUT_MS,
            )
            .await
            .map_err(|e| DbusError::from_glib(&e))?;
        parse_status_reply(&reply)
    }

    pub async fn get_telemetry(&self) -> Result<TelemetrySnapshot, DbusError> {
        let reply = self
            .proxy
            .call_future(
                "GetTelemetry",
                None,
                gio::DBusCallFlags::NONE,
                DEFAULT_TIMEOUT_MS,
            )
            .await
            .map_err(|e| DbusError::from_glib(&e))?;
        parse_telemetry_reply(&reply)
    }

    pub async fn get_saved_configuration(&self) -> Result<String, DbusError> {
        let reply = self
            .proxy
            .call_future(
                "GetSavedConfiguration",
                None,
                gio::DBusCallFlags::NONE,
                DEFAULT_TIMEOUT_MS,
            )
            .await
            .map_err(|e| DbusError::from_glib(&e))?;
        let text = reply.child_value(0).get::<String>().unwrap_or_default();
        Ok(text)
    }

    pub async fn set_control_enabled(&self, enabled: bool) -> Result<(), DbusError> {
        let args = (enabled,).to_variant();
        self.call_void("SetControlEnabled", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_fan_automatic(&self) -> Result<(), DbusError> {
        self.call_void("SetFanAutomatic", None, AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_fan_targets(&self, fan1_rpm: u32, fan2_rpm: u32) -> Result<(), DbusError> {
        let args = (fan1_rpm, fan2_rpm).to_variant();
        self.call_void("SetFanTargets", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_fan_timed(
        &self,
        fan1_rpm: u32,
        fan2_rpm: u32,
        duration_seconds: u32,
    ) -> Result<(), DbusError> {
        let args = (fan1_rpm, fan2_rpm, duration_seconds).to_variant();
        self.call_void("SetFanTimed", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_fan_curves(
        &self,
        fan1: &Curve,
        fan2: &Curve,
        activate: bool,
    ) -> Result<(), DbusError> {
        let c1 = encode_curve_variant(fan1);
        let c2 = encode_curve_variant(fan2);
        let args = glib::Variant::tuple_from_iter([c1, c2, activate.to_variant()]);
        self.call_void("SetFanCurves", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_platform_profile(&self, profile: &str) -> Result<(), DbusError> {
        let args = (profile,).to_variant();
        self.call_void("SetPlatformProfile", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn set_policy(&self, req: &PolicyRequest) -> Result<(), DbusError> {
        let dict = encode_policy_variant(req);
        let args = glib::Variant::tuple_from_iter([dict]);
        self.call_void("SetPolicy", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn reconcile_policy(&self) -> Result<(), DbusError> {
        self.call_void("ReconcilePolicy", None, AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn recover_policy(&self) -> Result<(), DbusError> {
        self.call_void("RecoverPolicy", None, AUTH_TIMEOUT_MS).await
    }

    pub async fn set_power_limits(&self, cpl1: u32, cpl2: u32) -> Result<(), DbusError> {
        let args = (cpl1, cpl2).to_variant();
        self.call_void("SetPowerLimits", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn reconcile_power(&self) -> Result<(), DbusError> {
        self.call_void("ReconcilePower", None, AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn apply_configuration(&self, json: &str) -> Result<(), DbusError> {
        let args = (json,).to_variant();
        self.call_void("ApplyConfiguration", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn save_configuration(&self, json: &str) -> Result<(), DbusError> {
        let args = (json,).to_variant();
        self.call_void("SaveConfiguration", Some(&args), AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn clear_configuration(&self) -> Result<(), DbusError> {
        self.call_void("ClearConfiguration", None, AUTH_TIMEOUT_MS)
            .await
    }

    pub async fn restore_configuration(&self) -> Result<(), DbusError> {
        self.call_void("RestoreConfiguration", None, AUTH_TIMEOUT_MS)
            .await
    }

    async fn call_void(
        &self,
        method: &str,
        params: Option<&glib::Variant>,
        timeout_ms: i32,
    ) -> Result<(), DbusError> {
        self.proxy
            .call_future(method, params, gio::DBusCallFlags::NONE, timeout_ms)
            .await
            .map(|_| ())
            .map_err(|e| DbusError::from_glib(&e))
    }
}

/* ---------- Variant Encoding ---------- */

pub fn encode_curve_variant(curve: &Curve) -> glib::Variant {
    let dict = glib::VariantDict::new(None);
    dict.insert("source", curve.source);
    dict.insert("hysteresis_mc", curve.hysteresis_mc);
    dict.insert("rise_ms", curve.rise_ms);
    dict.insert("fall_ms", curve.fall_ms);
    let points: Vec<(i32, u32)> = curve.points.iter().map(|p| (p.temp_mc, p.rpm)).collect();
    dict.insert("points", points);
    dict.end()
}

pub fn encode_policy_variant(req: &PolicyRequest) -> glib::Variant {
    let dict = glib::VariantDict::new(None);
    if let Some(ref base) = req.base {
        dict.insert("base", base.as_str());
    }
    if let Some(v) = req.vstp {
        dict.insert("vstp", v);
    }
    if let Some(v) = req.vapm {
        dict.insert("vapm", v);
    }
    if let Some(v) = req.vaqm {
        dict.insert("vaqm", v);
    }
    if let Some(v) = req.viep {
        dict.insert("viep", v);
    }
    if let Some(v) = req.vibs {
        dict.insert("vibs", v);
    }
    if let Some(v) = req.gaming {
        dict.insert("gaming", v);
    }
    if let Some(v) = req.intelligent {
        dict.insert("intelligent", v);
    }
    if let Some(v) = req.sube {
        dict.insert("sube", v);
    }
    dict.end()
}

/* ---------- Variant Decoding ---------- */

fn dict_bool(dict: &glib::VariantDict, key: &str) -> bool {
    dict.lookup::<bool>(key).ok().flatten().unwrap_or(false)
}

fn dict_u32(dict: &glib::VariantDict, key: &str) -> u32 {
    dict.lookup::<u32>(key).ok().flatten().unwrap_or(0)
}

fn dict_i32(dict: &glib::VariantDict, key: &str) -> i32 {
    dict.lookup::<i32>(key).ok().flatten().unwrap_or(0)
}

fn dict_u64(dict: &glib::VariantDict, key: &str) -> u64 {
    dict.lookup::<u64>(key).ok().flatten().unwrap_or(0)
}

fn dict_string(dict: &glib::VariantDict, key: &str) -> String {
    dict.lookup::<String>(key)
        .ok()
        .flatten()
        .unwrap_or_default()
}

fn dict_u32_pair(dict: &glib::VariantDict, key: &str) -> [u32; 2] {
    let v = dict
        .lookup::<Vec<u32>>(key)
        .ok()
        .flatten()
        .unwrap_or_default();
    [
        v.first().copied().unwrap_or(0),
        v.get(1).copied().unwrap_or(0),
    ]
}

fn dict_i32_pair(dict: &glib::VariantDict, key: &str) -> [i32; 2] {
    let v = dict
        .lookup::<Vec<i32>>(key)
        .ok()
        .flatten()
        .unwrap_or_default();
    [
        v.first().copied().unwrap_or(-1),
        v.get(1).copied().unwrap_or(-1),
    ]
}

fn parse_temperatures_var(var: Option<glib::Variant>) -> Vec<TempReading> {
    let mut out = Vec::with_capacity(TEMP_COUNT);
    if let Some(arr) = var {
        for idx in 0..arr.n_children() {
            let item = arr.child_value(idx);
            let d = glib::VariantDict::new(Some(&item));
            let channel = dict_u32(&d, "channel");
            let label = dict_string(&d, "label");
            let millidegrees = dict_i32(&d, "millidegrees");
            let valid = dict_bool(&d, "valid");
            out.push(TempReading {
                channel: if channel > 0 {
                    channel
                } else {
                    (idx + 1) as u32
                },
                label: if label.is_empty() {
                    TEMP_DEFAULT_LABELS
                        .get(idx)
                        .copied()
                        .unwrap_or("Sensor")
                        .to_string()
                } else {
                    label
                },
                millidegrees,
                valid,
            });
        }
    }
    if out.is_empty() {
        return TelemetrySnapshot::default().temperatures;
    }
    out
}

fn parse_curve_var(var: &glib::Variant, fan_idx: usize) -> Curve {
    let d = glib::VariantDict::new(Some(var));
    let configured = dict_bool(&d, "configured");
    let source = dict_u32(&d, "source");
    let hysteresis_mc = dict_u32(&d, "hysteresis_mc");
    let rise_ms = dict_u32(&d, "rise_ms");
    let fall_ms = dict_u32(&d, "fall_ms");

    let mut points = Vec::new();
    if let Some(pts_var) = d.lookup_value("points", None) {
        for idx in 0..pts_var.n_children() {
            let pair = pts_var.child_value(idx);
            if pair.n_children() == 2 {
                let t = pair.child_value(0).get::<i32>().unwrap_or(0);
                let r = pair.child_value(1).get::<u32>().unwrap_or(0);
                points.push(CurvePoint { temp_mc: t, rpm: r });
            }
        }
    }

    if !configured || points.len() < 2 {
        let mut fallback = Curve::default_for_fan(fan_idx);
        fallback.configured = false;
        if (1..=TEMP_COUNT as u32).contains(&source) {
            fallback.source = source;
        }
        return fallback;
    }

    Curve {
        configured: true,
        source: source.clamp(1, TEMP_COUNT as u32),
        hysteresis_mc,
        rise_ms,
        fall_ms,
        points,
    }
}

fn parse_telemetry_reply(reply: &glib::Variant) -> Result<TelemetrySnapshot, DbusError> {
    if reply.n_children() < 1 {
        return Err(DbusError {
            kind: DbusErrorKind::Failed,
            message: "Empty GetTelemetry response".to_string(),
        });
    }
    let root = glib::VariantDict::new(Some(&reply.child_value(0)));
    let fan_rpm = dict_u32_pair(&root, "fan_rpm");
    let temperatures = parse_temperatures_var(root.lookup_value("temperatures", None));
    Ok(TelemetrySnapshot {
        fan_rpm,
        temperatures,
    })
}

fn parse_status_reply(reply: &glib::Variant) -> Result<ControllerStatus, DbusError> {
    if reply.n_children() < 1 {
        return Err(DbusError {
            kind: DbusErrorKind::Failed,
            message: "Empty GetStatus response".to_string(),
        });
    }
    let root = glib::VariantDict::new(Some(&reply.child_value(0)));
    let available = dict_bool(&root, "available");
    let control_enabled = dict_bool(&root, "control_enabled");
    let temperatures = parse_temperatures_var(root.lookup_value("temperatures", None));

    let fan = if let Some(fan_var) = root.lookup_value("fan", None) {
        let fd = glib::VariantDict::new(Some(&fan_var));
        let mut curves = [Curve::default_for_fan(0), Curve::default_for_fan(1)];
        if let Some(curves_var) = fd.lookup_value("curves", None) {
            for (idx, slot) in curves
                .iter_mut()
                .enumerate()
                .take(FAN_COUNT.min(curves_var.n_children()))
            {
                *slot = parse_curve_var(&curves_var.child_value(idx), idx);
            }
        }
        FanStatus {
            mode: dict_string(&fd, "mode"),
            rpm: dict_u32_pair(&fd, "rpm"),
            targets: dict_u32_pair(&fd, "targets"),
            applied: dict_i32_pair(&fd, "applied"),
            session_remaining_ms: dict_u64(&fd, "session_remaining_ms"),
            safety_override: dict_bool(&fd, "safety_override"),
            possibly_manual: dict_bool(&fd, "possibly_manual"),
            curve_generation: dict_u32(&fd, "curve_generation"),
            curves,
            last_error: dict_i32(&fd, "last_error"),
            recovery_error: dict_i32(&fd, "recovery_error"),
        }
    } else {
        FanStatus::default()
    };

    let policy = if let Some(pol_var) = root.lookup_value("policy", None) {
        let pd = glib::VariantDict::new(Some(&pol_var));
        let mut flags = BTreeMap::new();
        if let Some(flags_var) = pd.lookup_value("flags", None) {
            if let Some(map) = BTreeMap::<String, bool>::from_variant(&flags_var) {
                for name in POLICY_FLAG_NAMES {
                    flags.insert(name.to_string(), map.get(name).copied().unwrap_or(false));
                }
            } else if flags_var.is_type(glib::VariantTy::VARDICT) {
                let fl = glib::VariantDict::new(Some(&flags_var));
                for name in POLICY_FLAG_NAMES {
                    flags.insert(name.to_string(), dict_bool(&fl, name));
                }
            }
        }
        let choices = pd
            .lookup::<Vec<String>>("platform_profile_choices")
            .ok()
            .flatten()
            .unwrap_or_default();
        PolicyStatus {
            platform_profile: dict_string(&pd, "platform_profile"),
            platform_profile_choices: choices,
            fcmo: dict_u32(&pd, "fcmo"),
            sube: dict_u32(&pd, "sube"),
            function: dict_u32(&pd, "function"),
            mode: dict_u32(&pd, "mode"),
            flags_raw: dict_u32(&pd, "flags_raw"),
            flags,
            gaming: dict_bool(&pd, "gaming"),
            smyh: dict_u32(&pd, "smyh"),
            smmc: dict_u32(&pd, "smmc"),
            saim: dict_u32(&pd, "saim"),
            dirty: dict_bool(&pd, "dirty"),
            operation_error: dict_i32(&pd, "operation_error"),
            recovery_error: dict_i32(&pd, "recovery_error"),
        }
    } else {
        PolicyStatus::default()
    };

    let power = if let Some(pw_var) = root.lookup_value("power", None) {
        let pd = glib::VariantDict::new(Some(&pw_var));
        PowerStatus {
            qualified: dict_bool(&pd, "qualified"),
            limits_watts: dict_u32_pair(&pd, "limits_watts"),
            owned: dict_bool(&pd, "owned"),
            dirty: dict_bool(&pd, "dirty"),
            operation_error: dict_i32(&pd, "operation_error"),
            observation_error: dict_i32(&pd, "observation_error"),
        }
    } else {
        PowerStatus::default()
    };

    Ok(ControllerStatus {
        available,
        control_enabled,
        fan,
        temperatures,
        policy,
        power,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn strip_gdbus_error_prefix() {
        let s = "GDBus.Error:io.github.el_file4138.ThinkBook21J8.Error.Busy: power writes blocked during manual fan control";
        assert_eq!(
            strip_gdbus_prefix(s),
            "power writes blocked during manual fan control"
        );
    }

    #[test]
    fn curve_variant_roundtrip() {
        let orig = Curve::default_for_fan(0);
        let var = encode_curve_variant(&orig);
        let dict = glib::VariantDict::new(Some(&var));
        assert_eq!(dict_u32(&dict, "source"), orig.source);
        assert_eq!(dict_u32(&dict, "hysteresis_mc"), orig.hysteresis_mc);
        assert_eq!(dict_u32(&dict, "rise_ms"), orig.rise_ms);
        assert_eq!(dict_u32(&dict, "fall_ms"), orig.fall_ms);
        let pts = dict.lookup_value("points", None).unwrap();
        assert_eq!(pts.type_().as_str(), "a(iu)");
        assert_eq!(pts.n_children(), orig.points.len());
    }

    #[test]
    fn parse_status_accepts_asb_policy_flags() {
        let mut flags_map = BTreeMap::new();
        flags_map.insert("vstd".to_string(), true);
        flags_map.insert("vstp".to_string(), true);
        flags_map.insert("vapm".to_string(), false);

        let pol = glib::VariantDict::new(None);
        pol.insert("platform_profile", "performance");
        pol.insert_value("flags", &flags_map.to_variant());

        let root = glib::VariantDict::new(None);
        root.insert("available", true);
        root.insert("control_enabled", true);
        root.insert_value("policy", &pol.end());

        let reply = glib::Variant::tuple_from_iter([root.end()]);
        let status = parse_status_reply(&reply).unwrap();
        assert!(status.available);
        assert!(status.control_enabled);
        assert_eq!(status.policy.platform_profile, "performance");
        assert_eq!(status.policy.flags.get("vstd"), Some(&true));
        assert_eq!(status.policy.flags.get("vstp"), Some(&true));
        assert_eq!(status.policy.flags.get("vapm"), Some(&false));
    }
}
