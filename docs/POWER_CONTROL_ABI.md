# Power Control ABI

Interface specification for CPU-package RAPL MMIO power limits (`CPL1` / `CPL2`)
on `/sys/class/hwmon/hwmonN/`. Hardware evidence and native operating ranges are
documented in `docs/HARDWARE_FACTS.md` and `docs/INVESTIGATION.md`.

## Qualified Bounds

On `LENOVO 21J8 / LNVNB161216 / LRCN52WW / EC 1.46`, `power_control_qualified`
is `1` with integer-watt bounds matching `intel-rapl-mmio:0`
(`PACKAGE_POWER_LIMIT` PL1/PL2):

- `CPL1`: `35..95` W
- `CPL2`: `35..115` W
- Invariant: `CPL2 >= CPL1`

## Attributes

| File | Access | Contract |
| --- | --- | --- |
| `power1_transport`, `power2_transport` | RO | Fresh `CPL1` / `CPL2` readings in integer watts via thermal WMI methods 7 and 9. Each read requires consecutive identical complete samples bracketed by passive policy and AC state. Returns `-EBUSY` while attaching/detaching/suspended. |
| `power_request` | WO | Root-only; requires `enable_control=1`. Accepts two whitespace-separated integer watt values (`CPL1 CPL2`) within qualified bounds and `CPL2 >= CPL1`. Rejected with `-EBUSY` during incomplete attachment, suspension, dirty state, or active manual fan control (`fan_possibly_manual=1`). |
| `power_reconcile` | WO | Accepts `adopt` (works even when `enable_control=0`). Observes and adopts a stable state without writing limits or claiming ownership. |
| `power_control_qualified` | RO | `1` when exact-machine bounds are bound. |
| `power_owned` | RO | `1` while the driver holds conditional power-limit ownership. |
| `power_dirty` | RO | `1` after an uncertain write, readback divergence, external drift while owned, or lifecycle invalidation while owned. Blocks further writes until `adopt`. |
| `power_operation_error`, `power_observation_error` | RO | Most recent write and observation errno (`0` when clean). |

## Execution and Ownership Semantics

- **Transport**: Thermal WMI methods 7/9 (read `/ 8`) and 8/10 (write `* 8`).
  Only changed channels are written. When raising `CPL1` above the current
  `CPL2`, `CPL2` is written first; otherwise `CPL1` is written first.
- **Verification**: A zero WMI setter return is never treated as proof of
  application. Complete bracketed readback (limits, passive policy, and AC
  state) is required after each step. Any divergence or error halts further
  writes and sets `power_dirty=1` without rollback or retry.
- **Drift supervision**: While `power_owned=1`, the driver observes limits every
  second. External changes (for example from firmware profile/AC transitions or
  another writer) or read failures relinquish ownership (`power_owned=0`) and
  set `power_dirty=1`; the driver never fights another actor by reasserting
  limits in the background.
- **Suspend / shutdown / removal**: Invalidate observations and ownership. If
  `power_owned` was `1` at suspend, `power_dirty` is set to `1` (`-EHOSTDOWN`)
  so userspace or a daemon must explicitly inspect and `adopt` (via
  `power_reconcile`) before issuing new power requests on resume. Resume never
  replays prior limits automatically.
