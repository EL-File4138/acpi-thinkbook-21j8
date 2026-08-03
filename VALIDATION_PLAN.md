# ThinkBook 21J8 Validation Harness — Schema 4

This is the ordered validation plan for BIOS `LRCN52WW`. One explicit
`authorize-full RUN_DIR` command (TTY required, prints exact scope summary, plain
yes/no confirmation) binds the full stages 00–09 to the run UUID, manifest
digest, exact artifact hashes including backend module/source, all 15 exact
capabilities, and exact low-action semantics. After authorization any artifact
or capability change invalidates the run.

`resume RUN_DIR` then executes stages 00–09 sequentially until passed, failed,
or an operator checkpoint. There are no stage-specific phrase gates.

This plan supplies evidence for a three-layer platform driver:

1. canonical platform profiles;
2. independent Lenovo policy overlays;
3. direct hwmon fan targets, driver-tracked manual ownership, global
   return-to-automatic, telemetry, and diagnostics.

The plan does not collapse those layers into one fan-control switch. Stages
02-04 validate profile and policy composition; stages 05-09 validate direct fan
control and recovery. The two Stage 09 3000/4600 actions remain fixed, short
validation transactions rather than proof that arbitrary persistent curves are
safe.

The canonical profile target is:

| Linux-facing profile | Firmware state |
|---|---|
| `low-power` | MMC mode 3 / FCMO 2 |
| `quiet` | VAQM / FCMO 4 |
| `balanced` | DYTC default / FCMO 0 |
| `balanced-performance` | MMC mode 2, SUBE 0 / FCMO 1 |
| `performance` | MMC mode 2, SUBE 1 / FCMO 0x0b |

Gaming, benchmark, iEPM/intelligent modes, enhanced-performance state, and
GPU/power controls are separate overlays. SUBE is validated as part of the
canonical profile mapping. The other overlays require their own fixed-action
validation before writable exposure.

The state machine is `tools/validation_harness.py`. It creates one owner-only
run directory with `manifest.json`, `state.json`, telemetry, evidence, and
hashes. Every state-changing intent is persisted before dispatch.

## Architecture

**Overall run states:** `awaiting_authorization`, `running`, `waiting_operator`,
`recovering`, `failed`, `unsafe`, `passed`.

**Cursor:** `stage`/`step`/`repetition` drives sequential execution. **Inflight**
carries `operation_id`, `phase` (prepared/dispatch_intent/accepted/observing/
restore_intent/restored), `boot_id`, and backend `generation`/`sequence`.

**Durable-file principles:** atomic rename + fsync directory, owner-only 0700
run directory, `fcntl` exclusive lock, persistent-first stale reconciliation.
Evidence files are fsync'd and hashed before referenced in state.

## Backend contract

The full run uses the combined `thinkbook_validation.ko`, not
`thinkbook_wmi_fan`. The harness switches modules safely: loads backend after
unloading read-only; unloads backend with automatic reset then restores
read-only module. Both modules are never loaded simultaneously.

Sysfs root: `/sys/kernel/thinkbook_21j8_validation/`

```text
capabilities   read-only list of 15 exact fixed actions
status         read-only current mode/lease/error/recovery
action         root-write-only fixed action name
result         read-only JSON structured result (version/generation/sequence/
               action/errno/ack/recovery_state/pre/post telemetry)
```

The 15 exact capabilities are:

```text
quiet_enable quiet_disable
sube_disable sube_restore
fan1_4600 fan2_4600 both_4600_12 both_4600_21 auto_reset
lease_expire_test userspace_exit_test telemetry_fault_test driver_remove_test
fan1_3000_fan2_4600_3s fan2_3000_fan1_4600_3s
```

Files must be regular non-symlink sysfs nodes; action write-only; result
versioned JSON with generation/sequence/errno/ack/recovery. Backend must be
idle or auto-safe before proceeding. No numeric method selector, raw payload,
target input, EC register, or arbitrary WMI pass-through is exposed.

## Ordered stages

| Stage | Risk | Purpose | Required restore |
|---|---|---|---|
| `00-provenance` | Read-only | Prevent applying machine-specific methods to a different DMI, BIOS, kernel, module, or capability surface | None |
| `01-baseline` | Read-only | Establish normal automatic RPM/temperature ranges and prove telemetry/profile/policy are stable before mutation | None |
| `02-standard-profiles` | Supported firmware state | Confirm `ideapad_laptop` remains the profile owner and map low-power, balanced, and performance to the expected DYTC policy | Original profile |
| `03-auto-quiet` | Hidden supported DYTC state | Verify the separate Auto Quiet function is callable and reversibly returns through balanced to performance; it is policy evidence, not a proposed fan ABI | Disable quiet and restore original profile |
| `04-sube` | Bounded firmware-memory state | Prove the BIOS enhancement gate coherently selects FCMO1 versus FCMO0x0b through normal profile transitions; direct FCMO writes remain prohibited | SUBE 1 and original profile |
| `05-max-fans` | High-only manual state | Prove `0x61`/`0x62` address independent fans, 4600 RPM is accepted, setter ordering coexists, repeated writes are idempotent, and `0x64` restores automatic control | MBV `0x64` after every case |
| `06-interactions` | Manual plus profile/AC transitions | Determine whether supported profile and AC-power transitions disturb high-only manual state or prevent global reset; physical checkpoints occur while automatic before each bounded AC test | MBV `0x64` and performance restore |
| `07-lease` | Recovery-path injection | Exercise the common kernel recovery path through lease expiry and labeled userspace/telemetry/remove injections. These are recovery-path tests, not proof against a kernel panic or permanently blocked WMI call | Verified MBV `0x64` |
| `08-lifecycle` | Persistent state across power changes | Verify orderly suspend, reboot, and S5 hooks reset high-only manual state before or during transition and that automatic tachometry returns afterward. Hibernation is excluded by lockdown | Verified MBV `0x64`; automatic tachometers restart |
| `09-low-target` | Dangerous — internal kernel deadline | Validate only the two fixed 3000/4600 composites, companion maximum cooling, reset-attempt scheduling near three seconds, `0xAC`, and final idle state. This does not authorize persistent low targets | Kernel deadline plus global `0x64` |

When the operator accepts the separately recorded suspend/reboot and isolated
high-only S5 evidence, initialize the later run with `init-stage08-waived`
instead of `init`. The authorization summary names the waiver. Stage 08 remains
pending until the run reaches it, then the harness records the waiver evidence
before advancing to Stage 09.

Stage `09` uses only the two exact composite actions. No generic lower target
exists. The kernel enforces a short lease that auto-resets; the backend
warms up the companion fan before issuing the lower target.

## Operator checkpoints

Three operator checkpoint commands exist:

```bash
uv run -m tools.validation_harness checkpoint RUN_DIR ac-disconnected
uv run -m tools.validation_harness checkpoint RUN_DIR ac-reconnected
uv run -m tools.validation_harness checkpoint RUN_DIR s5-powered-on
```

The harness pauses with a clear status and exit 0 (no busy loop). The operator
must validate the physical state (AC disconnected/reconnected, new boot ID after
S5) before acknowledging. The harness verifies the expected state change and
does not trust a token alone.

## Systemd resume service

```bash
uv run -m tools.validation_harness install-resume-service RUN_DIR
uv run -m tools.validation_harness remove-resume-service RUN_DIR
```

Generates a per-run root-owned
`/etc/systemd/system/thinkbook-validation-<run-id>.service`. The service invokes
the hash-verified harness copied as a real `tools/` package beneath
`/usr/libexec/thinkbook-validation/<manifest-digest-prefix>/`, using isolated Python
with `resume RUN_DIR --noninteractive`. The unit is enabled across reboot/S5.
It never starts a fresh run and exits if an operator checkpoint is pending. The
unit is removed at terminal completion.

## Usage

```bash
# Create a new run
uv run -m tools.validation_harness init /var/lib/thinkbook-validation/<run-id>

# Inspect
uv run -m tools.validation_harness status /var/lib/thinkbook-validation/<run-id>
uv run -m tools.validation_harness plan
uv run -m tools.validation_harness dry-run /var/lib/thinkbook-validation/<run-id>

# Authorize (TTY required — prints exact scope, asks yes/no)
uv run -m tools.validation_harness authorize-full /var/lib/thinkbook-validation/<run-id>

# Execute — drives stages 00–09 until passed/failed/checkpoint
uv run -m tools.validation_harness resume /var/lib/thinkbook-validation/<run-id>

# From a service or automated context (no TTY prompts)
uv run -m tools.validation_harness resume /var/lib/thinkbook-validation/<run-id> --noninteractive
```

## Fresh run requirements

Schema 4 runs must be fresh. Schema 2/3 state cannot be migrated. The initial
machine must be in enhanced `performance` state (`SUBE=1`, `FCMO=0x0b`). The
harness verifies this at init.

## Common telemetry gates

- Both tachometers >= 2000 RPM before any manual stage.
- CPU DTS/package > 95 C for 10 continuous seconds aborts the stage.
- GPU DTS >= 85 C aborts immediately.
- Profile and policy must match the stage's expected state.
- WMI/ACPI error, acknowledgement mismatch, telemetry loss, or unexplained
  fan decrease aborts and initiates verified reset when manual mode is active.
- Evidence is retained even on failure. A failed stage is never auto-retried.
- On resume after ambiguous in-flight state, issue auto_reset first and fail
  run after recovery if ambiguity is unexpected. Never replay ambiguous action.

## What the stages do not prove

- Stages 05 and 09 do not prove that every RPM between zero and 4600 is safe or
  that a lower target may remain active indefinitely.
- Stage 07 does not provide a hardware watchdog and cannot cover panic, hard
  lockup, sudden power loss, failed boot, or an indefinitely blocked WMI call.
- Stage 08 covers orderly lifecycle callbacks, not every abnormal power-loss
  path. A waiver records acceptance of separately collected lifecycle evidence;
  it is not equivalent to executing Stage 08 inside that run.
- No stage changes the fact that either manual override bypasses the identified
  automatic EC thermal and sensor-failure fan escalation.

## Excluded from this production machine

Zero target, invalid or wrapping target values, arbitrary WMI/EC commands,
command `0x46`, the `777...` setters, fan disconnect/stall, hardware
sensor-failure injection, and deliberate overtemperature.

## Backend exclusive ownership

The combined `thinkbook_validation.ko` exclusively owns both WMI GUIDs. It
replaces the read-only `thinkbook_wmi_fan` during validation. The production
module is restored after backend unload. Both are never loaded together.
