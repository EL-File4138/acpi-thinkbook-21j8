# Lenovo ThinkBook 16p Gen 4 ACPI fan interface

> Historical investigation narrative. Paths below describe the original flat
> workspace. Raw ACPI, vendor firmware, generated analysis, and completed raw
> hardware traces now live under `archive/investigation/`. The active
> `evidence/README.md` points to the distilled facts and archive. See
> `ARCHIVE_INDEX.md` for the current mapping.

Machine examined:

- Lenovo product `21J8`, ThinkBook 16p Gen 4
- Board `LNVNB161216`
- BIOS `LRCN52WW`, dated 2026-04-21
- Fedora kernel `7.1.4-204.fc44.x86_64`

## Current conclusion after hardware validation

This section supersedes earlier provisional statements below that manual
control should remain entirely read-only pending reset, lifecycle, and bounded
low-target testing.

The MBV interface is the only acceptable write path: subcommands `0x61` and
`0x62` independently target fan 1 and fan 2 in 100-RPM units, and global
subcommand `0x64` restores both channels to firmware automatic control. The
private `777...` setters and EC command `0x46` remain permanently excluded.

Hardware testing established:

- independent and combined 4400/4600 RPM targets without the `0x46` transient
  collapse;
- repeatable `0x64` acknowledgements and automatic convergence;
- recovery-path behavior across profile/AC interactions, suspend, reboot, and
  an isolated high-only S5 shutdown;
- both fixed three-second 3000/4600 RPM orientations, with reset attempts queued
  at approximately three seconds and successful `0x64` acknowledgements.

The resulting scope is a three-layer platform driver rather than a single
maximum-cooling control:

1. one canonical platform-profile owner mapping low-power, quiet, balanced,
   balanced-performance, and performance to the validated DYTC/SUBE states;
2. separate overlays for gaming, benchmark, iEPM/intelligent modes, enhanced
   performance, and GPU/power policy;
3. hwmon RPM targets, driver-tracked manual ownership, global
   return-to-automatic, temperatures, tachometers, and diagnostics.

The first writable fan milestone may be explicit maximum cooling and global
return-to-auto with exact DMI/BIOS gating, serialization, telemetry monitoring,
and a kernel-owned recovery lease. That milestone is not the full platform
driver. The 3000/4600 composites remain bounded experimental transactions, not
evidence for a persistent low-target or arbitrary fan-curve policy. Zero, raw
commands, PWM emulation, and per-fan automatic-mode switches remain out of
scope. Gaming, benchmark, iEPM, and GPU/power overlays remain read-only until
their fixed actions receive hardware validation.

The fundamental limitation remains: manual mode bypasses the identified EC
automatic thermal and sensor-failure fan escalation, while WMI/ACPICA calls are
uncancellable. No software-only driver can guarantee recovery from a kernel
hang, failed boot, or permanently blocked firmware call.

## Distilled hardware experiment facts

Raw outputs are preserved under
`archive/investigation/hardware-experiments/`. The following facts are the
durable results used by `DRIVER_PLAN.md`.

| Experiment | Proven fact | Archived artifact and SHA-256 |
|---|---|---|
| Controlled automatic load/cooldown | A 16-worker CPU load raised automatic fan speed from 2600/2700 to 3800/3900 RPM during the 90-second load. Firmware continued ramping after load removal and reached 4400/4400 about 45 seconds later before a slow, stepped cooldown. This confirms substantial automatic debounce, hysteresis, and delayed output ramping. | `cooldown-performance-full-load-20260727-211425.csv` — `609bb2f25138bdafda1acae5a606c4440fc501e4137f7897234636578e1c96b7` |
| MBV reset while already automatic | Three MBV `0x64` calls returned `0xAC` in 622, 725, and 569 microseconds. No immediate RPM or policy transition occurred. The call is idempotent in automatic mode. | `auto-reset-0x64-test-20260728-004653.csv` — `d07ad505fb90a7206828c700b78f1001d759576de981f5e9fb35f2fa83a2564c`; `auto-reset-0x64-test-20260728-004653.kernel.log` — `303fdc15f485d7dd14d8ebb8f909df83856ac5a20e7f3f94914e1178e83821e0` |
| Independent MBV fan targeting | MBV `0x61` targets fan 1 and `0x62` targets fan 2. At 4400 RPM, each channel changed independently, used the normal periodic controller, and returned to automatic behavior after global `0x64`. | `manual-mbv-fan-test-20260728-013531.csv` — `f4aa273852a89e278debafd2d1677f7aac9af001cd0e6c077f66627d76e43153`; `manual-mbv-fan-test-20260728-013531.kernel.log` — `967310e00906be760b15754f3fccab287313339e6a72b590c8bcb0b7cc3bedba` |
| Unsafe private setter | One private method-4/command-`0x46` write caused a sharp transient slowdown, then latched coordinated manual control. DYTC reset and S5 did not clear it; EC backup-power removal was required. The private `777...` setters and command `0x46` must never be exposed. | `method4-4400-test-20260727-213334.csv` — `f90cfcd64c3fd88a51148d3a8619179293374bb5179555c3c26be88a6c59b0cc`; `method4-4400-stress-20260727-213334.log` — `1ae2da75b0e877ae5163bbbb8a1ebd5cb0fe77ed68115ec208283b9a685c53ec` |
| Fixed bounded low-target transactions | Both exact composites, fan1=3000/fan2=4600 and fan1=4600/fan2=3000, completed with setter and recovery ACK `0xAC`. Reset was queued about 3.000006 seconds after the low deadline was armed; both actions ended idle with no manual or lease state. Temperatures remained low. | `stage09-development-20260804.csv` — `62bc9bb7b402a12bc5077c424b60d5c3aa7fa2262954f5438a6f92af81570d06`; `stage09-development-20260804-results.json` — `02ec571b9ae015e193b1887836c73a9972159bf6f4345146ee78c4c4620976bf` |
| Orderly S5 high-only recovery | The machine powered off while both MBV fans were fixed at 4600 RPM. On cold boot, before an explicit reset, backend telemetry reported automatic/idle state, no leases, 2400/2500 RPM, and the exact enhanced-performance policy. This proves the complete orderly S5 path returned automatic control; the observation does not isolate whether the kernel shutdown callback or another orderly firmware transition was causal. | Recorded in `stage09-development-20260804-results.json` above. |

Additional validated facts without separate retained raw files:

- Linux standard low-power, balanced, and performance transitions produce the
  expected DYTC/FCMO states.
- Auto Quiet produces VAQM/FCMO 4 and returns cleanly through balanced.
- The runtime SUBE round-trip distinguishes MMC mode 2 with FCMO 1 from MMC
  mode 2 with FCMO 0x0b. The validation write proves behavior, not an
  upstream-safe production setter.
- High-only 4600 RPM targeting works independently, in both orders, and
  idempotently; profile and AC transitions do not prevent global reset.
- Recovery-path injections and orderly suspend/reboot behavior returned to
  automatic state. They do not prove recovery from panic, hard lockup, abrupt
  power loss, failed boot, or a permanently blocked WMI call.

These experiments do **not** establish safe arbitrary RPM ranges, persistent
sub-maximum targets, zero/fan-off behavior, per-fan automatic mode, a hardware
watchdog, or compatibility beyond product 21J8 and BIOS LRCN52WW.

## Artifacts

- `acpi.dat`: aggregate ACPI dump
- `dsdt.dat`, `ssdt*.dat`: extracted binary tables
- `dsdt.dsl`, `ssdt*.dsl`: independently decompiled tables
- `wm00.mof`: decoded Binary MOF for the Lenovo WM00 WMI device
- `thinkbook_wmi_fan.c`: maintained read-only fan and temperature hwmon driver
- `thinkbook_wmi_diag.c`: historical read-only MBV table diagnostic, not built
- `cooldown-performance-full-load-20260727-211425.csv`: controlled load and
  automatic cooldown trace in the `performance` DYTC profile
- `driver/lrcn52ww-extracted/ITE8380-ECROM-LRCN52WW.bin`: exact 256 KiB EC
  firmware region extracted from the current BIOS updater
- `tools/ITE8380-ECROM-LRCN52WW.disasm.txt`: Ghidra NDS32 instruction export
- `tools/ITE8380-ECROM-LRCN52WW.decomp.c`: targeted Ghidra decompilation
- `tools/decode_fan_curves.py`: decoder for the EC's automatic fan curves
- `tools/ITE8380-ECROM-LRCN52WW.temperature-source-decomp.c`: temperature
  source, filtering, and invalid-value paths
- `tools/ITE8380-ECROM-LRCN52WW.safety-decomp.c`: fan task and manual-mode
  safety-path analysis

`acpi.dat` SHA-256:

```text
7e7f4a78c243ce7679dc404a26cd1131e89965bbe69e271b44ae897cb9bcab63
```

The dump contains 49 tables. The DSDT is 638,783 bytes, OEM `LENOVO`,
table ID `CB-01`, revision 1. Joint disassembly failed because several Lenovo
SSDTs redefine namespace objects, so the DSDT and each SSDT were disassembled
independently.

## Confirmed fan telemetry

`ssdt1.dsl` defines WMI device `WM00`. Its method GUID is:

```text
777B54E3-DDDC-4B2C-8B88-68A26A8835D0
```

The decoded MOF names these methods:

| ID | MOF name | AML behavior |
|---:|---|---|
| 3 | `GetFan1Speed` | Read EC field `FANS`, multiply by 100, return RPM |
| 4 | `SetFan1Speed` | Divide input by 100, issue EC command `0x46` |
| 5 | `GetFan2Speed` | Read EC field `FA2S`, multiply by 100, return RPM |
| 6 | `SetFan2Speed` | Divide input by 100, issue EC command `0x46` |

The DSDT maps the status fields in an EC MMIO mirror at physical address
`0xFE0B0400`:

```text
FANS: offset 0x06, one byte
FA2S: offset 0xFE, one byte
```

Thus the firmware's reported values are:

```text
fan 1 RPM = FANS * 100
fan 2 RPM = FA2S * 100
```

This scaling was validated through the WMI methods. Initial live values were
4300 and 4400 RPM. A subsequent ten-second sample reported 4400 RPM for both
fans while CPU package temperature varied from 76 to 90 C.

## Read-only Linux driver

The maintained module combines the two proven read-only WMI interfaces:

- GUID `777B54E3-DDDC-4B2C-8B88-68A26A8835D0`, methods 3 and 5, for fan RPM.
- GUID `033D22A2-8254-46B8-BB7B-59C488C96A3F`, method 5 and subcommand
  `0x60`, for seven temperature channels.

It registers one hwmon device named `thinkbook_wmi` and exposes:

```text
/sys/class/hwmon/hwmonX/fan1_input
/sys/class/hwmon/hwmonX/fan2_input
/sys/class/hwmon/hwmonX/temp1_input ... temp7_input
/sys/class/hwmon/hwmonX/temp1_label ... temp7_label
/sys/class/hwmon/hwmonX/firmware_profile_mode
/sys/class/hwmon/hwmonX/bios_enhanced_performance
/sys/class/hwmon/hwmonX/dytc_function
/sys/class/hwmon/hwmonX/dytc_mode
/sys/class/hwmon/hwmonX/dytc_mmc_enabled
/sys/class/hwmon/hwmonX/dytc_mmc_mode
/sys/class/hwmon/hwmonX/dytc_capabilities
```

The temperature labels are CPU DTS, GPU DTS, CPU thermistor, GPU thermistor,
Charge thermistor, Ambient, and USB 5V. Firmware temperatures are integer
degrees Celsius and are exported in hwmon millidegrees Celsius. A zero firmware
value is reported as `-ENODATA`, because the EC uses zero for an unavailable
sensor. MBV transport/status values `1` and `0xfa`, and results wider than one
byte, are rejected as I/O errors rather than presented as temperatures.

The driver serializes both WMI interfaces with one mutex and registers hwmon
only after both GUID devices are present. It is restricted to the exact tested
platform by DMI vendor `LENOVO`, product `21J8`, board `LNVNB161216`, and BIOS
`LRCN52WW`.

It implements no write callback. It contains no calls to fan methods 4 or 6,
MBV methods 2 or 6, or MBV control subcommands `0x61`, `0x62`, or `0x64`.

The seven firmware-policy files are decimal, read-only diagnostics mapped to
`FCMO`, `SUBE`, current DYTC function/mode (`CICF`/`CICM`), MMC enable/mode
(`VMMC`/`SMMC`), and capability bits (`FCAP`), respectively. Module
initialization resolves each ACPI object and requires it to be the exact audited
`RegionField` type before the driver registers. `BankField` and `IndexField`
objects are rejected because reading them writes selector registers. On this
exact DMI- and BIOS-gated AML, the accepted fields are SystemMemory-backed and
reading them does not invoke DYTC or an EC host command. Each file is read
independently, so values sampled during a concurrent profile transition are not
an atomic policy snapshot.

Build and sign it for the running Fedora kernel:

```bash
make
pkexec /usr/src/kernels/$(uname -r)/scripts/sign-file sha256 \
  /etc/pki/akmods/private/private_key.priv \
  /etc/pki/akmods/certs/public_key.der \
  ./thinkbook_wmi_fan.ko
```

Load and read it:

```bash
pkexec insmod ./thinkbook_wmi_fan.ko
sensors thinkbook_wmi-\*
```

Unload it:

```bash
pkexec rmmod thinkbook_wmi_fan
```

The module was built, signed with the machine's enrolled akmods MOK, loaded,
polled 50 times without error, unloaded, and loaded again successfully. Both
WMI devices bound to the module and no new kernel or ACPI warning was recorded.
Removal was also tested while repeated hwmon reads were active; it completed
without deadlock, and the module loaded normally afterward.

## Fan control transport

Methods 4 and 6 both accept a `uint32` value described by the MOF as fan
speed. AML divides that value by 100, writes command `0x46` to SystemIO port
`0x6C`, waits 5 ms, and writes the quotient to data port `0x68`.

Equivalent pseudocode for either setter is:

```text
requested_unit = requested_rpm / 100
outb(0x46, 0x6c)
sleep(5 ms)
outb(requested_unit, 0x68)
```

This is the firmware-supported direct-target transport, but it is not safe to
expose. The AML and MOF do not specify:

- the accepted RPM range
- whether a zero value stops a fan or selects automatic mode
- why both nominally independent setters issue the same command sequence
- how long manual mode persists or how it interacts with thermal safeguards

Do not write offsets `0x06` or `0xFE`; they are tachometer/status fields, not
control registers. The only direct setter invocation was the bounded method-4
test documented below; its unsafe result is why methods 4 and 6 must not be
exposed or repeated.

At this stage of the investigation, the only live-validated control was
Lenovo's standard platform profile:

```text
/sys/firmware/acpi/platform_profile
choices: low-power balanced performance
```

This interface is registered by the in-tree `ideapad_laptop` driver on the
machine's `VPC2004` ACPI device and directly evaluates `EC0.VPC0.DYTC`. Linux
maps its profiles to this BIOS as follows:

| Linux profile | DYTC operation | BIOS result |
|---|---|---|
| `balanced` | command `0x1ff` (reset policy) | Clear mode flags and restore default policy |
| `low-power` | SET function `0x0b`, mode 3, on | Select the BIOS low-power/quiet policy |
| `performance` | SET function `0x0b`, mode 2, on | Select the BIOS performance policy |

All three transitions were tested through sysfs and read back successfully.
The test started in `performance`, selected `balanced`, `low-power`, and
`performance` for three seconds each, then restored `performance`. No kernel
DYTC or ACPI error was logged. Both fans remained at 4400 RPM while the CPU was
about 78 C, so this short hot-system test validates mode control but does not
measure the profiles' steady-state fan curves.

The adjacent `fan_mode` sysfs attribute remained 0 throughout. It uses legacy
VPC EC commands and is separate from the DYTC platform-profile interface.

### Thermal-profile architecture and fan-ramp delay

The firmware contains more thermal-policy states than Linux's three generic
profile names suggest, but they are not two simultaneously active Linux
platform-profile providers. The active provider is `ideapad_laptop` on the
`VPC2004` ACPI device. Although the Lenovo GameZone WMI GUID is present, this
BIOS does not implement Smart Fan methods 43-45, so `lenovo_wmi_gamezone`
cannot register its Quiet/Balanced/Performance/Extreme/Custom provider.

Static strings in the exact `LRCN52WW` BIOS identify the normal Lenovo setup
selector as `System Performance Mode`, with these choices:

- `Intelligent Cooling`, corresponding to Linux `balanced`/DYTC reset
- `Extreme Performance`, corresponding to Linux `performance`/MMC mode 2
- the quieter battery-life mode, corresponding to Linux `low-power`/MMC mode 3

Lenovo's Windows ITS service confirms the same mapping, calling these states
`Intelligent Cooling Mode`, `Extremely Performance Mode`, and `Long Battery
Life Mode`. Linux's `performance` label is therefore already Lenovo's ordinary
Extreme Performance state; it is not a weaker fourth choice hidden by Linux.

The BIOS also contains a separate option described as:

```text
Additionally enhance the system performacne under Extreme Performance Mode.
```

Its enable/disable help text says that it enhances Extreme Performance or uses
the default Extreme Performance setting. This matches the AML configuration
byte `SUBE`: when MMC mode 2 is selected, `SUBE=0` produces `FCMO=1`, while
`SUBE!=0` produces the distinct boosted state `FCMO=0x0b`. This is the likely
"maximum performance" selector observed in BIOS. It is an additional BIOS
gate layered on the same DYTC performance selection, not a second Linux
platform-profile interface. Linux currently exposes no supported control for
`SUBE`. The later validation backend proved the runtime state transition, but
did so through an exact physical-memory test mechanism that is not suitable for
production. A firmware-supported setter remains a driver-plan blocker.

The combined read-only driver confirmed the current BIOS setting and standard
profile transitions directly:

```text
balanced:    fcmo=0x00 sube=1 cicf=0x00 cicm=0x0f vmmc=0 smmc=0x0f
low-power:   fcmo=0x02 sube=1 cicf=0x0b cicm=0x03 vmmc=1 smmc=0x03
performance: fcmo=0x0b sube=1 cicf=0x0b cicm=0x02 vmmc=1 smmc=0x02
```

The final separate sysfs diagnostics report this active performance state in
decimal as `11`, `1`, `11`, `2`, `1`, `2`, and `10737` (`FCAP=0x29f1`).

The original `performance` profile was restored after this supported
platform-profile test. This confirms that the BIOS enhancement is enabled and
that Linux `performance` selects the enhanced 4400-RPM curve on this machine.
No separate fourth Linux profile is required while `SUBE=1`; disabling the BIOS
option should make the same Linux selection produce `FCMO=1` instead.

A separate DYTC gaming command can select `VGKM`/`FCMO=8`, but it is not the
GameZone Smart Fan profile interface and is not exposed by `ideapad_laptop`.
The BIOS strings above specifically match the `SUBE`/`FCMO=0x0b` explanation
for the extra enhanced-performance selector.

EC disassembly also explains the slow fan response under sudden load. The fan
task is scheduled every 50 base-timer ticks. The timer's 60,000-tick minute
counter strongly identifies a 1 ms base tick, so the fan task cadence is about
50 ms. Function `0xeb82` computes candidate targets, but helper `0xee1c`
requires each candidate to remain unchanged for 100 fan-task invocations before
copying it to the active automatic target. The minimum stable-target delay is
therefore about five seconds.

The controller then moves its output toward that target one step at a time.
Each curve level supplies separate up/down delay counters. At higher
performance levels the up counter is commonly 100, which can mean another five
seconds between controller-output increments. Candidate changes reset the
first five-second filter. Consequently, performance changes power limits and
fan curves but does not request immediate maximum fan speed; the two-stage
delay can leave a sudden workload well ahead of cooling response.

Relevant decompiler exports are:

```text
tools/ITE8380-ECROM-LRCN52WW.profile-decomp.c
tools/ITE8380-ECROM-LRCN52WW.profile-target-decomp.c
```

### Automatic fan curves

The exact EC image contains nine curve selectors. Each level is an 11-byte
record containing fan 1 and fan 2 targets in 100-RPM units, output up/down delay
counters, and rise/fall thresholds for three sensors. A separate selector
record supplies cold/hot table pointers and hysteresis thresholds.

`tools/decode_fan_curves.py` decodes the complete tables. The profile mapping
and maximum normal target in each hot table are:

| FCMO | Policy | Selector | Maximum normal target |
|---:|---|---:|---:|
| `0x00` | Balanced/default | 0 | 3000/2900 RPM |
| `0x02` | Low power | 1 | 2000/2000 RPM |
| `0x01` | Ordinary performance | 2 | 3500/3500 RPM |
| `0x08` | Gaming | 3 | 3900/3900 RPM |
| `0x0b` | BIOS-enhanced performance | 4 | 4400/4400 RPM |
| `0x06` | iEPM | 5 | 3500/3500 RPM |
| `0x07` | Benchmark | 6 | 2000/2000 RPM |
| `0x03`/`0x09` | Other performance policies | 7 | 3500/3500 RPM |
| `0x04`/`0x0a` | Quiet policies | 8 | 2000/2000 RPM |

This confirms that the BIOS enhanced-performance gate, `SUBE` producing
`FCMO=0x0b`, selects the curve that reaches 4400 RPM. Linux `performance`
maps to `FCMO=1` only when that BIOS gate is disabled and then normally tops
out at 3500 RPM. Two
autonomous high-temperature flags can override any automatic curve candidate
to `0x2e`, or 4600 RPM; these flags explain automatic readings above a
profile's normal table maximum.

The three curve inputs are CPU DTS (`CPUT`), GPU DTS (`GPUT`), and CPU
thermistor (`CPUS`). The firmware takes the highest curve level requested by
any enabled input. A separate enabled-sensor priority chooses which input
selects the cold or hot table.

### Manual-mode safety precedence

EC RAM byte `0x21e` contains the fan 1 and fan 2 manual-override bits. The fan
task always runs the manual controllers, but it calls automatic curve
selection and the automatic controller only when both manual bits are clear.
This has a critical consequence: manual mode bypasses all identified automatic
fan safety escalation.

Static tracing found these automatic safeguards:

- sustained high-temperature conditions set `0xc14` bit 6 and request 4600 RPM
- another multi-sensor thermal condition sets `0xc1e` bit 0 and requests 4600 RPM
- repeated GPU-temperature transport failures set `0x639` bit 1 and force the
  fan controller to hardware maximum

None clears the manual bits, and the automatic functions that consume these
flags are skipped while either fan is manual. No independent emergency writer
to the fan outputs was found. Manual bits are cleared only by explicit host
commands: MBV `0x64`, direct command-`0x46` data `0x84`, or host commands
`0x76`/`0x77`.

Therefore unrestricted writable fan control is not suitable for a production
driver on this firmware. A low manual target can suppress the normal thermal
and sensor-failure fan escalation. At this stage of the investigation, the
maintained interface was kept read-only until reset, lifecycle, and bounded
target behavior could be tested. Those later tests narrow the supported scope
as described in the current conclusion above; they do not make unrestricted
manual control fail-safe.

### Live MBV automatic-reset validation

MBV control subcommand `0x64` was validated three times while firmware control
was already automatic. A temporary test build could issue only WMI method 6 on
GUID `033D22A2-8254-46B8-BB7B-59C488C96A3F` with the fixed input
`0x00000064`; it contained no `0x61`, `0x62`, command-`0x46`, or arbitrary
command path. The maintained source and loaded module were restored to their
strictly read-only form afterward.

All three calls returned the expected `0xac` acknowledgement:

| Trial | Pre/post fans | Pre/post CPU/GPU | Latency |
|---:|---:|---:|---:|
| 1 | 3500/3500 RPM | 69/57 C | 622 us |
| 2 | 3500/3500 RPM | 69/57 C | 725 us |
| 3 | 3000/2900 RPM | 63/56 C | 569 us |

No immediate fan-speed transition occurred. `FCMO`, `SUBE`, `CICF`, `CICM`,
`VMMC`, `SMMC`, the active `performance` profile, and all temperature channels
remained unchanged by each call.

The initial monitoring rule aborted Trial 1 after a short spontaneous CPU
spike because it used an instantaneous 95 C threshold. The approved revised
rule aborts only after CPU DTS or package temperature remains above 95 C for
ten continuous seconds. Trial 2 and Trial 3 then completed full 420-second
observations:

- Trial 2 fans ranged 3500-4500 and 3500-4400 RPM. CPU DTS peaked at 95 C,
  package temperature peaked at 98 C, and the longest continuous excursion
  above 95 C was about 5.0 seconds.
- Trial 3 fans ranged 2700-3800 and 2700-3700 RPM. CPU DTS peaked at 82 C and
  package temperature peaked at 85 C, with no excursion above 95 C.

The evidence establishes that `0x64` is idempotent in automatic mode, does not
produce command-`0x46`'s transient RPM collapse, and does not alter the active
thermal profile. This automatic-mode-only test did not by itself prove that
`0x64` clears a target previously set through MBV `0x61` or `0x62`; the later
independent-fan validation below supplied that proof.

Artifacts:

```text
auto-reset-0x64-test-20260728-004653.csv
  SHA256 d07ad505fb90a7206828c700b78f1001d759576de981f5e9fb35f2fa83a2564c
auto-reset-0x64-test-20260728-004653.kernel.log
  SHA256 303fdc15f485d7dd14d8ebb8f909df83856ac5a20e7f3f94914e1178e83821e0
tools/capture_auto_reset.py
  SHA256 5981cb53340cd3d89d9816eed10b5b68a7a3d24bcb1f566b9cd0e8bb0605eeec
```

### Live MBV independent-fan validation

The MBV setters and automatic reset were then validated in one bounded,
high-only sequence. A temporary test build accepted only these fixed actions:

- WMI method 6, input `0x00002c61`: fan 1 target 4400 RPM.
- WMI method 6, input `0x00002c62`: fan 2 target 4400 RPM.
- WMI method 6, input `0x00000064`: restore both fans to automatic control.

The build rejected a setter unless both fans were between 2000 and 4000 RPM,
CPU DTS was at most 85 C, GPU DTS was at most 75 C, and all seven audited
firmware-policy fields matched enhanced `performance`. It sampled both
tachometers every 100 ms for three seconds after each command and required the
expected `0xac` acknowledgement. No command-`0x46` path, lower target, zero
target, arbitrary command, or unsafe `777...` setter was present.

The one-minute automatic baseline ranged from 2700-3500 RPM on fan 1 and
2800-3500 RPM on fan 2. Results were:

| Action | Pre-command fans | Acknowledgement | Three-second fan ranges | Sustained result |
|---|---:|---:|---:|---:|
| fan 1 = 4400 | 3100/3000 | `0xac`, 1337 us | 3000-4500 / 3000-3000 | fan 1 4300-4400; fan 2 3000 |
| automatic reset | 4400/3000 | `0xac`, 718 us | 4300-4400 / 2800-3000 | automatic channels converged |
| fan 2 = 4400 | 3400/3300 | `0xac`, 766 us | 3200-3400 / 3300-4500 | fan 1 2400-3500; fan 2 4300-4500 |
| automatic reset | 3500/4400 | `0xac`, 1189 us | 3500-3500 / 4200-4400 | automatic channels converged |

Each manual phase was observed for 90 seconds. Fan 1 and fan 2 are therefore
independently addressed by subcommands `0x61` and `0x62`; the nominal MBV names
match the physical tachometer channels. Neither setter produced the sharp
low-RPM transition observed with command `0x46`.

After the fan 1 reset, the formerly manual channel reached at most 3500 RPM
within about 6.0 seconds of the telemetry phase and the two channels converged
within about 22.2 seconds. After the fan 2 reset, those times were about 5.0 and
18.1 seconds. Final automatic readings were 3000/2900 RPM. The platform profile
remained `performance`, all policy snapshots remained identical, CPU package
temperature remained below 85 C, and no new kernel warning was recorded.

This proves that `0x64` clears an active target set through either MBV setter,
not merely that it is idempotent in automatic mode. It also confirms that the
MBV setters use the normal periodic fan controller rather than the unsafe
immediate command-`0x46` programming path. The result does not make low manual
targets safe: manual mode still bypasses the identified autonomous thermal and
sensor-failure maximum-fan paths.

Artifacts:

```text
manual-mbv-fan-test-20260728-013531.csv
  SHA256 f4aa273852a89e278debafd2d1677f7aac9af001cd0e6c077f66627d76e43153
manual-mbv-fan-test-20260728-013531.kernel.log
  SHA256 967310e00906be760b15754f3fccab287313339e6a72b590c8bcb0b7cc3bedba
```

### Manual-control conclusions

Manual control must use the MBV interface and must never expose the private
command-`0x46` setters. Hardware validation established:

1. MBV subcommand `0x64` is idempotent while already automatic and clears active
   targets set through `0x61` or `0x62`.
2. `0x61` and `0x62` independently select fan 1 and fan 2. Independent and
   combined 4400/4600 RPM operation is proven.
3. MBV targets ramp through the periodic controller without the sharp transient
   slowdown produced by command `0x46`.
4. A kernel-owned lease and centralized `0x64` recovery path were exercised for
   timeout, telemetry, lifecycle, AC/profile interaction, and bounded low-target
   conditions.
5. Both fixed 3000/4600 orientations completed under a three-second low-target
   deadline, but this does not justify persistent lower targets or an arbitrary
   fan-curve range.

The global nature of `0x64` means per-fan automatic-mode switches would be
misleading: restoring either channel restores both. A native RPM-target ABI is
more faithful than pretending the firmware accepts PWM duty, but current Linux
fan-control applications generally expect writable `pwmN`. Userspace
integration therefore requires either native `fanN_target` support in the
controller application or a deliberately documented RPM-to-control mapping.

Even with a kernel lease, an unrecoverable kernel hang or failure to boot can
leave an EC manual target persistent. Initial production control should
therefore be explicit opt-in and high-only; unrestricted low-speed control
cannot be considered fail-safe on this firmware.

### Integrated validation harness — schema 4

`tools/validation_harness.py` and `VALIDATION_PLAN.md` implement a complete
schema-4 full-run state machine. One `authorize-full RUN_DIR` command (TTY
required, prints exact scope summary, plain yes/no confirmation) binds stages
00–09 to the run UUID, manifest digest, exact artifact hashes including backend
module/source, all 15 exact capabilities, and exact low-action semantics. After
authorization any artifact or capability change invalidates the run.

`resume RUN_DIR` then drives all stages sequentially until passed, failed, or an
operator checkpoint. There are no stage-specific phrase gates. Three operator
checkpoints exist: `ac-disconnected`, `ac-reconnected`, and `s5-powered-on`.
Persist-before-dispatch ensures crash safety; ambiguous in-flight state triggers
verified reset, never replay.

```bash
# Create a fresh run
uv run tools/validation_harness.py init validation-runs/<run-id>
# Inspect
uv run tools/validation_harness.py status validation-runs/<run-id>
# Authorize (TTY required)
uv run tools/validation_harness.py authorize-full validation-runs/<run-id>
# Execute all stages
uv run tools/validation_harness.py resume validation-runs/<run-id>
# Operator checkpoints
uv run tools/validation_harness.py checkpoint validation-runs/<run-id> ac-disconnected
uv run tools/validation_harness.py checkpoint validation-runs/<run-id> ac-reconnected
uv run tools/validation_harness.py checkpoint validation-runs/<run-id> s5-powered-on
# Systemd resume service for reboot/S5
uv run tools/validation_harness.py install-resume-service validation-runs/<run-id>
uv run tools/validation_harness.py remove-resume-service validation-runs/<run-id>
```

The harness switches kernel modules safely: the combined `thinkbook_validation.ko`
is loaded (after unloading the read-only `thinkbook_wmi_fan`) for stages that
require backend actions, and the read-only module is restored after backend
unload. Both modules are never loaded simultaneously. The backend automatically
resets manual fan state on unload, suspend, hibernate, reboot, or shutdown.

The run directory is owner-only and uses locked, durable state bound to the exact
machine, BIOS, plan, harness, collector, driver source, and module hashes. All
evidence files are fsync'd and SHA-256 hashed before referenced in state. Schema 4
runs must be fresh; schema 2/3 state cannot be migrated.

The temporary kernel backend exposes exactly 15 fixed action names with no raw
WMI methods, EC commands, arbitrary RPM values, direct `FCMO`, or command
`0x46`. Stage 09 low-target uses only the two exact composite actions with
kernel-internal deadline and automatic reset. Zero, invalid/wrapping targets,
fan faults, sensor-failure injection, and deliberate overtemperature remain
excluded.

### MBV temperature and fan-data probe

The MBV control handler's read-only subcommand `0x60` returns these EC fields:

| Selector | EC field | ACPI description |
|---:|---|---|
| 1 | `CPUT` | CPU DTS |
| 2 | `GPUT` | GPU DTS |
| 3 | `CPUS` | CPU thermistor |
| 4 | `GPUS` | GPU thermistor |
| 5 | `RTMP` | Charge thermistor in the ACPI thermal participant |
| 6 | `SBTS` | Ambient sensor |
| 7 | `MPTS` | USB 5V sensor |

Selector 8 produces no response; other invalid selectors return `0xfa`. This
mapping is different from the separate `777...` methods 11-18, which also
include `CHIS` and `SSDS`. The EC replaces negative sensor bytes with zero, or
leaves a previous filtered value after some transport failures, so zero must be
treated as unavailable rather than a real 0 C reading. CPU/GPU paths use
three-sample filtering where supported.

The temporary read-only module `thinkbook_wmi_diag.c` invoked only WMI method 1
with high byte `0xff` and WMI method 5 with subcommand `0x60`. It has no write
method and no path to subcommands `0x61`, `0x62`, or `0x64`. One live probe
returned:

```text
CPU DTS 75 C, GPU DTS 59 C, CPU thermistor 56 C, GPU thermistor 56 C,
charge thermistor 51 C, ambient 44 C, USB 5V sensor 56 C
```

The corresponding ACPI `SEN1`-`SEN8` thermal zones tracked the same integer
values, with ACPI's conversion adding 0.05 C. The diagnostic produced no new
kernel warning or ACPI error and was unloaded after the capture.

Host command `0xed` exposes an indexed 256-byte “Fan Data” table only when the
high parameter byte is `0xff`. Static analysis proves this path is read-only.
All 256 bytes returned zero on this machine, so the table is unpopulated for
this SKU and provides no usable bounds, curve data, or capabilities. It must
not be exposed as a production ABI.

### Controlled automatic cooldown

A 16-worker, 100% `stress-ng` CPU load was applied for 90 seconds in the
`performance` profile, then stopped completely. Temperature was recorded but
was not used as a stop condition. The resulting CSV has SHA-256:

```text
609bb2f25138bdafda1acae5a606c4440fc501e4137f7897234636578e1c96b7
```

The run established an automatically selected range of at least 2600-4400 RPM:

- At load start the fans were 2600/2700 RPM.
- At load termination they had reached 3800/3900 RPM.
- Firmware continued ramping after load removal and reached 4400/4400 RPM
  about 45 seconds later.
- It then stepped down to 4300, 4100/4200, 4000/4100, and eventually a long
  3500/3500 RPM plateau.
- Background CPU activity prevented a clean return to the earlier 2800 RPM
  baseline during the eight-minute cooldown window.

This delayed rise and hysteresis show that a direct-RPM experiment cannot use
instantaneous package temperature alone to determine whether automatic control
has resumed. A restoration test must observe fan response across a controlled
load-and-cool cycle.

DYTC is therefore the supported way to request firmware-managed thermal modes
on this machine.

### Bounded method-4 test

With explicit authorization, one direct setter test was performed. The probe
was hard-coded to accept only method 4 at 4400 RPM. Firmware was first allowed
to select 4400/4400 RPM automatically under load; the WMI call was then issued
once at that same target and the load was stopped immediately.

The kernel reported a successful AML return value of zero. The resulting trace
is `method4-4400-test-20260727-213334.csv`, SHA-256:

```text
f90cfcd64c3fd88a51148d3a8619179293374bb5179555c3c26be88a6c59b0cc
```

The five-second telemetry interval missed an important physical observation:
at method execution the fans audibly slowed sharply, with the lowest displayed
reading about 2100 RPM, before returning to the target. The first recorded
post-write cooldown sample was 4000/4000 RPM five seconds later. Therefore even
writing the currently selected RPM is not transition-safe.

Afterward both tachometers remained near 4400 RPM for about seven minutes while
package temperature fell into the 50-60 C range. Selecting `balanced`, which
issues DYTC reset command `0x1ff`, did not clear the target during a further
two-minute observation. A full S5 power-off also did not clear the target. The
state returned to automatic control only after physically disconnecting the
BIOS/RTC battery, which removes power from the persistent EC domain.

This demonstrates that method 4 latches a shared or otherwise coordinated
high-fan state on this BIOS, standard DYTC reset is not its automatic-mode
restoration mechanism, and ordinary shutdown is not an adequate recovery. The
temporary write-capable probe and its test harness were removed after this
result; the maintained module is read-only again.

Treat methods 4 and 6 as unsafe for general use on BIOS `LRCN52WW`. Do not
repeat them under load, do not use a lower target, and do not infer that a
same-RPM write preserves cooling during the command transition. At the time of
this test the dedicated software clear command documented below had not yet
been identified, so recovery required opening the chassis to disconnect the
BIOS/RTC battery.

### EC firmware recovery command

The exact current BIOS updater `lrcn52ww.exe` was downloaded and extracted
without execution. Its SHA-256 is:

```text
abb90e6938bb3f44ee735031b957f2c4460420f41a48a51e18d3fa9bdd21a862
```

The Insyde Flash Device Map identifies a 256 KiB `EC Firmware` region at
physical address `0xff000000`. The extracted payload is
`driver/lrcn52ww-extracted/ITE8380-ECROM-LRCN52WW.bin`, SHA-256:

```text
ff7c54fc77b11e243abddec430211b6642d0fe9f6c7549c96919df0504cf3f33
```

The image is ITE IT8380 firmware using the Andes NDS32 instruction set. Ghidra
analysis of the host-command dispatcher maps AML command `0x46` to function
`0x6d20`. For an ordinary target byte such as the tested `0x2c` (4400 / 100),
the handler:

- sets both manual-override bits `0x40` and `0x80` in EC RAM byte `0x21e`
- stores the target in both fan state bytes, `0x22e` and `0xc20`
- programs both internal fan-control channels

This proves the two WMI setters converge on a coordinated two-fan target in
this firmware, despite their separate MOF names.

A separate MBV command family contains an explicit clear operation. The ACPI
WMI GUID is:

```text
033D22A2-8254-46B8-BB7B-59C488C96A3F
```

Its MOF class is `Lfc_Mbv_Ec_Common_Cmd_Service`. WMI methods 5 and 6 both pass
the low and high bytes of their `uint32` parameter to `EC0.MBEI` with host
command `0xef`. The relevant EC subcommands are:

| Host command | Subcommand | Firmware behavior |
|---:|---:|---|
| `0xef` | `0x61` | Set fan 1 override bit and target byte |
| `0xef` | `0x62` | Set fan 2 override bit and target byte |
| `0xef` | `0x63` | Return fan 1 or fan 2 tachometer byte by selector |
| `0xef` | `0x64` | Clear both override bits and zero both target bytes |

Subcommand `0x64` reaches EC function `0x9292`, which performs:

```text
state_021e &= 0x3f
fan1_target_022e = 0
fan2_target_0c20 = 0
return 0xac
```

Therefore the semantically appropriate WMI invocation is method 6
`LfcSetMbvControlData` with parameter `0x00000064`. AML transmits
`MBEI(0xef, 0x64, 0x00)`, and successful firmware acknowledgement should be
`0xac`. Method 5 is byte-for-byte identical in AML but is named as the getter.

The dispatcher and clear routine are byte-identical in the exact-model
LRCN45WW, LRCN51WW, and LRCN52WW EC images. The clear routine has no internal
firmware callers; it is reached only through host subcommand `0x64`. This
explains why DYTC reset and S5 did not clear the manually latched state.

At this point in the reverse engineering this was a code-proven reset candidate.
The later hardware experiments live-validated it while already automatic and
after active fan 1, fan 2, combined 4600, and bounded 3000/4600 targets. It
clears override flags without programming a replacement target or PWM value.
It remains a state-changing operation whose transport can fail or block, so the
production driver must retain explicit recovery state and monitoring.

## Lenovo Windows driver analysis

The prepared Lenovo packages were extracted and inspected statically. No
Windows executable or driver was run or installed.

| Package | Version | SHA-256 |
|---|---|---|
| Intelligent Thermal Solution, `m6ln0a0f86ww1jb0.exe` | 1.4.9.3 (service 5.0.21.23) | `e51ff65fc1d4a804ecc84aae93f901f3828cfc3d336fdb20a17f057632dc6252` |
| Lenovo Energy Management, `wwe00mae40.exe` | 15.11.29.70 | `884163897dd3a8315f1984aa14862421f59e96e9ab7e11bb088124c7aa00989f` |

The ITS package installs `LNBITSSvc.exe` as the LocalSystem service `LITSSVC`
for ACPI device `IDEA2008`. Energy Management installs `AcpiVpc.sys` for
`VPC2004`. Both ACPI IDs are present in this machine's DSDT.

`LNBITSSvc.exe` opens `\\.\EnergyDrv`, the device created by `AcpiVpc.sys`, and
submits four-byte Lenovo `DYTC` commands using IOCTL `0x8310213c`. The service's
command packer uses:

```text
packed = (command & 0x1ff)
       | ((function & 0x0f) << 12)
       | ((mode & 0x0f) << 16)
       | ((on & 1) << 20)
```

The ITS cooling-boost calls decode exactly as follows:

```text
enable:  command=1, function=2, mode=0xf, on=1 -> 0x001f2001
disable: command=1, function=2, mode=0xf, on=0 -> 0x000f2001
```

This BIOS's `EC0.VPC0.DYTC` SET dispatcher does not implement function 2. Its
supported functions are 0, 4, 5, 6, 7, 8, `0x0b`, and `0x0d`; all other
functions return status `0x02` (unsupported). Consequently, the cooling-boost
code is a generic ITS feature that is unsupported by this machine's current
AML. It is not a usable high-fan mode or a restoration mechanism for the
private WMI setters.

Independent service calls confirm the decoding: Auto Quiet uses function 6,
matching the BIOS `VAQM` branch, and iEPM uses function 7, matching `VIEP`.
Neither package contains the private fan GUID, MOF class, or fan method names,
and neither was found to invoke WMI methods 4 or 6. The packages therefore
document a separate Lenovo thermal-policy path, not the missing fan-target
range or automatic-mode protocol.

No `DYTC` command was submitted while reverse-engineering these Windows
packages. The later live test used only Linux's standard platform-profile
interface and the three supported policies documented above.

## Reproducing the firmware extraction

Required package:

```bash
pkexec dnf install acpica-tools
```

Dump and extract:

```bash
pkexec acpidump -o acpi.dat
acpixtract -a acpi.dat
```

Disassemble the tables independently:

```bash
iasl -d dsdt.dat
for table in ssdt*.dat; do iasl -d "$table"; done
```

Load the signed in-tree BMOF driver and decode the WM00 schema with `bmf2mof`:

```bash
pkexec modprobe wmi_bmof
pkexec bmf2mof \
  /sys/bus/wmi/devices/05901221-D566-11D1-B2F0-00A0C9062910-22/bmof \
  wm00.mof
pkexec chown "$(id -u):$(id -g)" wm00.mof
```

The `-22` BMOF instance belongs to WM00: enumeration places its `A0` method
GUID at `-20`, its `A1` method GUID at `-21`, and its following `FE` BMOF
descriptor at `-22`.
