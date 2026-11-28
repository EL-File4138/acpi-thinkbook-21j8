# Fan Control ABI

Interface specification for telemetry, manual targets, timed sessions, curves,
and supervision on the `thinkbook_21j8` hwmon device
(`/sys/class/hwmon/hwmonN/`). Hardware and EC mechanics are documented in
`docs/HARDWARE_FACTS.md`.

## Activation and Ownership

- The module parameter `enable_control` defaults to `0` (read-only) at load time
  and can be toggled at runtime by root via `fan_control_enabled` (`1`/`0`).
  Manual, PWM, timed, and curve activation writes require `enable_control=1`;
  explicit automatic reset (`automatic` / `pwmN_enable=2`) works regardless.
  Disabling control (`echo 0 > fan_control_enabled`) while manual or curve fan
  ownership may be active automatically issues a global firmware reset (`0x64`)
  before clearing `enable_control`.
- Probe never writes firmware setters or resets fans. Initial ownership reports
  `unknown` rather than guessing from tachometers.
- Writes are root-only. All fan transactions, telemetry reads, monitor ticks,
  and curve updates serialize through the per-device `io_lock`.
- Telemetry and control reads return `-EBUSY` while attaching, detaching, or
  suspended.
- Successful manual or curve sessions persist in-kernel without a userspace
  heartbeat until reset, timed expiry, lifecycle cleanup, or supervisor
  recovery.

## Telemetry and Controls

| File | Access | Contract |
| --- | --- | --- |
| `fan1_input`, `fan2_input` | RO | Measured fan RPM via thermal WMI methods 3 and 5 (100-RPM granularity). |
| `temp1_input` – `temp7_input` | RO | Temperature in millidegrees °C via MBV `0x60` (`1=CPU DTS`, `2=GPU DTS`, `3=CPU thermistor`, `4=GPU thermistor`, `5=Charge thermistor`, `6=Ambient`, `7=USB 5V`). Firmware `0` reports `-ENODATA`. |
| `fan1_target`, `fan2_target` | RW | Requested RPM (`0..4600`, default `4600`). Writing applies the pair immediately while preserving the other channel's requested target. Nonzero values round upward to 100-RPM steps; `0` requests fan stop. Leaves curve mode. |
| `fan_targets` | RW | Two whitespace-separated RPM values (`0..4600`) applied as one paired request under one lock. Firmware dispatch remains two sequential MBV setters (`0x61`, `0x62`). |
| `pwm1`, `pwm2` | RW | Normalized `0..255` RPM compatibility mapping (`0` -> `0` RPM, `255` -> `4600` RPM), not electrical PWM duty. Writes leave curve mode. |
| `pwm1_enable`, `pwm2_enable` | RW | Shared controller switch: `1` applies manual requests, `2` globally resets both fans to firmware automatic (`0x64`), `0` requests both fans at `4600` RPM. Reads `1` (software control), `2` (acknowledged automatic), or error when `unknown`/`fault`. |
| `fan_control` | RW | Accepts `automatic`, `manual`, `curve`, or `timed N` (`N` in `1..86400` s). Timed mode applies current targets and requests global automatic reset on expiry. Reads `automatic`, `manual` (including timed), `curve`, `unknown`, or `fault`. |
| `fan_session_remaining_ms` | RO | Remaining timed-session milliseconds, or `0` for persistent/expired sessions. |
| `fan1_applied`, `fan2_applied` | RO | Last acknowledged applied targets (including safety override), or `-1` when unavailable. |
| `fan_control_enabled` | RW | Reads `1` if `enable_control=1`, else `0`. Root can write `1`/`0` (`true`/`false`, `y`/`n`) at runtime to enable or disable hardware writes; disabling resets manual fans back to firmware automatic control. |
| `fan_safety_override` | RO | `1` while the latched 4600/4600 RPM thermal override is active. |
| `fan_possibly_manual` | RO | `1` while firmware manual ownership may still be active (until ACK `0xac` from `0x64`). |
| `fan_last_error`, `fan_recovery_error` | RO | Most recent operation and reset diagnostic errno (`0` when clean). |

Requested targets can differ from applied targets after 100-RPM rounding,
safety override, or a failed write. Firmware automatic reset (`0x64`) is always
global to both fans; there is no per-fan automatic mode.

## Custom Curves

Configure curves while curve mode is inactive (configuring curves never invokes
firmware and does not require `enable_control=1`):

- `fan1_curve`, `fan2_curve` (RW): atomically replaces one channel's curve:

  ```text
  source hysteresis_mc rise_ms fall_ms temperature_mc:rpm [temperature_mc:rpm ...]
  ```

- `fan_curves` (WO): atomically replaces both curves separated by one `|`; both
  must validate before either changes.
- `fan_curve_generation` (RO): increments once per successful single or paired
  curve replacement.

Validation and evaluation rules:

- `source`: `1..7` (matches `temp1_input`..`temp7_input`).
- `hysteresis_mc`: `0..20000` m°C; `rise_ms`, `fall_ms`: `0..60000` ms.
- `points`: `1..16` pairs, strictly increasing temperatures (`0..150000` m°C),
  nondecreasing RPM (`0..4600`). Values outside endpoints clamp to endpoints.
- Stepwise evaluation (no interpolation). Curve runtime state resets on
  activation or replacement.
- A rise or fall delay runs while temperature continuously supports a level
  above or below the active level; at expiry the curve advances to the most
  extreme level supported throughout the interval. Returning to the active level
  cancels the pending transition.
- Writing `curve` to `fan_control` requires both curves configured. Only changed
  quantized targets invoke firmware setters. An unavailable selected sensor
  triggers global automatic recovery.

## Supervision and Lifecycle

- A `WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM` workqueue samples both
  tachometers, CPU/GPU DTS, and the passive policy snapshot every 250 ms while
  manual or curve control is active.
- **Thermal override**: CPU DTS >= 90 °C or GPU DTS >= 80 °C latches a paired
  4600/4600 RPM override until another explicit request or reset.
- **Automatic recovery triggers**: mandatory telemetry read error, sample
  duration > 1 s, a nonzero applied fan running below half its target after the
  10-second spin-up settling window (re-armed on target increases after window
  expiry; zero targets do not count as stalls), timed-session expiry (boottime),
  or any observed change/unavailability in the passive policy snapshot.
- **Reset schedule**: global `0x64` requires ACK `0xac`. Failed reset retries
  five times at 200 ms intervals, then backs off at 5, 10, 20, 40, and 60 s
  (capped at 60 s).
- **Module and power lifecycle**:
  - Active manual ownership pins the module reference (`try_module_get`).
  - Suspend/hibernate preparation blocks writes and resets manual fans; a failed
    reset vetoes preparation (`NOTIFY_BAD`) and resumes recovery retries. Resume
    does not automatically replay manual or curve state (use opt-in userspace
    restoration in `docs/CONTROLLER_CONFIGURATION.md` if desired).
  - Orderly reboot/shutdown attempts global reset.
  - Because manual mode bypasses EC autonomous thermal escalation and WMI calls
    are synchronous and uncancellable, software cannot guarantee cooling during
    a kernel hang or permanently blocked firmware call.
