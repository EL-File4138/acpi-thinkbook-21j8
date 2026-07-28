#!/usr/bin/env python3

import argparse
import csv
import datetime as dt
import math
import sys
import time
from pathlib import Path

POLICY_FILES = (
    "firmware_profile_mode",
    "bios_enhanced_performance",
    "dytc_function",
    "dytc_mode",
    "dytc_mmc_enabled",
    "dytc_mmc_mode",
    "dytc_capabilities",
)
DEFAULT_EXPECTED_POLICY = (11, 1, 11, 2, 1, 2, 10737)


def read_text(path: Path) -> str:
    return path.read_text(encoding="ascii").strip()


def find_hwmon(name: str) -> Path:
    for path in Path("/sys/class/hwmon").glob("hwmon*"):
        try:
            if read_text(path / "name") == name:
                return path
        except OSError:
            continue
    raise RuntimeError(f"hwmon device {name!r} not found")


def find_coretemp_package(hwmon: Path) -> Path:
    for label_path in hwmon.glob("temp*_label"):
        if read_text(label_path).startswith("Package id"):
            return label_path.with_name(label_path.name.replace("_label", "_input"))
    raise RuntimeError("coretemp package channel not found")


_SEGMENT_DURATION_MIN = 0.5
_SEGMENT_DURATION_MAX = 3600.0
_SEGMENT_INTERVAL_MIN = 0.02
_SEGMENT_INTERVAL_MAX = 60.0
_MAX_TOTAL_DURATION = 7200.0
_MAX_SEGMENTS = 60


def parse_segments(value: str) -> list[tuple[float, float]]:
    segments = []
    total_dur = 0.0
    for item in value.split(","):
        if len(segments) >= _MAX_SEGMENTS:
            raise ValueError(f"maximum {_MAX_SEGMENTS} segments allowed")
        duration, interval = item.split(":", 1)
        duration_value = float(duration)
        interval_value = float(interval)
        if not (math.isfinite(duration_value) and math.isfinite(interval_value)):
            raise ValueError("segment duration and interval must be finite")
        if (
            duration_value < _SEGMENT_DURATION_MIN
            or duration_value > _SEGMENT_DURATION_MAX
        ):
            raise ValueError(
                f"duration must be {_SEGMENT_DURATION_MIN}-{_SEGMENT_DURATION_MAX}s"
            )
        if (
            interval_value < _SEGMENT_INTERVAL_MIN
            or interval_value > _SEGMENT_INTERVAL_MAX
        ):
            raise ValueError(
                f"interval must be {_SEGMENT_INTERVAL_MIN}-{_SEGMENT_INTERVAL_MAX}s"
            )
        total_dur += duration_value
        if total_dur > _MAX_TOTAL_DURATION:
            raise ValueError(f"total duration exceeds {_MAX_TOTAL_DURATION}s")
        segments.append((duration_value, interval_value))
    if not segments:
        raise ValueError("at least one segment required")
    return segments


def sample(
    hwmon: Path,
    package_path: Path,
    phase: str,
    sampled_at: float,
    cpu_hot_since: float | None,
    expected_profile: str,
    expected_policy: tuple[int, ...],
    minimum_fan_rpm: int,
) -> tuple[list[object], float | None]:
    fans = [int(read_text(hwmon / f"fan{index}_input")) for index in (1, 2)]
    temperatures = [
        int(read_text(hwmon / f"temp{index}_input")) for index in range(1, 8)
    ]
    package = int(read_text(package_path))
    profile = read_text(Path("/sys/firmware/acpi/platform_profile"))
    policy = [int(read_text(hwmon / name)) for name in POLICY_FILES]

    if min(fans) < minimum_fan_rpm:
        raise RuntimeError(f"fan abort threshold reached: {fans}")
    if max(temperatures[0], package) > 95000:
        if cpu_hot_since is None:
            cpu_hot_since = sampled_at
        elif sampled_at - cpu_hot_since >= 10.0:
            raise RuntimeError(
                "CPU remained above 95 C for 10 seconds: "
                f"firmware={temperatures[0]}, package={package}"
            )
    else:
        cpu_hot_since = None
    if temperatures[1] >= 85000:
        raise RuntimeError(f"GPU abort threshold reached: {temperatures[1]}")
    if profile != expected_profile:
        raise RuntimeError(f"platform profile changed to {profile!r}")
    if tuple(policy) != expected_policy:
        raise RuntimeError(f"firmware policy changed to {policy}")

    return [
        dt.datetime.now(dt.timezone.utc).isoformat(),
        f"{sampled_at:.6f}",
        phase,
        *fans,
        *temperatures,
        package,
        profile,
        *policy,
    ], cpu_hot_since


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--phase", required=True)
    parser.add_argument("--segments", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--expected-profile", default="performance")
    parser.add_argument(
        "--expected-policy",
        default=",".join(str(value) for value in DEFAULT_EXPECTED_POLICY),
    )
    parser.add_argument("--minimum-fan-rpm", type=int, default=2000)
    args = parser.parse_args()

    if not (0 <= args.minimum_fan_rpm <= 10000):
        raise ValueError("minimum fan RPM must be 0-10000")

    segments = parse_segments(args.segments)
    expected_policy = tuple(int(value) for value in args.expected_policy.split(","))
    if len(expected_policy) != len(POLICY_FILES):
        raise ValueError("expected policy must contain seven comma-separated integers")
    hwmon = find_hwmon("thinkbook_wmi")
    package_path = find_coretemp_package(find_hwmon("coretemp"))
    fieldnames = [
        "timestamp_utc",
        "monotonic_seconds",
        "phase",
        "fan1_rpm",
        "fan2_rpm",
        "cpu_dts_mc",
        "gpu_dts_mc",
        "cpu_thermistor_mc",
        "gpu_thermistor_mc",
        "charge_thermistor_mc",
        "ambient_mc",
        "usb_5v_mc",
        "cpu_package_mc",
        "platform_profile",
        *POLICY_FILES,
    ]

    write_header = not args.output.exists() or args.output.stat().st_size == 0
    cpu_hot_since = None
    with args.output.open("a", newline="", encoding="ascii") as output:
        writer = csv.writer(output)
        if write_header:
            writer.writerow(fieldnames)
            output.flush()

        try:
            for duration, interval in segments:
                deadline = time.monotonic() + duration
                while True:
                    started = time.monotonic()
                    row, cpu_hot_since = sample(
                        hwmon,
                        package_path,
                        args.phase,
                        started,
                        cpu_hot_since,
                        args.expected_profile,
                        expected_policy,
                        args.minimum_fan_rpm,
                    )
                    writer.writerow(row)
                    output.flush()
                    if started >= deadline:
                        break
                    time.sleep(max(0.0, min(interval, deadline - started)))
        except (OSError, RuntimeError, ValueError) as error:
            print(f"ABORT: {error}", file=sys.stderr)
            return 2

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
