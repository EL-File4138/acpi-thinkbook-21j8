# ThinkBook 21J8 Linux Controller

Out-of-tree Linux kernel controller and C userspace D-Bus daemon/CLI for the Lenovo ThinkBook 16p Gen 4 (product `21J8`, board `LNVNB161216`, BIOS `LRCN52WW`, EC `1.46`).

The controller unifies fan telemetry and control, five-choice platform-profile and DYTC/SUBE policy management, and CPU-package power-limit (CPL1/CPL2) control under one serialized kernel driver (`thinkbook_21j8.ko`) paired with a bridged `ideapad-laptop.ko`, exposed to normal desktop users and GUIs through a Polkit-authorized `sd-bus` system daemon (`thinkbook-21j8d`) and `thinkbookctl` CLI.

## Target Platform and Kernel Requirements

- **Hardware**: `LENOVO` / `21J8` / `LNVNB161216` / BIOS `LRCN52WW` / EC `1.46`. Both modules enforce this exact DMI tuple and fail closed (`-ENODEV` or stock distro fallback) on any other machine or firmware release.
- **Kernel**: Stock Linux `7.3.6+` (tested on Fedora 45 `7.3.6-300.fc45.x86_64`). Linux `7.3.6` includes upstream commit `b66621ad2a8fb553c4cb75b9d69fead4f0532933`, which resolves the in-tree `platform_profile` registration/removal locking deadlock; no custom kernel build is needed.

## Repository Layout

- `production/`: `thinkbook_21j8.ko` kernel module sources and host C unit tests (`control`, `transaction`, `supervisor`, `policy`, `profile_transaction`, `power`, `power_transport`).
- `daemon/`: Pure C `libsystemd` (`sd-bus`/`sd-event`/`sd-json`) userspace controller core, `thinkbook-21j8d` D-Bus daemon, `thinkbookctl` CLI/restorer, C unit tests, and private-bus end-to-end test.
- `gui/`: Optional Rust GTK4/libadwaita desktop GUI (`thinkbook-21j8-gui`) consuming the `Controller1` D-Bus interface, with live telemetry plotting, interactive fan curve editor, policy/power controls, and per-user presets (`~/.config/thinkbook-21j8/presets.json`).
- `integration/dbus/`: System D-Bus policy, bus-activation unit, and Polkit action definitions for `io.github.el_file4138.ThinkBook21J8`.
- `integration/ideapad/`: `bridge.patch`, `delegation.patch`, `thinkbook-bridge.h`, and structural tests for the bridged `ideapad-laptop.ko`.
- `integration/systemd/`: `thinkbook-21j8-dbus.service`, opt-in `thinkbook-21j8-restore.service`, and `thinkbook-21j8-sleep` hook.
- `packaging/ideapad-upstream/`: Verbatim upstream `v7.3.6` `ideapad-laptop.{c,h}` sources and pre-7.3.6 compatibility macros.
- `packaging/rpm/`: Release tarball builders and Fedora RPM / `akmod` specs (`thinkbook-21j8`, `thinkbook-21j8-kmod`, `thinkbook-21j8-gui`).
- `tools/`: Build-time kernel-glue and SUBE verification tests.
- `docs/`: Hardware fact basis, investigation timeline, and sysfs/D-Bus/userspace interface specifications.

## Building and Testing

Run all offline kernel-core, C daemon/CLI, D-Bus end-to-end, glue, and structural tests:

```sh
make test
```

Build both kernel modules (`integration/ideapad/ideapad-laptop.ko` and `thinkbook_21j8.ko`) against the running kernel headers, and build the C daemon and CLI (`daemon/thinkbook-21j8d`, `daemon/thinkbookctl`):

```sh
make
make daemon
```

The default kernel build uses `packaging/ideapad-upstream/` and checks its version against `KDIR`. To build against a different kernel source tree, pass `KERNEL_SRC=/path/to/linux-X.Y.Z` (or `ALLOW_SOURCE_MISMATCH=1` when using the bundled `v7.3.6` source on an API-compatible kernel).

Build the optional GTK4/libadwaita GUI (`gui/target/release/thinkbook-21j8-gui`, requires `rust`, `cargo`, `gtk4-devel`, and `libadwaita-devel`) and run its unit tests:

```sh
make gui
make test-gui
```

## Fedora Packaging (`akmod`)

Build the source tarballs and Fedora RPMs with `fedpkg` and `mock`:

```sh
packaging/rpm/build-tarball.sh 0.1.0
(cd packaging/rpm/thinkbook-21j8 && fedpkg --release f45 mockbuild)
(cd packaging/rpm/thinkbook-21j8-kmod && fedpkg --release f45 mockbuild)

# Optional GTK4/libadwaita GUI RPM (vendored crates for offline mockbuild):
packaging/rpm/build-gui-tarball.sh 0.1.0
(cd packaging/rpm/thinkbook-21j8-gui && fedpkg --release f45 mockbuild)
```

Installing `thinkbook-21j8` and `akmod-thinkbook-21j8` installs `/usr/lib/depmod.d/thinkbook-21j8.conf` (`override ideapad-laptop * extra/thinkbook-21j8`), `thinkbook-21j8d`, `thinkbookctl`, D-Bus/Polkit policies, builds and MOK-signs both modules via `akmods`, and keeps `thinkbook-21j8-restore.service` disabled by default. Installing `thinkbook-21j8-gui` adds the optional desktop launcher and `thinkbook-21j8-gui` binary without adding GUI dependencies to the headless `thinkbook-21j8` package.

## Runtime Activation

`thinkbook_21j8.ko` loads read-only by default (`enable_control=0`). To allow writable fan, policy, and power controls across boots, add:

```text
# /etc/modprobe.d/thinkbook-21j8.conf
options thinkbook_21j8 enable_control=1
```

Once installed, unprivileged desktop users and GUIs can query and control the driver via `thinkbookctl` or D-Bus (`io.github.el_file4138.ThinkBook21J8`), authorized through Polkit. Optional boot and post-resume restoration requires an explicit root-owned configuration at `/etc/thinkbook-21j8/controller.json` and enabling `thinkbook-21j8-restore.service`.

## Documentation

### Fact Basis and Provenance

- `docs/HARDWARE_FACTS.md`: Firmware interfaces, register/WMI mappings, EC safety behavior, and hardware bounds used by the implementation.
- `docs/INVESTIGATION.md`: Chronological record of firmware analysis and live hardware experiments with archived evidence hashes.
- `ARCHIVE_INDEX.md`: Layout of the local gitignored `archive/investigation/` raw evidence tree.

### Interfaces

- `docs/DBUS_CONTROL_ABI.md`: System D-Bus `Controller1` interface, Polkit actions, and `thinkbookctl` CLI.
- `docs/FAN_CONTROL_ABI.md`: `thinkbook_21j8` hwmon telemetry, manual/timed/curve fan control, and supervision contract.
- `docs/POLICY_CONTROL_ABI.md`: Delegated 5-choice `platform_profile`, `policy_request` overlays, SUBE backend, and reconciliation.
- `docs/POWER_CONTROL_ABI.md`: Qualified CPL1/CPL2 power-limit observation, `power_request`, ownership, and reconciliation.
- `docs/CONTROLLER_CONFIGURATION.md`: JSON desired-state schema, staged application, and systemd restoration integration.
- `integration/ideapad/README.md`: Internal kernel bridge locking and delegation contract between `ideapad-laptop` and `thinkbook_21j8`.
- `integration/systemd/README.md`: Systemd daemon, restoration unit, and sleep-hook behavior.
