# ThinkBook 16p Gen 4 thermal validation

Machine-specific Linux reverse engineering and validation for Lenovo product
`21J8`, board `LNVNB161216`, BIOS `LRCN52WW`.

## Active workspace

- `thinkbook_wmi_fan.c`: maintained read-only hwmon prototype.
- `thinkbook_validation.c`: temporary fixed-action validation backend, used only
  through the provenance-bound validation harness.
- `tools/validation_core.py`: durable stages 00-09 state machine.
- `tools/validation_harness.py`: command-line entry point.
- `tools/capture_auto_reset.py`: telemetry collector.
- `tools/test_validation_harness.py`: testbench tests.
- `VALIDATION_PLAN.md`: authorized workflow and safety contract.
- `DRIVER_PLAN.md`: production driver architecture, delivery phases, and
  remaining evidence gates.
- `docs/INVESTIGATION.md`: detailed historical investigation narrative.
- `evidence/README.md`: pointer to archived raw experiments and distilled facts.
- `ARCHIVE_INDEX.md`: location and status of archived raw investigation data.

## Driver scope conclusion

The completed investigation supports a three-layer platform driver. The
maximum-cooling control is the safest first writable fan milestone, not the
complete driver scope.

### 1. Canonical platform profiles

The driver should expose one coherent `platform_profile` owner with this map:

| Linux-facing profile | Firmware state |
|---|---|
| `low-power` | MMC mode 3 / FCMO 2 |
| `quiet` | VAQM / FCMO 4 |
| `balanced` | DYTC default / FCMO 0 |
| `balanced-performance` | MMC mode 2, SUBE 0 / FCMO 1 |
| `performance` | MMC mode 2, SUBE 1 / FCMO 0x0b |

All five mappings are supported by the kernel profile enum and have direct
hardware evidence: the three standard modes, Auto Quiet, and the SUBE
round-trip were exercised. This should extend or coordinate with
`ideapad_laptop`, not register a second competing profile owner.

### 2. Independent policy overlays

The platform also contains orthogonal policy controls:

- gaming mode;
- benchmark mode;
- iEPM and other intelligent modes;
- BIOS enhanced-performance state;
- GPU and power-related controls and diagnostics.

These belong outside the canonical profile selector because they represent
additional policy dimensions. The SUBE enhancement is hardware-validated and
is used internally to distinguish `balanced-performance` from `performance`.
Gaming, benchmark, iEPM, and several GPU/power controls are statically mapped
but still require fixed-action hardware validation before becoming writable.
Until then they should be read-only diagnostics or omitted.

### 3. Direct hardware controls

The hwmon-facing layer should provide:

- fan RPM targets through MBV `0x61` and `0x62`;
- driver-tracked manual ownership after `0x61`/`0x62`, with global
  return-to-automatic through MBV `0x64`;
- fan tachometers and seven temperature channels;
- firmware policy and recovery diagnostics.

The hardware proves independent fan targeting, combined targeting, 4400/4600
RPM operation, global automatic restoration, and the two bounded 3000/4600 RPM
transactions. The native control unit is RPM, not PWM duty. Because `0x64`
restores both channels, independent per-fan automatic-mode switches would be
misleading.

The default production policy must still be conservative: exact DMI/BIOS
gating, one serialized owner, no writes on probe, a kernel recovery lease,
global reset on errors and lifecycle transitions, and rejection of zero, raw
payloads, command `0x46`, private `777...` setters, and unreviewed targets.
Persistent low targets and arbitrary userspace curves remain opt-in
experimental behavior until their safety policy is explicitly defined.

Manual mode bypasses the identified EC automatic overtemperature and
sensor-failure fan escalation. WMI/ACPICA calls are also uncancellable, so no
software lease can guarantee recovery from a kernel hang or blocked firmware
call. These limitations constrain the direct-control policy; they do not reduce
the platform driver to a single maximum-cooling button.

## Build

The build modes are mutually exclusive:

```bash
make clean && make                 # read-only hwmon module
make clean && make VALIDATION=1    # validation backend only
```

Kernel modules are generated artifacts and are not committed. Both exact,
signed modules must exist before creating a full-run authorization record.

## Testbench checks

```bash
uvx ruff check tools/validation_core.py tools/validation_harness.py \
  tools/capture_auto_reset.py tools/test_validation_harness.py
uvx ruff format --check tools/validation_core.py tools/validation_harness.py \
  tools/capture_auto_reset.py tools/test_validation_harness.py
uv run -m unittest tools.test_validation_harness
```

## Execution status

The backend and harness readiness blockers are closed for a fresh schema-4 run:

- both exact modules are signed by the enrolled akmods MOK for kernel
  `7.1.5-200.fc44.x86_64`;
- the validation backend passed inert hwmon/status/load/unload testing without
  writing its `action` node;
- the testbench passes 108 tests and the installed resume package runs under
  isolated Python;
- stages 00-07 have passed in a continuous run; separate lifecycle testing
  confirms suspend/reboot recovery and high-only S5 shutdown recovery;
- both fixed Stage 09 3000/4600 RPM orientations completed with `0xAC` reset
  acknowledgements and bounded reset-attempt scheduling;
- the read-only module is restored and remains the normal loaded driver.

No state-changing stage starts without a fresh manifest-bound
`authorize-full` confirmation. A normal full run pauses for AC disconnect,
AC reconnect, and S5 power-on checkpoints. A Stage 08-waived run has only the
two AC checkpoints.

Use `init-stage08-waived` instead of `init` only when the operator deliberately
accepts the separately recorded lifecycle evidence and wants a later run to
execute stages 00-07 and 09 without repeating Stage 08. The waiver is explicit
in both the manifest and authorization summary.

WMI/ACPICA calls are not cancellable, so a kernel timer can schedule a reset
attempt by a deadline but cannot guarantee reset completion by it. This is a
fundamental residual risk, especially for the optional low-target stage.

Never use the private `777...` setters or EC command `0x46`. They caused a
latched coordinated fan state that survived S5. The constrained backend uses
only fixed reviewed actions and the MBV global automatic reset command.
