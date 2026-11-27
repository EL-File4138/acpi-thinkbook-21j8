# Hardware and Firmware Fact Basis

This document summarizes the firmware interfaces, register semantics, and safety
constraints established for the Lenovo ThinkBook 16p Gen 4 (`21J8`) and encoded
in `thinkbook_21j8.ko` and the bridged `ideapad-laptop.ko`. Supporting
experiments and artifact hashes are recorded in `docs/INVESTIGATION.md`.

## 1. Exact Target Identification

Both kernel modules gate behavior on the exact DMI and firmware identity:

| Field | Value |
| --- | --- |
| System vendor | `LENOVO` |
| Product name | `21J8` |
| Board name | `LNVNB161216` |
| BIOS version | `LRCN52WW` (2026-04-21) |
| EC firmware release | `1.46` |

Audited firmware artifacts:

- **DSDT**: 638,783 bytes, OEM `LENOVO`, table ID `CB-01`, revision 1, SHA-256
  `60bc0edfdda0ecc2572258aca01abac24cc43cc0dadc78de501a74df712fa908` (verified at
  runtime by `production/policy_kernel.c` before any `SUBE` write).
- **Thermal WMI SSDT** (archived `ssdt1.dat`): SHA-256
  `113168ed0b820cff2e9ff2a3154f38e2c71717d066276c9584f9f1f81713031a`.
- **EC ROM** (`ITE8380-ECROM-LRCN52WW.bin`, 256 KiB ITE IT8380 / Andes NDS32
  region at physical address `0xff000000` in `lrcn52ww.exe`): SHA-256
  `ff7c54fc77b11e243abddec430211b6642d0fe9f6c7549c96919df0504cf3f33`.

## 2. WMI Transports

`thinkbook_21j8.ko` binds two WMI method GUIDs and serializes all firmware calls
through one per-device mutex (`io_lock`):

### 2.1 Thermal WMI (`777B54E3-DDDC-4B2C-8B88-68A26A8835D0`, device `WM00`)

| Method | MOF name | AML behavior | Implementation status |
| ---: | --- | --- | --- |
| 3 | `GetFan1Speed` | Read EC MMIO `0xFE0B0406` (`FANS`), return `FANS * 100` RPM | Used (`fan1_input`) |
| 4 | `SetFan1Speed` | Divide by 100, issue EC I/O command `0x46` (`0x6C`/`0x68`) | **Excluded (unsafe)** |
| 5 | `GetFan2Speed` | Read EC MMIO `0xFE0B04FE` (`FA2S`), return `FA2S * 100` RPM | Used (`fan2_input`) |
| 6 | `SetFan2Speed` | Divide by 100, issue EC I/O command `0x46` (`0x6C`/`0x68`) | **Excluded (unsafe)** |
| 7 | `GetCPL1` | Read `CUPL.CPL1` (`GMHB()+0x59A0`), return `CPL1 / 8` (W) | Used (`power1_transport`) |
| 8 | `SetCPL1` | Write `ToInteger(Arg2) * 8` to `CUPL.CPL1`, return `0` | Used (`power_request`) |
| 9 | `GetCPL2` | Read `CUPL.CPL2` (`GMHB()+0x59A4`), return `CPL2 / 8` (W) | Used (`power2_transport`) |
| 10 | `SetCPL2` | Write `ToInteger(Arg2) * 8` to `CUPL.CPL2`, return `0` | Used (`power_request`) |
| 11–18 | Direct temps | Read EC fields `CPUT`, `GPUT`, `CPUS`, `GPUS`, `CHIS`, `SBTS`, `SSDS`, `RTMP` | Verified; `CHIS` (15) and `SSDS` (17) are permanently `0` (unavailable) |

**Why methods 4 and 6 (EC command `0x46`) are permanently excluded**: In EC
function `0x6d20`, command `0x46` sets both manual bits in EC RAM `0x21e`,
overwrites both targets (`0x22e`, `0xc20`), and immediately reprograms fan
outputs. Live testing at 4400 RPM caused an audible transient drop to ~2100 RPM
and latched coordinated manual control across DYTC reset and S5 power-off.

### 2.2 MBV WMI (`033D22A2-8254-46B8-BB7B-59C488C96A3F`, `Lfc_Mbv_Ec_Common_Cmd_Service`)

Methods 5 (getter name) and 6 (setter name) execute identical AML, forwarding
`MBEI(0xef, low_byte, high_byte)` to the EC:

| Payload (`u32`) | Subcommand | Firmware behavior | Implementation status |
| --- | ---: | --- | --- |
| `(sel << 8) \| 0x60` | `0x60` | Read integer °C for selector `1..7`: `1=CPUT` (CPU DTS), `2=GPUT` (GPU DTS), `3=CPUS` (CPU thermistor), `4=GPUS` (GPU thermistor), `5=RTMP` (Charge thermistor), `6=SBTS` (Ambient), `7=MPTS` (USB 5V). `0` means unavailable; `1`, `0xfa`, or `> 0xff` indicate transport/selector errors. | Used (`temp1..7_input`) |
| `(unit << 8) \| 0x61` | `0x61` | Set fan 1 manual bit (`0x21e`) and target byte (`0x22e`) in 100-RPM units; returns ACK `0xac`. | Used (fan 1 target) |
| `(unit << 8) \| 0x62` | `0x62` | Set fan 2 manual bit (`0x21e`) and target byte (`0xc20`) in 100-RPM units; returns ACK `0xac`. | Used (fan 2 target) |
| `(fan << 8) \| 0x63` | `0x63` | Read fan 1 (`fan=1`) or fan 2 (`fan=2`) tachometer byte (100-RPM units). | Redundant with thermal methods 3/5 |
| `0x00000064` | `0x64` | EC function `0x9292`: `state_021e &= 0x3f`, zero `0x22e` and `0xc20`, return ACK `0xac`. Globally clears both manual channels without reprogramming PWM. Idempotent when already automatic. | Used (global reset) |

Host command `0xed` with high byte `0xff` ("Fan Data" 256-byte table) returns
all zeros on this SKU and is unused.

## 3. EC Fan Control and Safety Model

- **Periodic control loop**: EC fan task runs every ~50 ms (50 ticks of a 1 ms
  base timer). Automatic candidate selection (`0xeb82` / `0xee1c`) requires 100
  consecutive identical invocations (~5 s) before adopting a new target, plus
  per-level up/down step delays (commonly another ~5 s per step).
- **Manual precedence hazard**: EC RAM byte `0x21e` bits `0x40`/`0x80` gate fan
  1 and fan 2 manual control. While either manual bit is set, the EC skips
  automatic curve evaluation and all identified autonomous high-temperature and
  sensor-failure fan overrides (`0xc14` bit 6 -> 4600 RPM, `0xc1e` bit 0 ->
  4600 RPM, `0x639` bit 1 GPU-sensor failure -> hardware max). No internal EC
  caller clears `0x21e`; only explicit host reset (`0x64`) does.
- **Consequences encoded in `thinkbook_21j8.ko`**:
  - Software supervision samples tachometers and CPU/GPU DTS every 250 ms on a
    `WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM` workqueue, triggers a latched
    4600/4600 RPM override at CPU >= 90 °C or GPU >= 80 °C, detects stalls after
    a 10 s spin-up settling window, and resets to automatic on telemetry loss,
    policy drift, suspend/hibernate, or orderly shutdown/reboot.
  - Reset is strictly global (`0x64`) and requires ACK `0xac`.
  - Software cannot guarantee cooling if the kernel hangs or a synchronous
    WMI/ACPI call blocks indefinitely; there is no EC manual-mode watchdog.

### Automatic EC Fan Curve Maxima (`FCMO`)

Decoded from `ITE8380-ECROM-LRCN52WW.bin` (inputs: `CPUT`, `GPUT`, `CPUS`;
autonomous thermal overrides reach 4600 RPM):

| `FCMO` | Firmware policy | Table selector | Normal hot-table max (RPM) |
| ---: | --- | ---: | ---: |
| `0x00` | Balanced / default | 0 | 3000 / 2900 |
| `0x02` | Low power | 1 | 2000 / 2000 |
| `0x01` | Ordinary performance (`SUBE=0`) | 2 | 3500 / 3500 |
| `0x08` | Gaming (`VGKM=1`) | 3 | 3900 / 3900 |
| `0x0b` | BIOS-enhanced performance (`SUBE=1`) | 4 | 4400 / 4400 |
| `0x06` | iEPM (`VIEP=1`) | 5 | 3500 / 3500 |
| `0x07` | Benchmark (`VIBS=1`) | 6 | 2000 / 2000 |
| `0x03`/`0x09` | Other performance / intelligent (`VAIM=1`) | 7 | 3500 / 3500 |
| `0x04`/`0x0a` | Auto Quiet (`VAQM=1`) / quiet policies | 8 | 2000 / 2000 |

## 4. Thermal Policy, DYTC, and `SUBE`

### 4.1 Platform-Profile Ownership

`VPC2004` / `ideapad_laptop` owns `/sys/firmware/acpi/platform_profile`. The
GameZone WMI GUID is present in ACPI, but Smart Fan methods 43–45 are absent,
so `lenovo_wmi_gamezone` does not register a provider.

`EC0.VPC0.DYTC` accepts packed 32-bit commands:

```text
arg = (cmd & 0x1ff) | ((func & 0x0f) << 12) | ((mode & 0x0f) << 16) | ((on & 1) << 20)
```

Supported SET (`cmd=1`) functions on `LRCN52WW` are `{0, 4, 5, 6, 7, 8, 0x0b,
0x0d}`; function 2 (Windows ITS cooling boost) returns status `2` (unsupported).
DYTC status queries `0x02` (normal) and `0x0c` (gaming) write `DYTP` and
`CICM`, so passive observation avoids calling DYTC and reads SystemMemory
`RegionField` objects directly instead.

### 4.2 Passive RegionField State

`production/policy_kernel.c` verifies every object is an
`ACPI_TYPE_LOCAL_REGION_FIELD` (rejecting `BankField`/`IndexField`) and requires
two consecutive identical snapshots:

- Core fields: `\_SB.PC00.LPCB.EC0.FCMO`, `\SUBE`, `\CICF`, `\CICM`, `\VGKM`,
  `\SMYH`, `\SMMC`, `\SAIM`.
- Latent flags (`flags` bitmask): bit 0 `\VSTD`, bit 2 `\VFBC`, bit 3 `\VMYH`,
  bit 4 `\VSTP`, bit 5 `\VAPM`, bit 6 `\VAQM`, bit 7 `\VIEP`, bit 8 `\VIBS`,
  bit 10 `\VAAA`, bit 11 `\VMMC`, bit 13 `\VAIM`.
- AC adapter state: `\_SB.PC00.LPCB.EC0.ADPT` (`0` or `1`).

### 4.3 Canonical Profile Mapping

| Linux `platform_profile` | `FCMO` | `VMMC`/`SMMC` | `VAQM` | `SUBE` |
| --- | ---: | --- | ---: | ---: |
| `low-power` | `2` | `1` / `3` | `0` | any |
| `quiet` | `4` | `0` / `0x0f` | `1` | any |
| `balanced` | `0` | `0` / `0x0f` | `0` | any |
| `balanced-performance` | `1` | `1` / `2` | `0` | `0` |
| `performance` | `11` (`0x0b`) | `1` / `2` | `0` | `1` |

Any active overlay (`VGKM`, `VSTP`, `VAPM`, `VIEP`, `VIBS`, `VAIM`, `VFBC`,
`VMYH`, `VAAA`) or unrecognized combination classifies as `custom`.

**Firmware AC/DC behavior**: Disconnecting AC while in `balanced` causes
firmware to activate adaptive intelligent mode (`VAIM=1`, `SAIM=1`, `FCMO=9`,
`CICF=0x0d`, `CICM=1`), which persists after AC reconnection until explicitly
cleared by a policy write. `low-power` and `performance` remain unchanged across
AC/DC transitions.

### 4.4 `SUBE` NVS Byte

`SUBE` controls whether MMC mode 2 resolves to ordinary performance (`FCMO=1`,
3500 RPM max) or BIOS-enhanced performance (`FCMO=0x0b`, 4400 RPM max). Because
the BIOS exposes no runtime AML setter for `SUBE`, `production/policy_kernel.c`
updates the audited SystemMemory byte at physical address `0x4190D2A7` under the
ACPI global lock only after confirming exact DMI/BIOS/EC identity, the exact
638,783-byte DSDT SHA-256, and matching pre-write AML/raw values, followed by
DYTC recomputation.

## 5. CPU Package Power Limits (CPL1 / CPL2)

- **AML mapping**: `ssdt1.dsl` defines OperationRegion `CUPL` at
  `GMHB() + 0x59A0` (`CPL1` 15-bit at `+0`, `CPL2` 15-bit at `+4`,
  `ByteAcc, NoLock, Preserve`). Methods 7 and 9 return `CPL1 / 8` and
  `CPL2 / 8`; methods 8 and 10 write `arg * 8` (Intel RAPL 1/8 W encoding) and
  return `0`. `NPCF` references the same region.
- **Hardware identity and units**: 140 read-only samples across AC/DC and all
  profiles plus a bounded AC write/hold/restore test proved exact 1-for-1
  integer-watt correspondence with `intel-rapl-mmio:0` (`PACKAGE_POWER_LIMIT`
  PL1/PL2). MSR `intel-rapl:0` remained independent at `90/115 W`, and
  `constraint_0_max_power_uw` (`45 W`) is nominal TDP metadata rather than the
  platform ceiling.
- **Native firmware operating envelope**:
  - `low-power` (AC/DC): `35 / 35 W`
  - `balanced` (DC): `35 / 65 W`
  - `balanced` (AC): `70 / 85 W`
  - `performance` (AC/DC): `95 / 115 W`
- **Qualified driver bounds**: `CPL1: 35..95 W`, `CPL2: 35..115 W`, invariant
  `CPL2 >= CPL1`, with write ordering raising CPL2 first when `target_cpl1 >
  current_cpl2` and lowering CPL1 first otherwise.

## 6. Kernel Locking Basis

In-tree `drivers/acpi/platform_profile.c` previously had an AB-BA deadlock
between `profile_lock` and sysfs kernfs active references during provider
registration/removal. Upstream commit
`b66621ad2a8fb553c4cb75b9d69fead4f0532933` ("ACPI: platform_profile: Separate
handler locking from sysfs lifetime", backported into Linux `7.3.6`) resolves
that deadlock. On stock `7.3.6+` kernels, only the two out-of-tree modules
(`ideapad-laptop.ko` with the ThinkBook bridge/delegation patches and
`thinkbook_21j8.ko`) are required.
