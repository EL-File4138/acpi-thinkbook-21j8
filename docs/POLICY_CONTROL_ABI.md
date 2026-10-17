# Policy Control ABI

Interface specification for delegated five-choice `platform_profile` control,
DYTC overlays, exact-firmware `SUBE` updates, and policy reconciliation.
Firmware details live in `docs/HARDWARE_FACTS.md`; bridge locking lives in
`integration/ideapad/README.md`.

## Delegated `/sys/firmware/acpi/platform_profile`

On the exact supported `21J8 / LNVNB161216 / LRCN52WW / EC 1.46` platform, the
bridged `ideapad-laptop` driver advertises five choices:

```text
low-power quiet balanced balanced-performance performance
```

- Reads and firmware-event refreshes query fresh complete `RegionField` state
  through `thinkbook_21j8` (never DYTC status selectors).
- Writes execute through the same composed executor as `policy_request` instead
  of the legacy DYTC global reset (`0x1ff`), preserving unrelated overlays.
  Active overlays can leave effective readback as `custom` even after a base
  request succeeds.
- Missing delegation returns `-ENODEV` (no fallback to the reset setter);
  `enable_control=0` returns `-EPERM`; temporary attach/suspend blocking returns
  `-EBUSY` without clobbering the cached profile to `custom`.
- Other machines retain stock `ideapad-laptop` behavior unchanged.

## Composed Requests (`policy_request`)

Write whitespace-separated `key=value` pairs to
`/sys/class/hwmon/hwmonN/policy_request` (root-only, requires
`enable_control=1`). Omitted keys mean KEEP; duplicate keys, unknown keys,
out-of-range values, and ownership contradictions are rejected before any write.

| Key | Allowed values | Notes |
| --- | --- | --- |
| `base` | `low-power`, `quiet`, `balanced`, `balanced-performance`, `performance` | Owns quiet and MMC fields; cannot be combined with explicit `vaqm`. |
| `vstp`, `vapm`, `vaqm`, `viep`, `vibs`, `gaming` | `0` or `1` | Overlay enable/disable flags. |
| `intelligent` | `0`, `1`, `2` | `0` clears `VAIM`/`SAIM`; `1` or `2` enables that mode (conflicting `vaqm`/`vapm` must be disabled in the same request when active). |
| `sube` | `0` or `1` | Exact-firmware NVS update at `0x4190D2A7` plus MMC recomputation. |
| `recover` | `1` alone | Must be the only key; settles recognized interrupted `SUBE` or `gaming` transitions after `adopt`. |

Execution runs synchronously under `ideapad` shared/DYTC locking, then
`io_lock`, then `policy_control.lock`. Every DYTC command requires return status
`1` followed by bounded double-sampled RegionField verification. No global reset
or blind rollback is performed: any ambiguous command or verification mismatch
marks `policy_dirty=1` and blocks subsequent writes.

## Observation and Diagnostics

Read-only fresh RegionField attributes under `/sys/class/hwmon/hwmonN/` (return
`-EBUSY` while attaching/detaching/suspended):

- `policy_fcmo`, `policy_sube`, `policy_function`, `policy_mode`,
  `policy_flags`, `policy_gaming`, `policy_smyh`, `policy_smmc`, `policy_saim`

Executor state attributes (read-only):

- `policy_dirty`: `1` when an uncertain or incomplete transition blocks new
  mutations.
- `policy_operation_error`, `policy_recovery_error`: most recent executor error
  codes. Pre-executor rejections (bridge absent, lifecycle blocked, invalid
  syntax, `SUBE` provenance failure) return directly from `write()` without
  overwriting prior executor history.

## Reconciliation and Narrow Recovery

- Writing `adopt` to `policy_reconcile` (available even when `enable_control=0`)
  clears failed-request ownership by adopting a stable RegionField observation
  without writing firmware.
- If `adopt` observes one of two recognized interrupted states—`SUBE` changed
  with stale MMC resolution, or `gaming` disabled with stale effective
  resolution—ordinary requests still reject the state (`-EUCLEAN`). Writing
  `recover=1` alone to `policy_request` (with `enable_control=1`) runs the
  audited shared-tail recompute while retaining `SUBE`, `gaming`, hidden modes,
  and all latent overlays, rejecting any state whose tail would clear an
  overlay.

## `SUBE` Backend Guardrails

`SUBE` writes require:

1. Exact DMI/BIOS/EC identity (`21J8 / LNVNB161216 / LRCN52WW / EC 1.46`).
2. Exact 638,783-byte DSDT SHA-256 verification before and inside the write.
3. Matching AML `\SUBE` and raw SystemMemory byte at `0x4190D2A7` under the
   ACPI global lock, writing only `0` or `1`, followed by raw readback before
   releasing the global lock and AML readback afterward.

No raw memory or arbitrary ACPI write interface is exposed.
