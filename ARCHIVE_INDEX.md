# Archive Index

The `archive/` tree is excluded from Git. It retains primary firmware dumps,
vendor packages, disassembly exports, analysis tools, and raw hardware
experiment outputs under `archive/investigation/`:

- `archive/investigation/acpi/`: Aggregate `acpi.dat`, extracted binary
  DSDT/SSDT tables, decompiled `.dsl` files, and decoded `wm00.mof`.
- `archive/investigation/vendor-packages/`: Original Lenovo Intelligent Thermal
  Solution, Energy Management, and LRCN BIOS packages with static extractions.
- `archive/investigation/firmware-analysis/`: Extracted ITE IT8380 EC firmware
  (`ITE8380-ECROM-LRCN52WW.bin`), NDS32 disassembly, and targeted Ghidra
  decompilation exports.
- `archive/investigation/analysis-tools/`: Ghidra project/scripts, UEFIExtract,
  and the EC fan-curve table decoder (`decode_fan_curves.py`).
- `archive/investigation/hardware-experiments/`: Raw CSV, JSON, kernel logs, and
  `SHA256SUMS` manifests from the completed hardware experiments summarized in
  `docs/INVESTIGATION.md`.

Archived files serve as provenance and reference evidence rather than active
build inputs.
