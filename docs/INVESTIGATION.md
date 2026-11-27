# Investigation Timeline

Chronological summary of firmware analysis and live hardware experiments on the
Lenovo ThinkBook 16p Gen 4 (`LENOVO 21J8`, board `LNVNB161216`, BIOS
`LRCN52WW`, EC `1.46`). Raw artifacts and manifests live under
`archive/investigation/`. For the consolidated technical specification derived
from these findings, see `docs/HARDWARE_FACTS.md`.

## 1. Firmware Extraction and Static Analysis (2026-07)

- Dumped and independently decompiled all 49 ACPI tables (`acpi.dat` SHA-256
  `7e7f4a78c243ce7679dc404a26cd1131e89965bbe69e271b44ae897cb9bcab63`; DSDT
  638,783 bytes, SHA-256
  `60bc0edfdda0ecc2572258aca01abac24cc43cc0dadc78de501a74df712fa908`; thermal
  WMI SSDT `ssdt1.dat` SHA-256
  `113168ed0b820cff2e9ff2a3154f38e2c71717d066276c9584f9f1f81713031a`) and decoded
  the `WM00` Binary MOF (`wm00.mof`).
- Extracted the 256 KiB ITE IT8380 (Andes NDS32) EC firmware image
  (`ITE8380-ECROM-LRCN52WW.bin`, SHA-256
  `ff7c54fc77b11e243abddec430211b6642d0fe9f6c7549c96919df0504cf3f33`) from
  `lrcn52ww.exe` (SHA-256
  `abb90e6938bb3f44ee735031b957f2c4460420f41a48a51e18d3fa9bdd21a862`) and
  disassembled/decompiled the fan task, automatic curve tables, host-command
  dispatcher, and safety flags in Ghidra.
- Statically inspected Lenovo Windows Intelligent Thermal Solution
  (`m6ln0a0f86ww1jb0.exe`, v1.4.9.3, SHA-256
  `e51ff65fc1d4a804ecc84aae93f901f3828cfc3d336fdb20a17f057632dc6252`) and Energy
  Management (`wwe00mae40.exe`, v15.11.29.70, SHA-256
  `884163897dd3a8315f1984aa14862421f59e96e9ab7e11bb088124c7aa00989f`). Confirmed
  `EC0.VPC0.DYTC` command packing, mapped functions `6` (`VAQM`) and `7`
  (`VIEP`), and established that ITS cooling boost (function `2`) is
  unimplemented on `LRCN52WW`.

## 2. Automatic Cooldown and Exclusion of EC Command `0x46` (2026-07-27)

- **Controlled load/cooldown trace**: A 90 s 16-worker `stress-ng` CPU load in
  `performance` raised automatic fans from `2600/2700` to `3800/3900` RPM during
  load; fans kept ramping to `4400/4400` RPM ~45 s after load stopped before
  stepping down slowly. Confirmed the ~5 s candidate-filter and step-delay
  behavior seen in EC disassembly.
  - Artifact: `hardware-experiments/cooldown-performance-full-load-20260727-211425.csv`
    (`609bb2f25138bdafda1acae5a606c4440fc501e4137f7897234636578e1c96b7`).
- **Bounded thermal method-4 (`0x46`) test**: One write of 4400 RPM while fans
  were already at 4400 RPM caused an audible dip to ~2100 RPM, then latched
  coordinated manual control across DYTC reset (`0x1ff`) and S5 power-off;
  recovery required disconnecting the RTC/BIOS battery. Permanently excluded
  thermal WMI methods 4/6 and EC command `0x46`.
  - Artifacts: `hardware-experiments/method4-4400-test-20260727-213334.csv`
    (`f90cfcd64c3fd88a51148d3a8619179293374bb5179555c3c26be88a6c59b0cc`),
    `method4-4400-stress-20260727-213334.log`
    (`1ae2da75b0e877ae5163bbbb8a1ebd5cb0fe77ed68115ec208283b9a685c53ec`).

## 3. MBV Control Path and Temperature Telemetry Validation (2026-07-28)

- **MBV `0x64` automatic-mode idempotence**: Three `MBEI(0xef, 0x64, 0x00)`
  calls while already automatic returned ACK `0xac` in 622, 725, and 569 us with
  no RPM dip or policy change across 420 s observation windows.
  - Artifacts: `hardware-experiments/auto-reset-0x64-test-20260728-004653.csv`
    (`d07ad505fb90a7206828c700b78f1001d759576de981f5e9fb35f2fa83a2564c`),
    `auto-reset-0x64-test-20260728-004653.kernel.log`
    (`303fdc15f485d7dd14d8ebb8f909df83856ac5a20e7f3f94914e1178e83821e0`).
- **MBV `0x61`/`0x62` independent targeting and `0x64` clear**: Independently
  set fan 1 (`0x61`) and fan 2 (`0x62`) to 4400 RPM for 90 s each (ACK `0xac`,
  no transient slowdown), then cleared each with `0x64` (ACK `0xac`, automatic
  convergence within ~18–22 s).
  - Artifacts: `hardware-experiments/manual-mbv-fan-test-20260728-013531.csv`
    (`f4aa273852a89e278debafd2d1677f7aac9af001cd0e6c077f66627d76e43153`),
    `manual-mbv-fan-test-20260728-013531.kernel.log`
    (`967310e00906be760b15754f3fccab287313339e6a72b590c8bcb0b7cc3bedba`).
- **MBV `0x60` temperature and `0xed/0xff` fan-data probe**: Confirmed 7 live
  temperature selectors matching ACPI `SEN1`–`SEN8` (`0` = unavailable) and
  established that the 256-byte `0xed/0xff` table is all zeros on this SKU.

## 4. Bounded Low-Target, Lifecycle, and Policy Round-Trip Tests (2026-08-04)

- Exercised independent and combined 4600 RPM targeting, AC/profile
  interactions, suspend, reboot, orderly S5 cold-boot recovery from 4600 RPM,
  and both 3-second bounded `3000/4600` RPM orientations (reset queued at
  ~3.000006 s, ACK `0xac`).
- Verified DYTC `low-power`, `balanced`, `performance`, Auto Quiet
  (`VAQM`/`FCMO=4`), and runtime `SUBE` round-trip distinguishing `FCMO=1`
  (`SUBE=0`) from `FCMO=0x0b` (`SUBE=1`).
- Artifacts: `hardware-experiments/stage09-development-20260804.csv`
  (`62bc9bb7b402a12bc5077c424b60d5c3aa7fa2262954f5438a6f92af81570d06`),
  `stage09-development-20260804-results.json`
  (`02ec571b9ae015e193b1887836c73a9972159bf6f4345146ee78c4c4620976bf`).

## 5. Policy Snapshot, AC/DC, and Direct Sensor Qualification (2026-08 – 2026-10)

- **Passive RegionField snapshots**: 20 consecutive double-sampled snapshots in
  enhanced performance confirmed stable readback of `FCMO`, `SUBE`, `CICF`,
  `CICM`, `VGKM`, `SMYH`, `SMMC`, `SAIM`, and all latent flags without invoking
  DYTC.
- **DYTC status selectors and transition-race check**: Qualified `0x0c`
  followed by `0x02` across `low-power`, `balanced`, and `performance` (normal
  status `0x08013b01`, `0x0001f001`, `0x08012b01`), and verified accept-or-reject
  consistency across 24 captures overlapping concurrent profile transitions
  (23 exact canonical matches, 1 `-EUCLEAN` rejection, 0 mixed reads).
- **AC/DC profile transitions**: Confirmed `performance` and `low-power` remain
  invariant across AC disconnect/reconnect, whereas `balanced` transitions on DC
  to firmware adaptive intelligent mode (`VAIM=1`, `SAIM=1`, `FCMO=9`,
  `CICF=0x0d`, `CICM=1`) and persists on AC reconnect until explicitly cleared.
- **Redundant tach and direct thermal methods**: 20 bracketed samples verified
  MBV `0x63` matches thermal methods 3/5 identically (40/40 exact); 20 bracketed
  samples (120 comparisons) verified thermal methods 11–14, 16, and 18 match MBV
  `0x60` selectors 1–6 identically, while methods 15 (`CHIS`) and 17 (`SSDS`)
  returned `0` in all 40 observations.

## 6. CPL / RAPL Power-Limit Qualification (2026-10-11 and 2026-11-27)

- **Initial AC/performance read-only capture (2026-10-11)**: 20 samples via
  thermal WMI methods 7 and 9 returned `CPL1=95`, `CPL2=115`, matching
  `intel-rapl-mmio:0` (`95/115 W`) while MSR `intel-rapl:0` held `90/115 W`.
  - Artifact: `hardware-experiments/power-readonly-20261011-01/capture.json`
    (`36741b5f95afb2186ae6ae42a42bd4179e81e4e3ac507adcfe7a6623d6898e8e`).
- **Cross-context AC/DC read-only matrix (2026-11-27)**: Six 20-sample runs
  (120 samples total) on kernel `7.3.4-300.fc45.x86_64` matched
  `intel-rapl-mmio:0` in exact integer watts on 120/120 samples across all four
  native operating pairs, including live transitions:
  - AC `performance`: `95/115 W` (`f9baa5b4df4704088a1e72c97a298a189b26e7609c7224d864526925c5fa17d3`)
  - AC `balanced`: `35/35 -> 70/85 W` (`a981f57f825e1e48ff44eb94847a30477bb6ff10002d56e78440e324a428626e`)
  - AC `low-power`: `70/85 -> 35/35 W` (`46177d47851e034915471c2320cc2bd45fb70a99335e18e7657b65b734f67435`)
  - DC `low-power`: `35/35 W` (`4b07d4a269cf503981462606760d82e390b1a911801fb477a146b731b7b0e951`)
  - DC `balanced`: `35/65 W` (`29423527549dd7e8490ec96444fa2b5134625c39c367c46a871b23f01105c028`)
  - DC `performance`: `95/115 W` (`390a0e52f88c277ab73b919d0f6a0b4a9a985ef805d068808f1745f7b0a5e8f8`)
  - Artifacts: `hardware-experiments/power-readonly-20261127-{ac,dc}-{performance,balanced,low-power}/`.
- **Bounded CPL setter qualification (2026-11-27)**: Verified thermal WMI
  methods 8 and 10 on AC (`performance`): baseline `95/115 W` -> applied
  `70/85 W` (`order=1,2`, `wmi_res=0,0`, immediate `intel-rapl-mmio:0` update,
  held steady for 5 s, MSR untouched at `90 W`) -> restored `95/115 W`
  (`order=2,1`, exact immediate and `+1 s` match), zero kernel faults.
  - Artifact: `hardware-experiments/power-setter-20261127-01/capture.json`
    (`8cfec52177d00358d2bfccbaf18363adc72e8de560aba28ddad980c60bd68cd8`).

## 7. Integrated Controller Validation on Stock Fedora `7.3.6` (2026-11-27)

Upstream commit `b66621ad2a8fb553c4cb75b9d69fead4f0532933` (backported into
Linux `7.3.6`) fixed the in-tree `platform_profile` locking deadlock, allowing
the controller to run as pure out-of-tree modules via Fedora `akmods` on stock
distro kernels.

Installed `thinkbook-21j8-0.1.0-1.fc45.noarch` and
`akmod-thinkbook-21j8-0.1.0-1.fc45.x86_64` (Secure Boot MOK-signed
`kmod-thinkbook-21j8-7.3.6-300.fc45.x86_64`) and validated end-to-end:

- **Default `enable_control=0`**: Telemetry, policy snapshot, and CPL readback
  worked; writes to `fan_targets`, `policy_request`, and `power_request`
  returned `EPERM`.
- **Active `enable_control=1`**: Verified 5-profile `platform_profile`
  delegation, `policy_request` gaming overlay (`custom` <-> `performance`),
  `power_request` (`70 85`, inverted `90 80` -> `EINVAL`, restore `95 115`,
  blocked with `EBUSY` while fan manual), paired/independent manual fans,
  kernel curve mode (`fan_curve_generation=1`), 3-second timed auto-expiry,
  `controller_restore.py`, and full `modprobe -r` / `modprobe` cycles with zero
  kernel warnings or deadlocks.
  - Artifact: `hardware-experiments/live-integrated-20261127-01/live_validation_7.3.6.json`
    (`d0de4152c183bc67819b8d0685eea217853dcc3b16a2f21aba560e4e60aeaf5c`).
- **Hardware `s2idle` suspend/resume + systemd restore**: Armed manual fan
  override (`4000/4200`, `timed 180`), completed ~30 s hardware `s2idle`
  (`ACPI: EC: interrupt blocked` -> `unblocked`), confirmed pre-suspend manual
  fan reset and automatic post-resume `thinkbook-21j8-sleep` ->
  `thinkbook-21j8-restore.service` execution (`status=0/SUCCESS` under enforcing
  SELinux), restoring `mode=curve` (`fan_curve_generation=2`),
  `platform_profile=performance`, and `power=85/105 W` matching
  `intel-rapl-mmio:0`.
  - Artifact: `hardware-experiments/live-integrated-20261127-01/suspend_resume_restore_7.3.6.json`
    (`5f3b42cba671e3a12fc10ef5a900daca74e5fc2ddffb86cdf59c37fc7dacb443`).
