#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VERSION="${1:-0.1.0}"
OUT_DIRS=(
    "$ROOT/packaging/rpm/thinkbook-21j8"
    "$ROOT/packaging/rpm/thinkbook-21j8-kmod"
)
if [[ $# -ge 2 ]]; then
    OUT_DIRS=("${@:2}")
fi

PREFIX="thinkbook-21j8-${VERSION}"
TARBALL="${PREFIX}.tar.gz"
TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/tb21j8-dist.XXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

STAGE="$TMPDIR/$PREFIX"
mkdir -p "$STAGE"

# Strict release allowlist: never include archive/, .git/, or build/test scratch artifacts.
FILES=(
    LICENSE
    Makefile
    README.md
    production/control.c
    production/control.h
    production/module.c
    production/policy.c
    production/policy.h
    production/policy_kernel.c
    production/policy_kernel.h
    production/power.c
    production/power.h
    production/power_transport.c
    production/power_transport.h
    production/profile_transaction.c
    production/profile_transaction.h
    production/supervisor.c
    production/supervisor.h
    production/transaction.c
    production/transaction.h
    integration/ideapad/Makefile
    integration/ideapad/bridge.patch
    integration/ideapad/delegation.patch
    integration/ideapad/thinkbook-bridge.h
    integration/dbus/io.github.el_file4138.ThinkBook21J8.conf
    integration/dbus/io.github.el_file4138.ThinkBook21J8.service
    integration/dbus/io.github.el_file4138.ThinkBook21J8.policy
    integration/systemd/thinkbook-21j8-dbus.service
    integration/systemd/thinkbook-21j8-restore.service
    integration/systemd/thinkbook-21j8-sleep
    packaging/ideapad-upstream/.kernel-version
    packaging/ideapad-upstream/UPSTREAM.txt
    packaging/ideapad-upstream/ideapad-compat.h
    packaging/ideapad-upstream/ideapad-laptop.c
    packaging/ideapad-upstream/ideapad-laptop.h
    daemon/controller_core.h
    daemon/controller_core.c
    daemon/controller_core_test.c
    daemon/thinkbook-21j8d.c
    daemon/thinkbookctl.c
    docs/CONTROLLER_CONFIGURATION.md
    docs/DBUS_CONTROL_ABI.md
    docs/FAN_CONTROL_ABI.md
    docs/HARDWARE_FACTS.md
    docs/INVESTIGATION.md
    docs/POLICY_CONTROL_ABI.md
    docs/POWER_CONTROL_ABI.md
)

for rel in "${FILES[@]}"; do
    if [[ ! -f "$ROOT/$rel" ]]; then
        echo "Missing release file: $rel" >&2
        exit 1
    fi
    install -d "$STAGE/$(dirname "$rel")"
    cp -p "$ROOT/$rel" "$STAGE/$rel"
done

tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner \
    -C "$TMPDIR" -czf "$TMPDIR/$TARBALL" "$PREFIX"

for dir in "${OUT_DIRS[@]}"; do
    mkdir -p "$dir"
    cp -f "$TMPDIR/$TARBALL" "$dir/$TARBALL"
    echo "Wrote $dir/$TARBALL"
done
