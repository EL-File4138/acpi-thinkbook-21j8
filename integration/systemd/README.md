# Systemd Restoration Units

Opt-in boot and post-resume restoration units installed by the `thinkbook-21j8`
RPM package:

- `thinkbook-21j8-restore.service` -> `/usr/lib/systemd/system/` (disabled by
  default): runs `/usr/libexec/thinkbook-21j8/controller_restore.py
  --wait-seconds 15` against `/etc/thinkbook-21j8/controller.json` after
  `systemd-udevd.service`, `systemd-modules-load.service`, and
  `local-fs.target`. Intentionally exits after one-shot completion
  (`RemainAfterExit=no`) with no forced `TimeoutStartSec` because killing an
  uncancellable synchronous firmware call does not recover hardware state.
- `thinkbook-21j8-sleep` -> `/usr/lib/systemd/system-sleep/`: on `post` sleep
  completion, checks `systemctl is-enabled thinkbook-21j8-restore.service` and
  schedules `systemctl start --no-block thinkbook-21j8-restore.service`. Never
  vetoes suspend and does not replace kernel pre-suspend fan reset.

See `docs/CONTROLLER_CONFIGURATION.md` for configuration format and operational
semantics.
