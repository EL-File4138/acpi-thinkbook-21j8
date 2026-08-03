# Hardware evidence index

Raw completed experiment outputs are archived under
`archive/investigation/hardware-experiments/` and intentionally excluded from
Git. They are retained for forensic reproduction, not used as active testbench
inputs.

The archive is a local project companion, not retrievable from a fresh Git
checkout. Before an upstream submission relies on these experiments, publish
the raw files as immutable release artifacts or Git LFS objects and retain the
same documented hashes.

The authoritative distilled findings, limitations, archive paths, and SHA-256
hashes are maintained in `docs/INVESTIGATION.md` under **Distilled hardware
experiment facts**. `DRIVER_PLAN.md` converts those facts into production-driver
requirements and remaining validation work.

Interrupted or superseded runs remain under `archive/obsolete/`.
