# Archive index

The `archive/` tree is intentionally excluded from Git. It preserves raw and
reproducible investigation material without making active source history
hundreds of megabytes larger.

## Investigation inputs

- `archive/investigation/acpi/`: aggregate/extracted ACPI tables, decompiled
  AML, and decoded WM00 MOF.
- `archive/investigation/vendor-packages/`: original Lenovo ITS, Energy
  Management, and LRCN BIOS packages plus static extraction trees.
- `archive/investigation/firmware-analysis/`: generated NDS32 disassembly and
  targeted decompilation exports.
- `archive/investigation/analysis-tools/`: Ghidra project/scripts, UEFIExtract,
  and the one-off curve decoder.
- `archive/investigation/hardware-experiments/`: raw CSV, kernel-log, workload,
  and structured-result outputs from the completed hardware experiments. Their
  durable conclusions and SHA-256 hashes are consolidated in
  `docs/INVESTIGATION.md`.

## Obsolete branches

- `archive/obsolete/prototypes/thinkbook_wmi_diag.c`: superseded one-shot
  read-only diagnostic driver.
- `archive/obsolete/evidence/cooldown-performance-20260727-211207.csv`:
  interrupted cooldown capture superseded by the controlled full-load trace.
- `archive/obsolete/validation-runs/20260728-033700Z-idle-baseline/`: completed
  schema-2 read-only harness run, retained for provenance but incompatible with
  the current schema-4 state machine.

Archived artifacts remain evidence, but they are not authoritative active code
and must not be used as execution inputs without renewed review.
