#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VERSION="${1:-0.1.0}"
OUT_DIR="${2:-$ROOT/packaging/rpm/thinkbook-21j8-gui}"

PREFIX="thinkbook-21j8-gui-${VERSION}"
SRC_TARBALL="${PREFIX}.tar.gz"
VENDOR_TARBALL="${PREFIX}-vendor.tar.xz"
TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/tb21j8-gui-dist.XXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

STAGE="$TMPDIR/$PREFIX"
mkdir -p "$STAGE"

FILES=(
    Cargo.toml
    Cargo.lock
    data/io.github.el_file4138.ThinkBook21J8.desktop
    data/io.github.el_file4138.ThinkBook21J8.svg
    po/LINGUAS
    po/thinkbook-21j8-gui.pot
    po/es.po
    po/fr.po
    po/pl.po
    po/pt.po
    po/ru.po
    po/zh_CN.po
    src/main.rs
    src/dbus.rs
    src/i18n.rs
    src/model.rs
    src/prefs.rs
    src/presets.rs
    src/sys_telemetry.rs
    src/ui/mod.rs
    src/ui/fans.rs
    src/ui/modified_bar.rs
    src/ui/overview.rs
    src/ui/persistence.rs
    src/ui/policy_power.rs
    src/ui/window.rs
    src/widgets/mod.rs
    src/widgets/chassis_view.rs
    src/widgets/curve_editor.rs
    src/widgets/telemetry_chart.rs
)

for rel in "${FILES[@]}"; do
    if [[ ! -f "$ROOT/gui/$rel" ]]; then
        echo "Missing GUI release file: gui/$rel" >&2
        exit 1
    fi
    install -d "$STAGE/$(dirname "$rel")"
    cp -p "$ROOT/gui/$rel" "$STAGE/$rel"
done
cp -p "$ROOT/LICENSE" "$STAGE/LICENSE"

tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner \
    -C "$TMPDIR" -czf "$TMPDIR/$SRC_TARBALL" "$PREFIX"

VENDOR_STAGE="$TMPDIR/vendor-stage"
mkdir -p "$VENDOR_STAGE/.cargo"
cargo vendor --locked --manifest-path "$STAGE/Cargo.toml" "$VENDOR_STAGE/vendor" > /dev/null
cat > "$VENDOR_STAGE/.cargo/config.toml" <<'EOF'
[source.crates-io]
replace-with = "vendored-sources"

[source.vendored-sources]
directory = "vendor"
EOF

tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner \
    -C "$VENDOR_STAGE" -cJf "$TMPDIR/$VENDOR_TARBALL" .cargo vendor

mkdir -p "$OUT_DIR"
cp -f "$TMPDIR/$SRC_TARBALL" "$OUT_DIR/$SRC_TARBALL"
cp -f "$TMPDIR/$VENDOR_TARBALL" "$OUT_DIR/$VENDOR_TARBALL"
echo "Wrote $OUT_DIR/$SRC_TARBALL"
echo "Wrote $OUT_DIR/$VENDOR_TARBALL"
