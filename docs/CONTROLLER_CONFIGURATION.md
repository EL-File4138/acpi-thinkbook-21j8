# Controller Configuration and Restoration

Userspace configuration validation, staged application, and opt-in boot/resume
restoration via `tools/controller_config.py`, `tools/controller_restore.py`, and
`integration/systemd/`.

## JSON Schema (Version 1)

A configuration file contains `schema: 1`, `mode` (`automatic`, `manual`, or
`curve`), and optional `policy` and `power` objects:

- `mode: "manual"` requires `targets`: `[fan1_rpm, fan2_rpm]` (`0..4600`,
  including `0`). Optional `duration_seconds` (`1..86400`) arms a timed manual
  session; omit it for persistent manual control.
- `mode: "curve"` requires `curves`: two curve objects, each with `source`
  (`1..7`), `hysteresis_mc` (`0..20000`), `rise_ms` and `fall_ms` (`0..60000`),
  and `points` (`1..16` `[temperature_mc, rpm]` pairs with strictly increasing
  temperatures in `0..150000` and nondecreasing RPM in `0..4600`).
- `mode: "automatic"` forbids `targets`, `duration_seconds`, and `curves`.
- Optional `policy`: keys match `docs/POLICY_CONTROL_ABI.md` (`base`, `vstp`,
  `vapm`, `vaqm`, `viep`, `vibs`, `gaming`, `intelligent`, `sube`); omitted keys
  mean KEEP.
- Optional `power`: `{"limits": [cpl1_w, cpl2_w]}`. Schema checks transport
  encoding (`0..4095`); kernel application enforces qualified bounds
  (`35..95 W`, `35..115 W`, `CPL2 >= CPL1`), `power_control_qualified=1`, and
  clean `power_dirty=0` state.

Unknown keys, duplicate keys, booleans where integers are required, and
irrelevant mode fields are rejected before any sysfs write.

Example (`/etc/thinkbook-21j8/controller.json`):

```json
{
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
}
```

## CLI (`controller_config.py`)

```sh
python3 tools/controller_config.py validate desired.json
python3 tools/controller_config.py plan desired.json
python3 tools/controller_config.py save desired.json --output /etc/thinkbook-21j8/controller.json
python3 tools/controller_config.py apply /etc/thinkbook-21j8/controller.json --hwmon /sys/class/hwmon/hwmonN
```

- `save` writes via same-directory temp file (`0600`), `fsync`, atomic rename,
  and parent directory `fsync`, refusing symlink destinations.
- `apply` requires root, holds the cooperative lock (`/run/thinkbook-21j8.lock`
  or configured lock), verifies the target is a root-owned sysfs hwmon directory
  under `/sys/devices` with a retained directory descriptor (`O_NOFOLLOW`), and
  executes a **staged sequence** (not cross-subsystem atomic):
  1. Global fan automatic reset (`fan_control=automatic`).
  2. Optional `policy_request`.
  3. Optional `power_request` (runs before manual/curve fan activation so
     `fan_possibly_manual=0`).
  4. Paired `fan_curves` replacement or paired `fan_targets` (+ optional
     `timed N`).
  5. `fan_control=curve` activation.
- On failure, subsequent stages stop immediately. An uncertain fan activation
  issues one explicit automatic reset without masking the original error. Policy
  and power failures never auto-retry, roll back, or implicitly `adopt`.

## Opt-In Boot and Resume Restoration (`controller_restore.py`)

Packaged files:

- `/usr/libexec/thinkbook-21j8/controller_config.py`
- `/usr/libexec/thinkbook-21j8/controller_restore.py`
- `/usr/lib/systemd/system/thinkbook-21j8-restore.service` (installed disabled)
- `/usr/lib/systemd/system-sleep/thinkbook-21j8-sleep`
- Default config path: `/etc/thinkbook-21j8/controller.json` (not created by
  installation; must be root-owned, regular file, not group/world writable, no
  final-component symlink).

Behavior:

- Waits up to `--wait-seconds 15` (bounded `0..60` s) for exactly one
  authenticated `thinkbook_21j8` hwmon device to finish deferred WMI/`ideapad`
  probe and clear lifecycle `-EBUSY` gating, rejecting duplicate controllers
  immediately and never retrying `apply()` once started.
- On post-sleep resume, `thinkbook-21j8-sleep` triggers
  `systemctl start --no-block thinkbook-21j8-restore.service` only if the
  service is explicitly enabled.
- Note on repeated suspends with `"power"`: if `power_owned=1` when the machine
  suspends, kernel invalidation sets `power_dirty=1`. `controller_restore.py`
  deliberately does not invoke `power_reconcile=adopt` automatically; explicit
  reconciliation (or an AC/DC-aware daemon) must adopt before applying another
  power limit.
- Stopping or disabling the service does not reset already active kernel fan or
  power state; write `automatic` to `fan_control` explicitly if desired.
