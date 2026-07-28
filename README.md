# ThinkBook 16p Gen 4 thermal validation

Machine-specific Linux reverse engineering and validation for Lenovo product
`21J8`, board `LNVNB161216`, BIOS `LRCN52WW`.

## Active workspace

- `thinkbook_wmi_fan.c`: maintained read-only hwmon prototype.
- `thinkbook_validation.c`: temporary fixed-action validation backend. Do not
  load it until the current safety review is complete.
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

Full hardware execution is disabled while backend and harness review remains
open. WMI/ACPICA calls are not cancellable, so a kernel timer can schedule a
reset attempt by a deadline but cannot guarantee reset completion by it.

Never use the private `777...` setters or EC command `0x46`. They caused a
latched coordinated fan state that survived S5. The constrained backend uses
only fixed reviewed actions and the MBV global automatic reset command.
