# Curated hardware evidence

These traces support the current machine-specific conclusions and are retained
in Git. They are evidence, not executable inputs.

- `auto-reset-0x64-test-20260728-004653.*`: three idempotent MBV global-reset
  trials while automatic control was already active.
- `manual-mbv-fan-test-20260728-013531.*`: bounded 4400 RPM fan1/fan2 identity
  tests and verified MBV global reset.
- `cooldown-performance-full-load-20260727-211425.csv`: controlled automatic
  ramp and cooldown behavior under full CPU load.
- `method4-4400-test-20260727-213334.csv`: unsafe private-setter experiment that
  latched coordinated manual control and required EC backup-power removal.
- `method4-4400-stress-20260727-213334.log`: workload log paired with that test.
- `stage09-development-20260804.csv` and `stage09-development-20260804-results.json`:
  both fixed 3000/4600 RPM orientations, kernel deadline reset timing, and the
  isolated high-only S5 cold-boot recovery observation.

The interrupted cooldown capture and obsolete schema-2 validation run are kept
under `archive/obsolete/` instead.
