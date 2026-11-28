# ThinkBook 21J8 D-Bus Control Interface

The privileged system daemon (`thinkbook-21j8d`, written in C against `libsystemd` `sd-bus`/`sd-event` and activated via `thinkbook-21j8-dbus.service`) exposes read and write control over the `thinkbook_21j8` kernel controller to unprivileged desktop clients, future GUIs, and the `thinkbookctl` CLI.

All hardware writes share `daemon/controller_core.c` validation, the cooperative machine lock (`/run/lock/thinkbook-validation.lock`), and retained `sysfs` hwmon directory-descriptor identity (`O_NOFOLLOW`, `SYSFS_MAGIC`, `st_dev` checks). The daemon never retries an uncertain firmware setter or implicitly reconciles dirty ownership.

## Bus Identity and Activation

| Property | Value |
|---|---|
| Bus | System bus (`DBUS_BUS_SYSTEM`) |
| Bus Name | `io.github.el_file4138.ThinkBook21J8` |
| Object Path | `/io/github/el_file4138/ThinkBook21J8` |
| Interface | `io.github.el_file4138.ThinkBook21J8.Controller1` |
| Daemon Binary | `/usr/libexec/thinkbook-21j8/thinkbook-21j8d` |
| CLI Binary | `/usr/bin/thinkbookctl` |
| Systemd Unit | `thinkbook-21j8-dbus.service` (D-Bus activated on demand) |
| D-Bus Policy | `/usr/share/dbus-1/system.d/io.github.el_file4138.ThinkBook21J8.conf` |
| D-Bus Activation | `/usr/share/dbus-1/system-services/io.github.el_file4138.ThinkBook21J8.service` |
| Polkit Policy | `/usr/share/polkit-1/actions/io.github.el_file4138.ThinkBook21J8.policy` |

The daemon polls cached properties every 1000 ms (configurable via `--poll-ms`) and emits standard `org.freedesktop.DBus.Properties.PropertiesChanged` signals on change. Polkit checks run asynchronously (`sd_bus_call_async`) so interactive authentication dialogs do not block read queries.

## Polkit Authorization

Read-only properties, `GetStatus`, `GetTelemetry`, and `GetSavedConfiguration` require no Polkit authorization. Every mutating method from a non-root caller invokes `org.freedesktop.PolicyKit1.Authority.CheckAuthorization` using the caller's `system-bus-name` subject with `AllowUserInteraction` (`1`):

| Polkit Action | Methods | `allow_any` | `allow_inactive` | `allow_active` |
|---|---|---|---|---|
| `io.github.el_file4138.ThinkBook21J8.control-fans` | `SetFanAutomatic`, `SetFanTargets`, `SetFanTimed`, `SetFanCurves`, `SetFanCurveMode` | `no` | `no` | `yes` |
| `io.github.el_file4138.ThinkBook21J8.control-policy` | `SetPlatformProfile`, `SetPolicy` | `no` | `no` | `yes` |
| `io.github.el_file4138.ThinkBook21J8.control-power` | `SetPowerLimits` | `no` | `no` | `yes` |
| `io.github.el_file4138.ThinkBook21J8.reconcile` | `ReconcilePolicy`, `RecoverPolicy`, `ReconcilePower` | `no` | `no` | `yes` |
| `io.github.el_file4138.ThinkBook21J8.toggle-control` | `SetControlEnabled` | `no` | `no` | `auth_admin_keep` |
| `io.github.el_file4138.ThinkBook21J8.manage-configuration` | `ApplyConfiguration`, `SaveConfiguration`, `ClearConfiguration`, `RestoreConfiguration` | `no` | `no` | `auth_admin_keep` |

Active local console sessions can adjust runtime fan, policy, and power controls without repeated password prompts, while remote or inactive sessions are denied and configuration management requires administrator authentication.

## Properties

All properties on `Controller1` are read-only and emit `PropertiesChanged`:

| Property | Type | Meaning |
|---|---|---|
| `Available` | `b` | Unique `thinkbook_21j8` hwmon controller is currently present. |
| `ControlEnabled` | `b` | Kernel module `enable_control=1` is active. |
| `PowerControlQualified` | `b` | Kernel module reports qualified writable power range (`1`). |
| `FanControlMode` | `s` | Current `fan_control` mode (`automatic`, `manual`, `curve`, or empty when unavailable). |
| `PlatformProfile` | `s` | Current `/sys/firmware/acpi/platform_profile` value. |
| `PlatformProfileChoices` | `as` | Available choices from `/sys/firmware/acpi/platform_profile_choices`. |
| `PolicyDirty` | `b` | `policy_dirty` flag; requires `ReconcilePolicy` before further policy writes. |
| `PowerOwned` | `b` | `power_owned` flag; indicates driver-applied CPL limits are tracked. |
| `PowerDirty` | `b` | `power_dirty` flag (for example after suspend while `PowerOwned` was true); requires `ReconcilePower` before further power writes. |

## Methods

### Read-Only Queries

- `GetTelemetry() -> (a{sv})`:
  - `fan_rpm` (`au`): `[fan1_rpm, fan2_rpm]`.
  - `temperatures` (`aa{sv}`): 7 dictionaries with `channel` (`u`, `1..7`), `label` (`s`), `millidegrees` (`i`), and `valid` (`b`). Channels returning `-ENODATA` report `valid=false`, `millidegrees=0`.
- `GetStatus() -> (a{sv})`:
  - Top-level keys: `available` (`b`), `control_enabled` (`b`), `fan` (`a{sv}`), `temperatures` (`aa{sv}`), `policy` (`a{sv}`), `power` (`a{sv}`).
  - `fan`: `mode` (`s`), `rpm` (`au`), `targets` (`au`), `applied` (`ai`), `session_remaining_ms` (`t`), `safety_override` (`b`), `possibly_manual` (`b`), `curve_generation` (`u`), `curves` (`aa{sv}`), `last_error` (`i`), `recovery_error` (`i`). Each curve dictionary contains `configured` (`b`), `source` (`u`), `hysteresis_mc` (`u`), `rise_ms` (`u`), `fall_ms` (`u`), `points` (`a(iu)`).
  - `policy`: `platform_profile` (`s`), `platform_profile_choices` (`as`), `fcmo` (`u`), `sube` (`u`), `function` (`u`), `mode` (`u`), `flags_raw` (`u`), `flags` (`a{sb}` for `vstd`, `vfbc`, `vmyh`, `vstp`, `vapm`, `vaqm`, `viep`, `vibs`, `vaaa`, `vmmc`, `vaim`), `gaming` (`b`), `smyh` (`u`), `smmc` (`u`), `saim` (`u`), `dirty` (`b`), `operation_error` (`i`), `recovery_error` (`i`).
  - `power`: `qualified` (`b`), `limits_watts` (`au`), `owned` (`b`), `dirty` (`b`), `operation_error` (`i`), `observation_error` (`i`).
- `GetSavedConfiguration() -> (s)`: returns formatted schema-1 JSON from `/etc/thinkbook-21j8/controller.json`, or `""` if no file exists.

### Hardware Write Control Gate

- `SetControlEnabled(b enabled)`: toggles runtime hardware write control by writing `1` or `0` to `fan_control_enabled` (Polkit action `toggle-control`, `auth_admin_keep`). Disabling control resets any active manual or curve fan override back to firmware automatic control.

### Fan Control

- `SetFanAutomatic()`: writes `automatic` to `fan_control`. Works even when `enable_control=0`.
- `SetFanTargets(u fan1_rpm, u fan2_rpm)`: writes persistent manual targets (`0..4600` RPM).
- `SetFanTimed(u fan1_rpm, u fan2_rpm, u duration_seconds)`: writes targets (`0..4600` RPM) and activates `timed <duration>` (`1..86400` seconds). On failure, attempts one `automatic` reset and reports the recovery result in the error message.
- `SetFanCurves(a{sv} fan1_curve, a{sv} fan2_curve, b activate)`: validates both curves (`source` `1..7`, `hysteresis_mc` `0..20000`, `rise_ms` `0..60000`, `fall_ms` `0..60000`, `points` `a(iu)` with `2..8` strictly ascending temperatures and non-decreasing RPM `0..4600`) and commits them atomically to `fan_curves`. When `activate` is `true` and curve mode is already active, resets to `automatic` before replacing curves and re-enabling `curve`.
- `SetFanCurveMode()`: activates previously programmed `fan_curves`.

### Platform Profile and DYTC/SUBE Policy

- `SetPlatformProfile(s profile)`: writes `base=<profile>` to `policy_request` (`low-power`, `quiet`, `balanced`, `balanced-performance`, `performance`). Because `thinkbook_21j8` coordinates through `ideapad_tb21j8_transaction`, `/sys/firmware/acpi/platform_profile` updates and notifies subscribers.
- `SetPolicy(a{sv} request)`: validates and submits a composed `policy_request` dictionary. Allowed keys: `base` (`s`), `vstp`, `vapm`, `vaqm`, `viep`, `vibs`, `gaming`, `sube` (`b` or `u` `0..1`), `intelligent` (`u` `0..2`). Contradictory combinations (explicit `vaqm` with `base`, `sube=0` with `base=performance`, `sube=1` with `base=balanced-performance`, or `intelligent=1|2` with `base=quiet`, `vaqm=1`, or `vapm=1`) are rejected before writing.
- `ReconcilePolicy()`: writes `adopt` to `policy_reconcile` to clear `policy_dirty` and adopt current firmware state.
- `RecoverPolicy()`: writes `recover=1` to `policy_request` (requires `enable_control=1` and `policy_dirty=0`).

### CPU Power Limits (CPL1 / CPL2)

- `SetPowerLimits(u cpl1_watts, u cpl2_watts)`: validates `35..95` W for CPL1, `35..115` W for CPL2, and `cpl2_watts >= cpl1_watts`, checks `power_control_qualified=1`, `power_dirty=0`, and `fan_possibly_manual=0`, then writes `power_request`.
- `ReconcilePower()`: writes `adopt` to `power_reconcile` to clear `power_dirty` and adopt observed CPL1/CPL2 values.

### Schema-1 Configuration Management

- `ApplyConfiguration(s config_json)`: validates and applies a schema-1 JSON document in staged order (`fan automatic` -> `policy` -> `power` -> `fan curves/targets`).
- `SaveConfiguration(s config_json)`: validates and atomically writes `/etc/thinkbook-21j8/controller.json` (`0600`, `root:root`).
- `ClearConfiguration()`: removes `/etc/thinkbook-21j8/controller.json` if it is a regular file.
- `RestoreConfiguration()`: loads `/etc/thinkbook-21j8/controller.json` and applies it once.

## Error Names

| D-Bus Error | Cause |
|---|---|
| `io.github.el_file4138.ThinkBook21J8.Error.Unauthorized` | Polkit denied or failed authorization. |
| `io.github.el_file4138.ThinkBook21J8.Error.InvalidArgument` | Out-of-bounds value, unknown key/profile, `cpl2 < cpl1`, or invalid schema-1 JSON. |
| `io.github.el_file4138.ThinkBook21J8.Error.Unavailable` | Controller missing, ambiguous hwmon match, or unqualified power range. |
| `io.github.el_file4138.ThinkBook21J8.Error.Busy` | Machine lock contended, driver suspended/detaching (`-EBUSY`), or power write attempted during manual fan control. |
| `io.github.el_file4138.ThinkBook21J8.Error.ControlDisabled` | Kernel module loaded with `enable_control=0` or write permission denied (`-EPERM`). |
| `io.github.el_file4138.ThinkBook21J8.Error.DirtyState` | `policy_dirty=1` or `power_dirty=1` (or `-EUCLEAN`); caller must explicitly reconcile first. |
| `io.github.el_file4138.ThinkBook21J8.Error.Failed` | Firmware I/O error or unexpected backend failure. |

## CLI Usage (`thinkbookctl`)

The `thinkbook-21j8` package installs `/usr/bin/thinkbookctl` as a native C client over `Controller1` (plus local `config validate` and root `restore` for early boot/resume without D-Bus):

```sh
thinkbookctl status
thinkbookctl status --json
thinkbookctl telemetry
thinkbookctl control on
thinkbookctl control off
thinkbookctl fan auto
thinkbookctl fan set 3200 3400
thinkbookctl fan timed 3600 3800 300
thinkbookctl fan curve
thinkbookctl profile balanced
thinkbookctl policy base=performance gaming=1
thinkbookctl policy reconcile
thinkbookctl policy recover
thinkbookctl power 70 85
thinkbookctl power reconcile
thinkbookctl config validate desired.json
thinkbookctl config show
thinkbookctl config apply desired.json
thinkbookctl config save desired.json
thinkbookctl config restore
thinkbookctl config clear
```

Pass `--session` to target a private session-bus test daemon (`daemon/thinkbook-21j8d --session --no-polkit --allow-fake-sysfs ...`).
