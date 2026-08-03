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
- `docs/INVESTIGATION.md`: detailed historical investigation narrative.
- `evidence/`: curated hardware traces and completed read-only runs.
- `ARCHIVE_INDEX.md`: location and status of archived raw investigation data.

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
`authorize-full` confirmation. The run still pauses for AC disconnect,
AC reconnect, and S5 power-on checkpoints.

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
