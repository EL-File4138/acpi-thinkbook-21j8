# ThinkBook 21J8 production thermal driver plan

## Goal

Develop a production Linux thermal-control stack for Lenovo product `21J8`,
board `LNVNB161216`, BIOS `LRCN52WW` that matches the coherent policy control of
Lenovo ITS/Energy Management and improves it with standard Linux interfaces,
auditable state, deterministic recovery, and explicit capability reporting.

The production design is not the temporary `thinkbook_validation.ko` protocol.
Raw fixed actions, JSON sysfs, DSDT hashes, physical-address writes, module
switching, and the validation state machine remain test infrastructure only.

## Evidence vocabulary

- **Validated**: observed on the subject hardware with restoration evidence.
- **Statically mapped**: established from AML, MOF, Windows binaries, or EC
  firmware, but not yet accepted as a production hardware control.
- **Unknown**: semantics, ownership, or failure behavior still insufficient for
  a stable ABI.

## Known capability matrix

### Validated

- Fan tachometers and seven MBV temperature channels.
- `low-power` -> MMC mode 3 / FCMO 2.
- `quiet` -> VAQM / FCMO 4.
- `balanced` -> DYTC reset / FCMO 0.
- MMC mode 2 with SUBE 0 -> FCMO 1.
- MMC mode 2 with SUBE 1 -> FCMO 0x0b.
- MBV `0x61` and `0x62` independently target fan 1 and fan 2.
- MBV `0x64` globally restores both fans to automatic control.
- Independent/combined 4400 and 4600 RPM operation.
- Fixed, kernel-bounded 3000/4600 transactions in both orientations.
- High-only behavior across profile, AC, suspend, reboot, and orderly S5 paths.

### Statically mapped

- Gaming mode: DYTC gaming state / VGKM / FCMO 8.
- iEPM: DYTC function 7 / VIEP / FCMO 6.
- Benchmark: DYTC function 8 / VIBS / FCMO 7.
- Other intelligent modes: DYTC function 0x0d / FCMO 9 and 10.
- WMI power-limit methods 7-10 and AML scaling.
- FCMO-dependent CPU/GPU policy in the platform power AML.
- MBV reset handler stability across LRCN45WW, LRCN51WW, and LRCN52WW.

### Unknown or blocked

- A firmware-supported, upstream-acceptable writable SUBE interface.
- Persistent safe targets below maximum cooling.
- Complete overlay composition, precedence, rollback, and AC/DC behavior.
- Power-limit units, bounds, and ownership relative to RAPL and the GPU driver.
- Recovery from panic, hard lockup, failed boot, abrupt power loss, or a blocked
  ACPICA/WMI call.
- Compatibility beyond the exact tested model and BIOS.

## Target architecture

### 1. Lenovo thermal coordination core

Introduce one per-machine coordinator owned by the `ideapad_laptop` VPC device
and shared with the WMI hwmon/manual-control driver.

Responsibilities:

- one operation mutex across profile, overlay, fan-target, and recovery changes;
- capability and firmware-state cache;
- desired canonical profile plus desired overlay state;
- deterministic reset and replay when a firmware operation clears other modes;
- manual fan ownership, lease, recovery, and fault state;
- lifecycle notifications and observability counters.

The coordinator must be per-device, not a global singleton. No lock may be held
across callbacks that synchronously re-enter the coordinator.

Concrete lifetime and attachment contract:

- `ideapad_laptop` creates the coordinator after the VPC/DYTC device is ready,
  registers the initial platform-profile handler, and owns final destruction;
- the coordinator is registered in an internal Lenovo thermal registry keyed by
  the audited VPC ACPI handle;
- the WMI driver resolves that VPC handle, obtains a reference-counted
  coordinator, and adds a device link so the VPC supplier outlives the WMI
  consumer;
- WMI probe returns `-EPROBE_DEFER` while the coordinator is unavailable;
- read-only profile operation remains available before the WMI consumer binds,
  while fan/manual capabilities appear only after both WMI GUIDs attach;
- coordinator shutdown gates new operations, detaches consumers, unregisters
  the profile handler, and releases the final reference in that order.

Introduce this core in the first refactoring phase, before profile decoding or
manual control depends on it.

### 2. Canonical platform profiles

`ideapad_laptop` remains the sole `platform_profile` provider. Extend it, or
connect it to the shared coordinator, rather than registering a competing WMI
profile provider.

| Linux profile | Firmware transaction | Status |
|---|---|---|
| `low-power` | MMC mode 3 | Validated |
| `quiet` | DYTC reset/balanced, then VAQM enable | Validated |
| `balanced` | DYTC policy reset | Validated |
| `balanced-performance` | SUBE 0, then MMC mode 2 | Behavior validated; production setter blocked |
| `performance` | SUBE 1, then MMC mode 2 | Behavior validated; production setter blocked |

The initial release must preserve today's validated `performance` operation:
MMC mode 2 remains writable and the resulting effective state reflects the BIOS
SUBE setting. Only the guaranteed writable distinction between
`balanced-performance` and enhanced `performance` is withheld until a supported
SUBE setter exists.

Profile sets must be transactional:

1. snapshot effective profile and overlays;
2. apply the minimum firmware transaction;
3. read and verify FCMO, SUBE, CICF, CICM, VMMC, and SMMC;
4. replay only overlays whose composition and rollback are hardware-validated;
5. rollback or report a persistent fault if verification fails.

Until a supported SUBE setter is found, keep the existing writable MMC-mode-2
`performance` selection and report its effective FCMO/SUBE state. Do not claim
that userspace can select both performance variants independently. Never use
the validation backend's physical SystemMemory write in a production driver.

Initial ABI compatibility rule:

- the choices mask continues to advertise `performance`, not
  `balanced-performance`;
- setting `performance` selects MMC mode 2 without changing the BIOS-owned SUBE
  value;
- getting the profile returns `performance` for either FCMO 1 or FCMO 0x0b;
- read-only diagnostics report the effective FCMO/SUBE distinction;
- only after a supported SUBE setter exists may the choices mask add
  `balanced-performance`, with the getter distinguishing the two states.

### 3. Independent policy overlays

Keep overlays separate from the canonical profile because they are additional
policy dimensions, not profile synonyms.

- **Gaming**: read-only capability/state until fixed enable/disable validation
  across every canonical profile and AC/DC state.
- **Benchmark**: read-only until validation establishes intended duration,
  power impact, and rollback.
- **iEPM/intelligent modes**: read-only until mode values, precedence, and
  interaction with Auto Quiet are validated.
- **Enhanced performance/SUBE**: internally owned by canonical profile
  composition; avoid a second writable control that can contradict the profile.
- **GPU/power controls**: diagnostics only until units, bounds, persistence, and
  ownership relative to RAPL/NVIDIA are established.

No raw DYTC function, WMI method, EC register, or arbitrary payload becomes a
userspace ABI.

Before Phase 4, if firmware reports an active unvalidated overlay and the
requested canonical transaction could disturb it, the profile change must fail
with `-EBUSY` before mutation. The driver must not snapshot, clear, or replay an
overlay whose setter and precedence have not been validated. A transaction may
proceed only after specific evidence proves that it leaves that overlay
unchanged.

### 4. WMI hwmon and direct fan control

The WMI driver owns both audited WMI GUIDs and exposes standard telemetry:

- `fan1_input`, `fan2_input` in RPM;
- `temp1_input` through `temp7_input` in millidegrees Celsius;
- stable temperature labels;
- zero firmware temperature values as `-ENODATA`;
- transport errors, status values `1`/`0xfa`, and oversized results as `-EIO`.

Target control uses native RPM semantics:

- `fan1_target`, `fan2_target` in the final direct-control scope, after
  independent persistent target semantics are qualified;
- driver-tracked manual ownership after `0x61`/`0x62`;
- one global return-to-automatic operation using `0x64`;
- no fake PWM duty mapping;
- no independent per-fan automatic switch, because `0x64` resets both fans.

The exact global mode ABI requires upstream discussion. It should be a stable,
one-value-per-file platform ABI rather than validation JSON. Candidate state is
`automatic`, `manual`, `recovering`, or `fault`; only return to `automatic` is
unconditionally writable.

The initial writable release exposes a global maximum-cooling control, not
independent writable `fanN_target`. Silently pairing both fans in response to a
single `fanN_target` write would violate normal hwmon expectations. Independent
writable RPM targets are deferred to the later expanded-fan-policy phase.

Proposed initial platform ABI, subject to maintainer review:

- `manual_fan_boost` (root-writable boolean): `1` starts the paired 4600 RPM
  session; `0` issues global `0x64` return-to-automatic;
- `manual_fan_state` (read-only): `automatic`, `manual`, `recovering`, or
  `fault`;
- `manual_fan_lease_remaining_ms` (read-only);
- `last_fan_recovery_reason` and `fan_reset_failures` (read-only diagnostics).

Initial fixed safety constants use the hardware-tested backend policy:

- non-renewable absolute session limit: 60 seconds;
- manual monitor interval: 100 ms;
- entry gate: both fans 2000-3900 RPM for five consecutive samples, CPU DTS at
  most 85 C, GPU DTS at most 75 C, exact enhanced-performance policy;
- convergence: both commanded maximum channels reach at least 4200 RPM within
  10 seconds;
- immediate recovery: tachometer below 2000 RPM, GPU DTS at least 85 C, loss of
  CPU/GPU safety telemetry, WMI error, policy mismatch, or unexpected ACK;
- sustained recovery: CPU DTS above 95 C for 10 continuous seconds;
- reset retry schedule: five immediate attempts separated by 200 ms, then a
  latched fault with slower background retries.

Failure of a noncritical auxiliary temperature channel increments diagnostics
but does not alone terminate a paired-maximum session. CPU DTS, GPU DTS, and
both tachometers are mandatory safety telemetry.

Phase 3 state-transition contract:

- profile and overlay writes return `-EBUSY` unless fan state is `automatic`;
- writing `manual_fan_boost=1` in `automatic` starts one 60-second session;
- writing `1` while already `manual` is idempotent and does not renew or extend
  the absolute session limit;
- writing `1` while `recovering` returns `-EBUSY`; writing it while `fault`
  returns `-EIO`;
- writing `manual_fan_boost=0` in any state synchronously invokes the global
  reset path; reset failure is returned to the writer and leaves state `fault`;
- reading `manual_fan_boost` returns `0` only after an acknowledged automatic
  reset, and returns `1` while manual state may still be active, including
  `manual`, `recovering`, and `fault`;
- lease expiry changes the reported control value to `0` only after the reset
  returns `0xAC`; otherwise it remains possibly active in `fault`.

## Manual-control safety policy

The first production writable capability is maximum cooling, not arbitrary fan
curves.

Initial policy:

- exact DMI/BIOS allowlist;
- no writes during probe;
- manual control disabled by default and root-only;
- reviewed 4600 RPM paired maximum target only;
- global `0x64` before entering manual mode and on every exit/error;
- a non-renewable absolute session limit for the initial maximum-cooling
  action;
- mark `possibly_manual` and pin the module before the first setter;
- treat a failed or ambiguous setter as possibly applied;
- reject zero, command `0x46`, private `777...` setters, raw payloads, and
  unreviewed targets.

The two 3000/4600 composites remain private bounded validation operations. They
must not become persistent `fanN_target` values until a separate safety program
defines acceptable duration, workload, and recovery requirements.

If later userspace curves are qualified, add a separate renewable inactivity
lease refreshed by a heartbeat or accepted target update, while retaining a
non-renewable absolute session limit. The two timers must have independent
state and expiry reasons.

## Recovery and lifecycle

Use one centralized, idempotent recovery routine:

1. stop new policy and target actions;
2. issue global MBV `0x64` without requiring preliminary telemetry;
3. require acknowledgement `0xAC`, which proves execution of the statically
   mapped clear routine but is not direct readback of the hidden manual bits;
4. read telemetry and effective policy for health and convergence observation;
5. clear driver-tracked manual ownership after the acknowledged reset;
6. retain a latched fault and retry path if reset fails.

Trigger recovery on:

- lease expiry;
- WMI/ACPI error or unexpected acknowledgement;
- invalid telemetry or tachometer failure;
- manual-mode thermal limit;
- suspend/hibernate prepare;
- reboot, shutdown, remove, or unbind;
- userspace disable and explicit return-to-automatic.

Timer callbacks only queue high-priority, reclaim-safe process-context work.
Generation tokens prevent stale monitor or recovery work from modifying a newer
action. A blocked WMI call remains fundamentally uncancellable; documentation
must not claim a hard reset-completion deadline.

## Concurrency and ownership rules

- One operation mutex serializes DYTC, overlay, MBV target, and reset actions.
- A spinlock protects timer-visible state only.
- Never hold state locks across WMI/ACPI calls.
- Profile and overlay changes during manual, recovering, or fault state are
  rejected with `-EBUSY`; no uncoordinated second owner may change firmware
  policy beneath the manual-mode safety monitor.
- Removal order: gate new actions, cancel timer, drain monitor/recovery, reset,
  unregister hwmon, release WMI devices.
- Module unload remains blocked while any firmware state may be dirty.

## Capability detection and compatibility

Initial writable support is restricted to product 21J8, board LNVNB161216,
BIOS LRCN52WW. The capability record includes:

- expected WMI GUID instances and method availability;
- DYTC capability/revision data;
- temperature-channel mask;
- canonical-profile and overlay masks;
- manual maximum target and global-reset support;
- firmware-specific quirks.

Read-only telemetry may later use capability detection on additional systems.
Writable expansion requires per-BIOS evidence; byte-identical reset code alone
does not prove full compatibility.

Production must not depend on a DSDT hash or hard-coded physical address. Such
checks are validation provenance, not a driver binding contract.

## Userspace integration

- Desktop power tools continue using standard `platform_profile`; no Lenovo-only
  profile daemon is required.
- A fan-control application should gain native `fanN_target` support and lease
  refresh instead of receiving a fabricated PWM range.
- Overlays use documented, typed controls only after their ABI stabilizes.
- Policy and fan diagnostics are readable without enabling manual control.
- Conflicting profile daemons must not race the driver; the kernel coordinator
  remains authoritative for firmware state composition.

## Observability

Provide stable one-value-per-file diagnostics and tracepoints for:

- requested and effective canonical profile;
- active overlays and FCMO/SUBE state;
- manual ownership, targets, lease remaining, and recovery state;
- WMI error, reset attempt, reset failure, thermal recovery, lifecycle recovery,
  and tachometer-fault counters;
- last recovery reason and last firmware acknowledgement.

Use ratelimited errors and dynamic debug. Do not ship the validation backend's
JSON sysfs or fixed-action control node.

## Delivery phases

### Phase 0: shared coordination foundation

- Add the per-VPC coordinator, registry, reference lifetime, device link, and
  operation mutex without changing userspace behavior.

### Phase 1: production read-only telemetry

- Refactor `thinkbook_wmi_fan.c` to per-device state and modern multi-instance
  WMI ownership.
- Add kernel documentation, DMI capability table, hwmon tests, and upstream
  review.

### Phase 2: canonical profile completion

- Add validated Quiet support through `ideapad_laptop`.
- Implement effective-profile decoding from policy fields.
- Find and validate a supported SUBE setter before exposing the two performance
  profiles separately.

### Phase 3: safe maximum-cooling control

- Add a disabled-by-default global paired-4600 control, global reset, lease,
  telemetry monitor, lifecycle recovery, and fault state.
- Do not expose writable `fanN_target` in this phase.

### Phase 4: policy overlays

- Validate gaming, benchmark, iEPM/intelligent, and their composition matrix.
- Expose only controls with deterministic verification and rollback.

### Phase 5: power/GPU integration

- Resolve power-limit units and ownership.
- Coordinate with RAPL and the GPU driver instead of duplicating controls.

### Phase 6: expanded fan policy

- Define and validate any persistent sub-maximum target envelope.
- Add independent native RPM targets and userspace curves only after that
  envelope and failure behavior are proven. Arbitrary raw targets remain
  permanently excluded.

## Test strategy

### Unit and emulated tests

- KUnit for profile decoding, overlay composition, state transitions, lease
  expiry, stale epochs, partial setters, reset retries, and rollback.
- Mock WMI/ACPI transports for timeout, error, unexpected ACK, and endpoint
  removal behavior.
- Static/emulated EC value-domain analysis instead of hardware fuzzing.

### Kernel integration tests

- hwmon visibility, units, invalid values, and concurrent reads/unload;
- exact profile transitions and effective-state verification;
- action serialization and profile/manual precedence;
- PM, reboot, shutdown, unbind, and module-removal ordering;
- ABI permissions and rejection of every excluded input.

### Hardware qualification

- automatic load/cooldown in every canonical profile and AC/DC state;
- high-only manual targets in both orders with repeated reset/convergence;
- lease, telemetry-fault, lifecycle, and endpoint-recovery tests;
- fixed overlay actions across the canonical profile matrix;
- long-duration thermal and power measurements before any persistent low target;
- per-BIOS evidence manifest and regression comparison.

Never qualify zero targets, command `0x46`, deliberate overheating, fan
disconnection, malformed WMI buffers, or raw EC writes on the production unit.

## Windows parity and Linux advantages

Observed Lenovo Windows behavior to match includes the three MMC policies,
Auto Quiet, iEPM-related DYTC control, thermal telemetry, and coherent
CPU/GPU-policy integration through the Lenovo ACPI bridge. The inspected
Windows package did not prove use of the private MBV fan targets, and benchmark
or gaming composition remains statically mapped rather than live-observed.

Linux capabilities intended to surpass that observed stack include the full
five-profile mapping once SUBE has a supported setter, independently validated
gaming/benchmark/iEPM overlays, native fan RPM control, and auditable recovery.

The Linux implementation should exceed the vendor stack through:

- standard `platform_profile` and hwmon interfaces;
- explicit capability discovery instead of silent generic code paths;
- transactional verification and rollback;
- deterministic lease and lifecycle recovery;
- auditable state, tracepoints, and error counters;
- clear separation between canonical profiles, overlays, and direct hardware
  targets;
- no proprietary background service required for baseline profile operation.

## Remaining evidence gates

1. Identify a firmware-supported SUBE setter suitable for upstream use.
2. Validate gaming enable/disable and its profile/AC composition.
3. Validate benchmark mode duration, intended use, and rollback.
4. Validate iEPM/intelligent mode values and precedence with Quiet/Gaming.
5. Resolve GPU and CPU power-limit units, bounds, and ownership.
6. Measure safe persistent sub-maximum targets only if custom curves remain a
   product goal.
7. Test additional BIOS versions and SKUs before widening writable support.
8. Define the stable global manual/automatic ABI with hwmon/platform maintainers.
9. Publish the raw hardware evidence as immutable upstream-review artifacts;
   the local ignored archive is not available from a fresh Git checkout.
