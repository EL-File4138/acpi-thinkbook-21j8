# ThinkBook 21J8 Validation Harness — Schema 4

This is the ordered validation plan for BIOS `LRCN52WW`. One explicit
`authorize-full RUN_DIR` command (TTY required, prints exact scope summary, plain
yes/no confirmation) binds the full stages 00–09 to the run UUID, manifest
digest, exact artifact hashes including backend module/source, all 15 exact
capabilities, and exact low-action semantics. After authorization any artifact
or capability change invalidates the run.

`resume RUN_DIR` then executes stages 00–09 sequentially until passed, failed,
or an operator checkpoint. There are no stage-specific phrase gates.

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
| `00-provenance` | Read-only | Exact DMI/BIOS/kernel/profile/policy/module/artifacts/backend capability digest | None |
| `01-baseline` | Read-only | 60s automatic fan/temperature/profile/policy baseline | None |
| `02-standard-profiles` | Supported firmware state | low-power, balanced, performance 15s each, restore performance | Original profile |
| `03-auto-quiet` | Hidden supported DYTC state | balanced -> quiet_enable -> 30s observe -> quiet_disable -> balanced -> performance restore | Disable/reset and original profile |
| `04-sube` | Bounded firmware-memory state | balanced -> sube_disable -> performance require SUBE0/FCMO1 observe -> balanced -> sube_restore -> performance require SUBE1/FCMO0x0b observe | SUBE 1 and original profile |
| `05-max-fans` | High-only manual state | fan1_4600 30s/reset/convergence; fan2; both_12; both_21; repeat both_12 idempotence. auto_reset after each. Derive acceptance band from >=4200 observed | MBV `0x64` |
| `06-interactions` | Manual plus profile/AC transitions | both_4600, profile sequence manual, operator checkpoint ac-disconnect (detect AC 1->0), checkpoint ac-reconnect (detect 0->1), auto_reset, restore performance | MBV `0x64` |
| `07-lease` | Fault injection | lease_expire_test, userspace_exit_test, telemetry_fault_test, driver_remove_test; each awaits auto convergence | Verified MBV `0x64` |
| `08-lifecycle` | Persistent state across power changes | Two repetitions: suspend, reboot, S5. Hibernation is excluded because kernel lockdown prohibits it on this machine. Persist dispatch intent before each. Each transition is preceded by both_4600. Systemd resume service handles reboot/S5; suspend resumes the same process after operator wake input | Verified MBV `0x64` after every transition; transient stopped fans are allowed after resume but both tachometers must restart |
| `09-low-target` | Dangerous — internal kernel deadline | fan1_3000_fan2_4600_3s then fan2_3000_fan1_4600_3s; each internally reset by backend. Validate fan >=2000, companion max, policy stable, reset ack and convergence | In-kernel 2-3s deadline + `0x64` |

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

## Excluded from this production machine

Zero target, invalid or wrapping target values, arbitrary WMI/EC commands,
command `0x46`, the `777...` setters, fan disconnect/stall, hardware
sensor-failure injection, and deliberate overtemperature.

## Backend exclusive ownership

The combined `thinkbook_validation.ko` exclusively owns both WMI GUIDs. It
replaces the read-only `thinkbook_wmi_fan` during validation. The production
module is restored after backend unload. Both are never loaded together.
