# Systemd Units

Units installed by the `thinkbook-21j8` RPM package:

- `thinkbook-21j8-dbus.service` -> `/usr/lib/systemd/system/`: D-Bus activated
  service for `io.github.el_file4138.ThinkBook21J8` running
  `/usr/libexec/thinkbook-21j8/thinkbook-21j8d` under `ProtectSystem=strict`
  with read-write access scoped to `/sys/devices`, `/run/lock`, and
  `/etc/thinkbook-21j8`.
- `thinkbook-21j8-restore.service` -> `/usr/lib/systemd/system/` (disabled by
  default): runs `/usr/bin/thinkbookctl restore --wait-seconds 15` against
  `/etc/thinkbook-21j8/controller.json` after `systemd-udevd.service` and
  `systemd-modules-load.service`. Intentionally exits after one-shot completion
  with no forced `TimeoutStartSec` because killing an uncancellable synchronous
  firmware call does not recover hardware state.
- `thinkbook-21j8-sleep` -> `/usr/lib/systemd/system-sleep/`: on `post` sleep
  completion, checks `systemctl is-enabled thinkbook-21j8-restore.service` and
  schedules `systemctl start --no-block thinkbook-21j8-restore.service`. Never
  vetoes suspend and does not replace kernel pre-suspend fan reset.

See `docs/DBUS_CONTROL_ABI.md` and `docs/CONTROLLER_CONFIGURATION.md` for
interface and operational semantics.
