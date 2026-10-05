# `ideapad-laptop` Bridge and Delegation Patches

Patches applied to upstream `drivers/platform/x86/lenovo/ideapad-laptop.c` to
serialize DYTC access and delegate five-choice `platform_profile` control to
`thinkbook_21j8.ko` on `LENOVO 21J8 / LNVNB161216 / LRCN52WW / EC 1.46`.

## Patch Stack

1. **`bridge.patch`**:
   - Exports GPL-only `ideapad_tb21j8_transaction()` and
     `ideapad_tb21j8_profile_bind()` / `ideapad_tb21j8_profile_unbind()`
     (declared in `thinkbook-bridge.h`).
   - Executes controller policy callbacks under `ideapad_shared_mutex` and
     `priv->dytc->mutex`, verifying the exact VPC handle and DMI/BIOS/EC tuple.
   - Lock order: `ideapad_shared_mutex` -> `priv->dytc->mutex` ->
     `tb21j8.io_lock` -> `tb21j8.policy_control.lock`. Callers must never hold
     `io_lock` when entering the bridge, and callbacks must not re-enter
     `platform_profile` or `ideapad` bridge APIs.
2. **`delegation.patch`** (applies cleanly with `--fuzz=0` after `bridge.patch`):
   - On the exact 21J8 tuple, advertises five choices (`low-power`, `quiet`,
     `balanced`, `balanced-performance`, `performance`) on the existing
     `ideapad-laptop` `platform_profile` provider.
   - Delegates reads, sets, and firmware-event refreshes to `thinkbook_21j8`
     with transient `try_module_get`/`module_put` protection.
   - Returns `-ENODEV` when unbound (no fallback to DYTC reset `0x1ff`) and
     preserves cached profile on transient `-EBUSY` (attach/suspend).
   - Leaves all other machines on stock `ideapad-laptop` paths.

## Building and Checking

```sh
# Build against bundled upstream v7.3.6 source (default via top-level Makefile):
make -C integration/ideapad SOURCE=$(pwd)/packaging/ideapad-upstream

# Structural regression checks:
make -C integration/ideapad check
```

By default `Makefile` rejects version mismatches between `KDIR` and `SOURCE`
unless `ALLOW_SOURCE_MISMATCH=1` is passed (for example when using
`packaging/ideapad-upstream/ideapad-compat.h` across compatible 7.3.x builds).
