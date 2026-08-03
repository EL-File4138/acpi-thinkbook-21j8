#!/usr/bin/env python3
"""Core state machine, authorization, backend interface (exact C protocol),
module switching, evidence, and stage implementations — schema 4.

The dispatcher snapshots, persists, dispatches once, validates the
structured result, and atomically attaches result evidence + advances
continuation in the same durable commit.

Run directories live under /var/lib/thinkbook-validation/ and are
root-owned 0700.  A machine-wide fcntl lock at
/run/lock/thinkbook-validation.lock serialises all resume processes.
"""

from __future__ import annotations

import contextlib
import csv
import datetime as dt
import fcntl
import hashlib
import io
import json
import math
import os
import platform
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import textwrap
import time
import uuid
from pathlib import Path
from typing import Any

# ── constants ──────────────────────────────────────────────────────────

PROJECT = Path(__file__).resolve().parent.parent
CORE_PATH = PROJECT / "tools" / "validation_core.py"
HARNESS_PATH = PROJECT / "tools" / "validation_harness.py"
CAPTURE_PATH = PROJECT / "tools" / "capture_auto_reset.py"
INIT_PATH = PROJECT / "tools" / "__init__.py"

PROFILE_SYSFS = Path("/sys/firmware/acpi/platform_profile")
PROFILE_CHOICES = Path("/sys/firmware/acpi/platform_profile_choices")
BACKEND_DIR = Path("/sys/kernel/thinkbook_21j8_validation")
BACKEND_MODULE = PROJECT / "thinkbook_validation.ko"
BACKEND_SOURCE = PROJECT / "thinkbook_validation.c"
READ_ONLY_MODULE_NAME = "thinkbook_wmi_fan"
VALIDATION_MODULE_NAME = "thinkbook_validation"
READ_ONLY_KO = PROJECT / "thinkbook_wmi_fan.ko"
READ_ONLY_C = PROJECT / "thinkbook_wmi_fan.c"
HW_MON_NAME = "thinkbook_wmi"
SCHEMA = 4

RUN_DIR_BASE = Path("/var/lib/thinkbook-validation")
MACHINE_LOCK_PATH = Path("/run/lock/thinkbook-validation.lock")

BACKEND_CAPABILITIES: frozenset[str] = frozenset(
    [
        "quiet_enable",
        "quiet_disable",
        "sube_disable",
        "sube_restore",
        "fan1_4600",
        "fan2_4600",
        "both_4600_12",
        "both_4600_21",
        "auto_reset",
        "lease_expire_test",
        "userspace_exit_test",
        "telemetry_fault_test",
        "driver_remove_test",
        "fan1_3000_fan2_4600_3s",
        "fan2_3000_fan1_4600_3s",
    ]
)
CAPABILITIES_DIGEST = hashlib.sha256(
    "\n".join(sorted(BACKEND_CAPABILITIES)).encode()
).hexdigest()
assert len(BACKEND_CAPABILITIES) == 15

LOW_ACTION_SEMANTICS = (
    "fan1_3000_fan2_4600_3s: companion fan2 at 4600, fan1 at 3000 for <=3s, "
    "kernel deadline auto_reset. "
    "fan2_3000_fan1_4600_3s: companion fan1 at 4600, fan2 at 3000 for <=3s, "
    "kernel deadline auto_reset. "
    "Hard 3s completion is impossible; the kernel schedules a reset attempt by deadline."
)

LIFECYCLE_AUTO_SAMPLE_MIN_RPM = 0
LIFECYCLE_RESTART_MIN_RPM = 1000

STAGE_ORDER: tuple[str, ...] = (
    "00-provenance",
    "01-baseline",
    "02-standard-profiles",
    "03-auto-quiet",
    "04-sube",
    "05-max-fans",
    "06-interactions",
    "07-lease",
    "08-lifecycle",
    "09-low-target",
)

CSV_FIELDS: tuple[str, ...] = (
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
    "firmware_profile_mode",
    "bios_enhanced_performance",
    "dytc_function",
    "dytc_mode",
    "dytc_mmc_enabled",
    "dytc_mmc_mode",
    "dytc_capabilities",
)

EXPECTED_DMI = {
    "sys_vendor": "LENOVO",
    "product_name": "21J8",
    "board_name": "LNVNB161216",
    "bios_version": "LRCN52WW",
}

EXPECTED_POLICY_PERFORMANCE: dict[str, int] = {
    "firmware_profile_mode": 11,
    "bios_enhanced_performance": 1,
    "dytc_function": 11,
    "dytc_mode": 2,
    "dytc_mmc_enabled": 1,
    "dytc_mmc_mode": 2,
    "dytc_capabilities": 10737,
}

POLICY_NAMES: tuple[str, ...] = (
    "firmware_profile_mode",
    "bios_enhanced_performance",
    "dytc_function",
    "dytc_mode",
    "dytc_mmc_enabled",
    "dytc_mmc_mode",
    "dytc_capabilities",
)

PROFILE_POLICIES: dict[str, dict[str, int]] = {
    "low-power": {
        "firmware_profile_mode": 2,
        "bios_enhanced_performance": 1,
        "dytc_function": 11,
        "dytc_mode": 3,
        "dytc_mmc_enabled": 1,
        "dytc_mmc_mode": 3,
        "dytc_capabilities": 10737,
    },
    "balanced": {
        "firmware_profile_mode": 0,
        "bios_enhanced_performance": 1,
        "dytc_function": 0,
        "dytc_mode": 15,
        "dytc_mmc_enabled": 0,
        "dytc_mmc_mode": 15,
        "dytc_capabilities": 10737,
    },
    "performance": EXPECTED_POLICY_PERFORMANCE,
}

QUIET_POLICY: dict[str, int] = {
    "firmware_profile_mode": 4,
    "bios_enhanced_performance": 1,
    "dytc_function": 6,
    "dytc_mode": 15,
    "dytc_mmc_enabled": 0,
    "dytc_mmc_mode": 15,
    "dytc_capabilities": 10737,
}

SUBE0_FCMO1_POLICY: dict[str, int] = {
    "firmware_profile_mode": 1,
    "bios_enhanced_performance": 0,
    "dytc_function": 11,
    "dytc_mode": 2,
    "dytc_mmc_enabled": 1,
    "dytc_mmc_mode": 2,
    "dytc_capabilities": 10737,
}

SUBE0_BALANCED_POLICY: dict[str, int] = {
    **PROFILE_POLICIES["balanced"],
    "bios_enhanced_performance": 0,
}

EXCLUDED: tuple[str, ...] = (
    "zero target",
    "invalid, wrapping, or out-of-range target",
    "malformed or arbitrary WMI/EC command",
    "command 0x46 or the 777 GUID setters",
    "fan disconnect or stall",
    "sensor-failure injection in hardware",
    "deliberate overtemperature or critical-trip testing",
)

LIFECYCLE_PLAN: tuple[tuple[str, str, bool], ...] = (
    ("suspend", "08-suspend", False),
    ("reboot", "08-reboot", False),
    ("s5", "08-s5", True),
)
LIFECYCLE_ONE_SHOT: frozenset[str] = frozenset({"reboot", "s5"})

# evidence contracts per stage
STAGE_EVIDENCE_CONTRACTS: dict[str, dict[str, Any]] = {
    "00-provenance": {"csv": False, "results": 0, "phases": [], "result_actions": []},
    "01-baseline": {
        "csv": True,
        "results": 0,
        "phases": ["01-baseline"],
        "min_duration": 60,
        "result_actions": [],
    },
    "02-standard-profiles": {
        "csv": True,
        "results": 0,
        "phases": ["02-low-power", "02-balanced", "02-performance"],
        "min_duration": 30,
        "result_actions": [],
    },
    "03-auto-quiet": {
        "csv": True,
        "results": 2,
        "phases": ["03-quiet", "03-balanced-restored", "03-performance-restored"],
        "min_duration": 30,
        "result_actions": ["quiet_enable", "quiet_disable"],
    },
    "04-sube": {
        "csv": True,
        "results": 2,
        "phases": ["04-sube0-perf", "04-sube1-perf"],
        "min_duration": 20,
        "result_actions": ["sube_disable", "sube_restore"],
    },
    "05-max-fans": {
        "csv": True,
        "results": 10,
        "phases": ["05-fan1", "05-fan2", "05-both12", "05-both21", "05-both12-idem"],
        "min_duration": 140,
        "result_actions": [
            "fan1_4600",
            "auto_reset",
            "fan2_4600",
            "auto_reset",
            "both_4600_12",
            "auto_reset",
            "both_4600_21",
            "auto_reset",
            "both_4600_12",
            "auto_reset",
        ],
    },
    "06-interactions": {
        "csv": True,
        "results": 6,
        "phases": [
            "06-man-balanced",
            "06-man-low-power",
            "06-man-performance",
            "06-ac-off",
            "06-ac-on",
        ],
        "min_duration": 60,
        "result_actions": [
            "both_4600_12",
            "auto_reset",
            "both_4600_12",
            "auto_reset",
            "both_4600_12",
            "auto_reset",
        ],
    },
    "07-lease": {
        "csv": True,
        "results": 4,
        "phases": [
            "07-lease_expire_test",
            "07-userspace_exit_test",
            "07-telemetry_fault_test",
            "07-driver_remove_test",
        ],
        "min_duration": 20,
        "result_actions": [
            "lease_expire_test",
            "userspace_exit_test",
            "telemetry_fault_test",
            "driver_remove_test",
        ],
    },
    "08-lifecycle": {
        "csv": True,
        "results": len(LIFECYCLE_PLAN) * 4,
        "phases": [
            f"{prefix}-{suffix}-r{rep}"
            for rep in range(2)
            for _action, prefix, _checkpoint in LIFECYCLE_PLAN
            for suffix in ("both4600", "verify")
        ],
        "min_duration": len(LIFECYCLE_PLAN) * 2 * (3 + 10),
        "result_actions": [
            action
            for _repetition in range(2)
            for _lifecycle in LIFECYCLE_PLAN
            for action in ("both_4600_12", "auto_reset")
        ],
    },
    "09-low-target": {
        "csv": True,
        "results": 2,
        "phases": ["09-comp1", "09-comp2"],
        "min_duration": 5,
        "result_actions": [
            "fan1_3000_fan2_4600_3s",
            "fan2_3000_fan1_4600_3s",
        ],
    },
}

# track machine-wide lock per process
_MACHINE_LOCK_FD: int | None = None

# fake backend for tests
_FAKE_BACKEND: dict[str, object] | None = None

# non-root test override
_ALLOW_NONROOT = False

# unsafe module state
_UNSAFE_MODULE = False

# ── helpers ────────────────────────────────────────────────────────────


def _now_iso() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat()


def _boot_id() -> str:
    return (Path("/proc/sys/kernel/random/boot_id")).read_text(encoding="ascii").strip()


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha256_path(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def _fsync_dir(path: Path) -> None:
    fd = os.open(str(path), os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _write_json_durable(path: Path, value: object) -> None:
    fd, tmpname = tempfile.mkstemp(
        dir=str(path.parent), prefix=f".{path.name}.", suffix=".tmp"
    )
    tmpp = Path(tmpname)
    try:
        os.fchmod(fd, 0o600)
        with os.fdopen(fd, "w", encoding="ascii") as out:
            json.dump(value, out, indent=2, sort_keys=True, allow_nan=False)
            out.write("\n")
            out.flush()
            os.fsync(out.fileno())
        os.replace(tmpp, path)
        _fsync_dir(path.parent)
    except BaseException:
        tmpp.unlink(missing_ok=True)
        raise


def _read_ascii(path: Path) -> str:
    return path.read_text(encoding="ascii").strip()


def _artifact_hashes() -> dict[str, str]:
    sources = (
        "README.md",
        "VALIDATION_PLAN.md",
        "thinkbook_wmi_fan.c",
        "thinkbook_wmi_fan.ko",
        "thinkbook_validation.c",
        "thinkbook_validation.ko",
        "Makefile",
        "tools/capture_auto_reset.py",
        "tools/validation_core.py",
        "tools/validation_harness.py",
        "tools/__init__.py",
    )
    result: dict[str, str] = {}
    missing: list[str] = []
    for rel in sources:
        p = PROJECT / rel
        if p.exists():
            result[rel] = _sha256_path(p)
        else:
            missing.append(rel)
    if missing:
        raise RuntimeError(f"required artifacts missing: {', '.join(missing)}")
    return result


def _manifest_digest(manifest: dict[str, object]) -> str:
    enc = json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()
    return _sha256_bytes(enc)


# ── machine-wide lock ──────────────────────────────────────────────────


@contextlib.contextmanager
def _machine_lock():
    global _MACHINE_LOCK_FD
    fd = os.open(
        str(MACHINE_LOCK_PATH),
        os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC,
        0o600,
    )
    try:
        fst = os.fstat(fd)
        if not stat.S_ISREG(fst.st_mode):
            raise RuntimeError("machine lock is not a regular file")
        if not _ALLOW_NONROOT and fst.st_uid != 0:
            try:
                os.fchown(fd, 0, -1)
            except OSError:
                raise RuntimeError("machine lock not root-owned")
        if not _ALLOW_NONROOT and (fst.st_mode & 0o077):
            raise RuntimeError("machine lock permissions too open")
        fcntl.flock(fd, fcntl.LOCK_EX)
        _MACHINE_LOCK_FD = fd
        yield
    finally:
        fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)
        _MACHINE_LOCK_FD = None


# ── run directory ──────────────────────────────────────────────────────


def _resolve_run_dir(run_dir: Path) -> Path:
    resolved = run_dir.resolve()
    try:
        resolved.relative_to(RUN_DIR_BASE.resolve())
    except ValueError:
        raise RuntimeError(f"run directory must be under {RUN_DIR_BASE}")
    return resolved


def _validate_run_dir_owner(run_dir: Path, require_root: bool = True) -> None:
    st = run_dir.lstat()
    if not run_dir.is_dir() or run_dir.is_symlink():
        raise RuntimeError("run directory must be a real directory")
    if require_root and not _ALLOW_NONROOT and st.st_uid != 0:
        raise RuntimeError("run directory must be root-owned (uid 0)")
    if st.st_mode & 0o077:
        raise RuntimeError("run directory permissions must be 0700")


@contextlib.contextmanager
def locked_run(run_dir: Path):
    _validate_run_dir_owner(run_dir, require_root=True)
    lock_path = run_dir / ".lock"
    flags = os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC
    fd = os.open(str(lock_path), flags, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


# ── machine queries ────────────────────────────────────────────────────


def _find_hwmon(name: str) -> Path:
    for cand in Path("/sys/class/hwmon").glob("hwmon*"):
        try:
            if _read_ascii(cand / "name") == name:
                return cand
        except OSError:
            continue
    raise RuntimeError(f"hwmon {name!r} unavailable")


def _policy_snapshot(hwmon: Path) -> dict[str, int]:
    return {name: int(_read_ascii(hwmon / name)) for name in POLICY_NAMES}


def _dmi_snapshot() -> dict[str, str]:
    root = Path("/sys/class/dmi/id")
    return {name: _read_ascii(root / name) for name in EXPECTED_DMI}


def _machine_snapshot() -> dict[str, object]:
    hwmon = _find_hwmon(HW_MON_NAME)
    return {
        "captured_at_utc": _now_iso(),
        "boot_id": _boot_id(),
        "kernel": platform.release(),
        "dmi": _dmi_snapshot(),
        "platform_profile": _read_ascii(PROFILE_SYSFS),
        "platform_profile_choices": _read_ascii(PROFILE_CHOICES).split(),
        "policy": _policy_snapshot(hwmon),
        "fans_rpm": {
            "fan1": int(_read_ascii(hwmon / "fan1_input")),
            "fan2": int(_read_ascii(hwmon / "fan2_input")),
        },
    }


def _verify_dmi_bios(snap: dict[str, object]) -> None:
    if snap["dmi"] != EXPECTED_DMI:
        raise RuntimeError("DMI/BIOS mismatch")
    if set(snap["platform_profile_choices"]) != {
        "low-power",
        "balanced",
        "performance",
    }:
        raise RuntimeError("unexpected profile choices")


# ── privileged helpers ─────────────────────────────────────────────────


def _run_cmd(
    cmd: list[str], *, input_text: str | None = None, timeout: int = 120
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        input=input_text,
        text=True,
        capture_output=True,
        timeout=timeout,
        check=False,
    )


def _run_priv(
    cmd: list[str], *, input_text: str | None = None, timeout: int = 120
) -> subprocess.CompletedProcess[str]:
    c = _run_cmd(["pkexec", *cmd], input_text=input_text, timeout=timeout)
    if c.returncode != 0:
        raise RuntimeError(
            f"privileged command failed: {c.stderr.strip() or c.stdout.strip()}"
        )
    return c


def _priv_read(path: Path) -> str:
    return _run_priv(["/usr/bin/cat", str(path)]).stdout.strip()


def _priv_write(path: Path, value: str) -> None:
    _run_priv(["/usr/bin/tee", str(path)], input_text=f"{value}\n")


def _module_loaded(name: str) -> bool:
    return Path(f"/sys/module/{name}").is_dir()


def _module_file_hash(ko_path: Path) -> str:
    return _sha256_path(ko_path)


def _profile_write(profile: str) -> None:
    if profile not in PROFILE_POLICIES:
        raise RuntimeError("profile outside reviewed set")
    _priv_write(PROFILE_SYSFS, profile)


def _profile_read() -> str:
    return _read_ascii(PROFILE_SYSFS)


# ── fake backend for tests ─────────────────────────────────────────────


def _set_fake_backend(state: dict[str, object] | None) -> None:
    global _FAKE_BACKEND
    _FAKE_BACKEND = state


# ── backend interface (exact C protocol) ───────────────────────────────


def _backend_available() -> bool:
    if _FAKE_BACKEND is not None:
        return bool(_FAKE_BACKEND.get("_module_loaded", False))
    return _module_loaded(VALIDATION_MODULE_NAME)


def _backend_capabilities() -> frozenset[str]:
    if _FAKE_BACKEND is not None:
        return frozenset(_FAKE_BACKEND.get("capabilities", []))
    return frozenset(_priv_read(BACKEND_DIR / "capabilities").splitlines())


def _backend_status() -> dict[str, object]:
    """Returns status matching exact C protocol fields."""
    if _FAKE_BACKEND is not None:
        return dict(_FAKE_BACKEND.get("status", {}))  # type: ignore[arg-type]
    raw = _priv_read(BACKEND_DIR / "status")
    status = json.loads(raw)
    for f in (
        "version",
        "generation",
        "sequence",
        "mode",
        "ready",
        "action_pending",
        "manual_active",
        "possibly_manual",
        "lease_armed",
        "low_lease_armed",
        "action",
        "telemetry_valid",
        "fans",
        "temps",
        "policy",
    ):
        if f not in status:
            raise RuntimeError(f"backend status missing field {f}")
    return status


def _backend_action_raw(action: str) -> dict[str, object]:
    """Write action, return structured result (exact C protocol).

    Every accepted action increments generation AND sequence by exactly 1.
    """
    if _FAKE_BACKEND is not None:
        gen = int(_FAKE_BACKEND.get("generation", 1))
        seq = int(_FAKE_BACKEND.get("sequence", 0)) + 1
        _FAKE_BACKEND["generation"] = gen
        _FAKE_BACKEND["sequence"] = seq
        _FAKE_BACKEND["status"]["generation"] = gen
        _FAKE_BACKEND["status"]["sequence"] = seq
        _FAKE_BACKEND["status"]["mode"] = "idle"
        _FAKE_BACKEND["status"]["action_pending"] = False
        _FAKE_BACKEND["status"]["manual_active"] = False
        _FAKE_BACKEND["status"]["possibly_manual"] = False
        errno = _FAKE_BACKEND.get("_errno", 0)
        result = {
            "version": "1.0",
            "generation": gen,
            "sequence": seq,
            "action": action,
            "errno": errno,
            "ack": _FAKE_BACKEND.get("_ack", 0xAC),
            "recovery_state": _FAKE_BACKEND.get("_recovery", "none"),
            "recovery_errno": 0,
            "recovery_ack": 0xAC
            if _FAKE_BACKEND.get("_recovery", "none") != "none"
            else 0,
            "simulated": _FAKE_BACKEND.get("_simulated", False),
            "deadline_kind": _FAKE_BACKEND.get("_deadline_kind", "none"),
            "deadline_armed_ns": _FAKE_BACKEND.get("_deadline_armed_ns", 0),
            "reset_queued_ns": _FAKE_BACKEND.get("_reset_queued_ns", 0),
            "reset_call_start_ns": _FAKE_BACKEND.get("_reset_call_start_ns", 0),
            "reset_complete_ns": _FAKE_BACKEND.get("_reset_complete_ns", 0),
            "timestamps": {},
            "telemetry": {},
            "final_mode": "idle",
            "final_manual_active": False,
            "final_possibly_manual": False,
            "lease_armed": _FAKE_BACKEND.get("status", {}).get("lease_armed", False),
            "low_lease_armed": _FAKE_BACKEND.get("status", {}).get(
                "low_lease_armed", False
            ),
            "telemetry_valid": _FAKE_BACKEND.get("status", {}).get(
                "telemetry_valid", True
            ),
            "pre": {},
            "post": {},
        }
        _FAKE_BACKEND["_last_result"] = result
        return result

    _priv_write(BACKEND_DIR / "action", action)
    raw = _priv_read(BACKEND_DIR / "result")
    result = json.loads(raw)
    if result.get("action") != action:
        raise RuntimeError(
            f"backend result action mismatch: {result.get('action')} != {action}"
        )
    return result


def _backend_wait_idle(timeout_s: float = 15.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        st = _backend_status()
        if st.get("mode") == "idle" and not st.get("action_pending"):
            return
        time.sleep(0.3)
    raise RuntimeError("backend did not return to idle")


# ── unified dispatch ───────────────────────────────────────────────────


AUTO_RESET_ACK_ACTIONS: frozenset[str] = frozenset(
    [
        "fan1_4600",
        "fan2_4600",
        "both_4600_12",
        "both_4600_21",
        "auto_reset",
        "lease_expire_test",
        "userspace_exit_test",
        "telemetry_fault_test",
        "driver_remove_test",
        "fan1_3000_fan2_4600_3s",
        "fan2_3000_fan1_4600_3s",
    ]
)

MANUAL_PRECONDITION_ACTIONS = BACKEND_CAPABILITIES - {
    "auto_reset",
    "quiet_enable",
    "quiet_disable",
    "sube_disable",
    "sube_restore",
}
MANUAL_READY_MAX_RPM = 3900
MANUAL_READY_STABLE_SAMPLES = 5


def _validate_backend_result(
    action: str,
    pre_gen: object,
    expected_seq: int,
    result: dict[str, object],
) -> None:
    for f in (
        "version",
        "generation",
        "sequence",
        "action",
        "errno",
        "ack",
        "recovery_state",
        "recovery_errno",
        "recovery_ack",
        "simulated",
        "deadline_kind",
        "deadline_armed_ns",
        "reset_queued_ns",
        "reset_call_start_ns",
        "reset_complete_ns",
        "final_mode",
        "final_manual_active",
        "final_possibly_manual",
        "lease_armed",
        "low_lease_armed",
        "telemetry_valid",
        "pre",
        "post",
    ):
        if f not in result:
            raise RuntimeError(f"result missing field {f}")
    if result["version"] != "1.0":
        raise RuntimeError(f"result version {result['version']} != 1.0")
    if int(result["generation"]) != int(str(pre_gen)):
        raise RuntimeError(f"result generation {result['generation']} != pre {pre_gen}")
    if int(result["sequence"]) != expected_seq:
        raise RuntimeError(
            f"result sequence {result['sequence']} != expected {expected_seq}"
        )
    if int(result["errno"]) != 0:
        raise RuntimeError(f"action {action} errno={result['errno']}: {result}")
    if (
        action in AUTO_RESET_ACK_ACTIONS
        and result.get("ack") is not None
        and int(result["ack"]) != 0xAC
    ):
        raise RuntimeError(f"ack {result['ack']} != 0xAC for {action}")
    is_auto_reset = action == "auto_reset"
    need_recovery_ack = bool(result.get("recovery_state", "none") != "none")
    if need_recovery_ack and int(result.get("recovery_ack", 0)) != 0xAC:
        raise RuntimeError(
            f"recovery_ack {result['recovery_ack']} != 0xAC for {action}"
        )
    if need_recovery_ack and int(result.get("recovery_errno", -1)) != 0:
        raise RuntimeError(
            f"recovery_errno non-zero for {action}: {result['recovery_errno']}"
        )
    if need_recovery_ack and result.get("final_mode") != "idle":
        raise RuntimeError(f"recovery result final_mode {result['final_mode']} != idle")
    if need_recovery_ack and result.get("final_manual_active"):
        raise RuntimeError(f"recovery result final_manual_active true for {action}")
    if (is_auto_reset or action.endswith("_test")) and result.get("simulated"):
        if int(result.get("ack", 0)) != 0xAC:
            raise RuntimeError(f"simulated action ack {result['ack']} != 0xAC")
        if need_recovery_ack and int(result.get("recovery_ack", 0)) != 0xAC:
            raise RuntimeError(
                f"simulated action recovery_ack {result['recovery_ack']} != 0xAC"
            )


def _dispatch_backend_action(
    run_dir: Path,
    state: dict[str, object],
    action: str,
) -> dict[str, object]:
    """Unified dispatcher: snapshot intent, dispatch once, validate result,
    atomically attach result evidence + advance cursor + clear operation."""
    if state.get("operation", {}).get("phase") == "completed":
        raise RuntimeError("re-dispatch attempted on already-completed operation")
    if not _backend_available():
        raise RuntimeError("backend not loaded")
    if _FAKE_BACKEND is None and action in MANUAL_PRECONDITION_ACTIONS:
        _wait_manual_action_ready()
    caps = _backend_capabilities()
    if action not in caps:
        raise RuntimeError(f"action {action!r} not in capabilities")
    st = _backend_status()
    if not st.get("ready", True) or (
        st.get("action_pending") and action not in ("auto_reset",)
    ):
        raise RuntimeError("backend not ready for action")

    pre_gen = int(st.get("generation", 1))
    pre_seq = int(st.get("sequence", 0))
    expected_seq = pre_seq + 1

    cursor = state.get("cursor", {})
    backend_hash = _backend_module_hash()
    op_id = _record_operation(
        state, cursor, action, pre_gen, expected_seq, backend_hash
    )
    _save_state(run_dir, state)

    result = _backend_action_raw(action)
    _validate_backend_result(action, pre_gen, expected_seq, result)

    res_path = run_dir / f"result-{op_id}.json"
    _write_json_durable(res_path, result)

    ctx = state.setdefault("stage_context", {})
    ctx.setdefault("backend_results", []).append(res_path.name)  # type: ignore[attr-defined]

    stage_id = cursor.get("stage", "")
    cur_step = cursor.get("step", 0)
    cur_rep = cursor.get("repetition", 0)
    _set_cursor(state, stage_id, cur_step + 1, cur_rep)
    state.pop("operation", None)
    _save_state(run_dir, state)
    return result


# ── ambiguous dispatch reconciliation ──────────────────────────────────


def _reconcile_ambiguous_dispatch(run_dir: Path, state: dict[str, object]) -> None:
    op = state.get("operation", {})
    if not op or op.get("phase") != "dispatch_intent":
        return
    action_name = op.get("action_name", "")
    expected_gen = int(op.get("expected_generation", 0))
    expected_seq = int(op.get("expected_sequence", -1))
    expected_backend_hash = op.get("backend_module_hash", "")

    if not _backend_available():
        raise RuntimeError("ambiguous dispatch with backend absent")

    cur_hash = _backend_module_hash()
    if expected_backend_hash and cur_hash and cur_hash != expected_backend_hash:
        _UNSAFE_MODULE = True
        state["overall"] = "unsafe"
        state["operation"]["phase"] = "failed"
        _save_state(run_dir, state)
        raise RuntimeError("ambiguous dispatch — backend module hash changed")

    st = _backend_status()
    cur_gen = int(st.get("generation", 0))
    cur_seq = int(st.get("sequence", 0))

    op_id = op.get("operation_id", "")
    cursor = state.get("cursor", {})

    if cur_gen == expected_gen and cur_seq == expected_seq:
        res_path = run_dir / f"result-{op_id}.json"
        result_exists = res_path.exists()
        if result_exists:
            result = json.loads(res_path.read_text(encoding="ascii"))
            try:
                _validate_backend_result(
                    action_name, expected_gen, expected_seq, result
                )
            except RuntimeError:
                state["overall"] = "unsafe"
                state["operation"]["phase"] = "failed"
                _save_state(run_dir, state)
                raise RuntimeError("persisted result does not match — marking unsafe")
        else:
            current_result = _backend_action_raw(action_name)
            _validate_backend_result(
                action_name, expected_gen, expected_seq, current_result
            )
            _write_json_durable(res_path, current_result)
            result = current_result
        ctx = state.setdefault("stage_context", {})
        ctx.setdefault("backend_results", []).append(res_path.name)  # type: ignore[attr-defined]
        stage_id = cursor.get("stage", "")
        cur_step = cursor.get("step", 0)
        cur_rep = cursor.get("repetition", 0)
        _set_cursor(state, stage_id, cur_step + 1, cur_rep)
        state.pop("operation", None)
        _save_state(run_dir, state)
        return

    if cur_gen == expected_gen and cur_seq == expected_seq - 1:
        state.pop("operation", None)
        _save_state(run_dir, state)
        return

    try:
        _backend_action_raw("auto_reset")
        _backend_wait_idle()
    except (OSError, RuntimeError) as e:
        _UNSAFE_MODULE = True
        state["overall"] = "unsafe"
        state["operation"]["phase"] = "failed"
        _save_state(run_dir, state)
        raise RuntimeError(
            f"ambiguous dispatch reset failed, run marked unsafe: {e}"
        ) from e
    state["overall"] = "unsafe"
    state["operation"]["phase"] = "failed"
    _save_state(run_dir, state)
    raise RuntimeError("ambiguous dispatch — run marked unsafe")


# ── module switching ───────────────────────────────────────────────────


_WMI_GUID_BINDINGS: frozenset[str] = frozenset(
    {
        "777B54E3-DDDC-4B2C-8B88-68A26A8835D0",
        "033D22A2-8254-46B8-BB7B-59C488C96A3F",
    }
)


def _wmi_guid_modules(
    devices_root: Path = Path("/sys/bus/wmi/devices"),
    module_root: Path = Path("/sys/module"),
) -> dict[str, list[str | None]]:
    bindings: dict[str, list[str | None]] = {guid: [] for guid in _WMI_GUID_BINDINGS}
    if not devices_root.exists():
        return bindings

    for guid_dir in devices_root.iterdir():
        if not guid_dir.is_dir():
            continue
        device_name = guid_dir.name.upper()
        guid = next(
            (
                candidate
                for candidate in _WMI_GUID_BINDINGS
                if device_name.startswith(f"{candidate}-")
                and device_name[len(candidate) + 1 :].isdigit()
            ),
            None,
        )
        if guid is None:
            continue
        driver_link = guid_dir / "driver"
        if not driver_link.is_symlink():
            bindings[guid].append(None)
            continue
        module_link = guid_dir / "driver" / "module"
        if not module_link.is_symlink():
            bindings[guid].append("<invalid-module-link>")
            continue
        try:
            resolved_module = module_link.resolve(strict=True)
            resolved_root = module_root.resolve(strict=True)
        except OSError:
            bindings[guid].append("<invalid-module-link>")
            continue
        if not resolved_module.is_dir() or resolved_module.parent != resolved_root:
            bindings[guid].append("<invalid-module-link>")
            continue
        bindings[guid].append(resolved_module.name)
    return bindings


def _verify_wmi_binding() -> None:
    bindings = _wmi_guid_modules()
    for guid, owners in bindings.items():
        if not owners:
            raise RuntimeError(f"WMI GUID {guid} is absent")
        if any(owner != VALIDATION_MODULE_NAME for owner in owners):
            shown = ", ".join("unbound" if owner is None else owner for owner in owners)
            raise RuntimeError(
                f"WMI GUID {guid} bound to {shown}, expected {VALIDATION_MODULE_NAME}"
            )


def _verify_wmi_preload_bindings() -> None:
    for guid, owners in _wmi_guid_modules().items():
        if not owners:
            raise RuntimeError(f"WMI GUID {guid} is absent")
        unexpected = [
            owner for owner in owners if owner not in (None, READ_ONLY_MODULE_NAME)
        ]
        if unexpected:
            raise RuntimeError(
                f"WMI GUID {guid} has unexpected owner(s): {', '.join(unexpected)}"
            )


def _module_signed(ko_path: Path) -> bool:
    try:
        out = subprocess.check_output(
            ["/usr/sbin/modinfo", "-F", "signer", str(ko_path)],
            text=True,
            stderr=subprocess.DEVNULL,
        )
        return bool(out.strip())
    except (OSError, subprocess.CalledProcessError):
        return False


def _ensure_backend_loaded(manifest_backend_hash: str | None = None) -> None:
    """Load validation backend.

    Verifies both audited GUID bindings, signed module artifacts, exclusive
    ownership, hash/build identity, exact capabilities, and safe status.
    """
    if _backend_available():
        _verify_wmi_binding()
        # verify already-loaded backend
        loaded_hash = (
            _module_file_hash(BACKEND_MODULE) if BACKEND_MODULE.exists() else ""
        )
        if manifest_backend_hash and loaded_hash != manifest_backend_hash:
            raise RuntimeError("already-loaded backend hash mismatch")
        caps = _backend_capabilities()
        if caps != BACKEND_CAPABILITIES:
            raise RuntimeError("loaded backend capabilities mismatch")
        st = _backend_status()
        if st.get("manual_active") or st.get("mode") not in ("idle",):
            raise RuntimeError("already-loaded backend not in safe idle state")
        return

    # Unrelated WMI drivers are expected on this platform. Only the two audited
    # GUIDs participate in ownership checks.
    _verify_wmi_preload_bindings()

    # verify artifacts exist and signed
    if not BACKEND_MODULE.exists() or not BACKEND_SOURCE.exists():
        raise RuntimeError("backend module/source artifacts missing")
    if not READ_ONLY_KO.exists():
        raise RuntimeError("read-only module artifact missing")
    if not _module_signed(BACKEND_MODULE):
        raise RuntimeError("backend module is not signed")
    if not _module_signed(READ_ONLY_KO):
        raise RuntimeError("read-only module is not signed")

    # unload read-only
    if _module_loaded(READ_ONLY_MODULE_NAME):
        _run_priv(["/usr/sbin/rmmod", READ_ONLY_MODULE_NAME])
        time.sleep(0.3)
    if _module_loaded(READ_ONLY_MODULE_NAME):
        raise RuntimeError("read-only module could not be unloaded")

    # load backend
    _run_priv(["/usr/sbin/insmod", str(BACKEND_MODULE)])
    time.sleep(1.0)
    if not _backend_available():
        raise RuntimeError("validation backend did not load")
    _verify_wmi_binding()

    # verify hash
    if manifest_backend_hash and BACKEND_MODULE.exists():
        loaded_hash = _module_file_hash(BACKEND_MODULE)
        if loaded_hash != manifest_backend_hash:
            raise RuntimeError("backend module hash does not match manifest")

    # verify capabilities + status
    caps = _backend_capabilities()
    if caps != BACKEND_CAPABILITIES:
        raise RuntimeError(f"backend capabilities mismatch: {len(caps)} != 15")
    st = _backend_status()
    if st.get("manual_active") or st.get("mode", "idle") not in ("idle",):
        raise RuntimeError("backend not in safe idle state after load")


def _ensure_backend_unloaded() -> None:
    """Safely unload backend: auto_reset, verify idle, rmmod, restore read-only.
    On unsafe state leaves backend loaded for inspection."""
    global _UNSAFE_MODULE
    if not _backend_available():
        if not _module_loaded(READ_ONLY_MODULE_NAME) and READ_ONLY_KO.exists():
            _run_priv(["/usr/sbin/insmod", str(READ_ONLY_KO)])
            time.sleep(0.5)
        return
    try:
        if (BACKEND_DIR / "action").exists():
            _backend_action_raw("auto_reset")
            _backend_wait_idle()
        st = _backend_status()
        if st.get("manual_active") or st.get("mode") != "idle":
            _UNSAFE_MODULE = True
            return  # leave backend loaded on unsafe
    except (OSError, RuntimeError):
        _UNSAFE_MODULE = True
        return  # leave backend loaded on unsafe
    if _UNSAFE_MODULE:
        return  # leave backend loaded on unsafe
    try:
        _run_priv(["/usr/sbin/rmmod", VALIDATION_MODULE_NAME])
        time.sleep(0.5)
    except RuntimeError:
        _UNSAFE_MODULE = True
        return
    if _backend_available():
        _UNSAFE_MODULE = True
        return
    if not _module_loaded(READ_ONLY_MODULE_NAME) and READ_ONLY_KO.exists():
        _run_priv(["/usr/sbin/insmod", str(READ_ONLY_KO)])
        time.sleep(0.5)


def _recovery_restore_machine(
    run_dir: Path | None = None, state: dict[str, object] | None = None
) -> None:
    errors: list[str] = []
    try:
        if _backend_available():
            try:
                _backend_action_raw("auto_reset")
                _backend_wait_idle()
            except (OSError, RuntimeError) as e:
                errors.append(f"auto_reset: {e}")
                global _UNSAFE_MODULE
                _UNSAFE_MODULE = True
            try:
                _ensure_backend_unloaded()
            except (OSError, RuntimeError) as e:
                errors.append(f"unload: {e}")
                _UNSAFE_MODULE = True
        else:
            if not _module_loaded(READ_ONLY_MODULE_NAME) and READ_ONLY_KO.exists():
                _run_priv(["/usr/sbin/insmod", str(READ_ONLY_KO)])
    except (OSError, RuntimeError) as e:
        errors.append(f"recovery: {e}")
    try:
        if _profile_read() != "performance":
            _profile_write("performance")
    except (OSError, RuntimeError) as e:
        errors.append(f"profile: {e}")
    if errors:
        if (
            run_dir
            and state is not None
            and state.get("overall") not in ("unsafe", "passed", "waiting_operator")
        ):
            state["overall"] = "unsafe"
            _save_state(run_dir, state)
        raise RuntimeError("recovery incomplete: " + "; ".join(errors))


# ── telemetry capture ──────────────────────────────────────────────────


def _capture_csv(
    output: Path,
    phase: str,
    seconds: int,
    profile: str,
    policy: dict[str, int],
    minimum_fan_rpm: int = 1000,
) -> None:
    pcsv = ",".join(str(policy[name]) for name in POLICY_NAMES)
    c = _run_cmd(
        [
            sys.executable,
            str(CAPTURE_PATH),
            "--phase",
            phase,
            "--segments",
            f"{seconds}:1",
            "--output",
            str(output),
            "--expected-profile",
            profile,
            "--expected-policy",
            pcsv,
            "--minimum-fan-rpm",
            str(minimum_fan_rpm),
        ],
        timeout=seconds + 60,
    )
    if c.returncode != 0:
        raise RuntimeError(f"telemetry failed: {c.stderr.strip() or c.stdout.strip()}")


def _capture_csv_background(
    output: Path,
    phase: str,
    profile: str,
    policy: dict[str, int],
    interval: float = 0.1,
) -> subprocess.Popen[str]:
    pcsv = ",".join(str(policy[name]) for name in POLICY_NAMES)
    return subprocess.Popen(
        [
            sys.executable,
            str(CAPTURE_PATH),
            "--phase",
            phase,
            "--segments",
            f"300:{interval}",
            "--output",
            str(output),
            "--expected-profile",
            profile,
            "--expected-policy",
            pcsv,
            "--minimum-fan-rpm",
            "2000",
        ],
        stdin=subprocess.DEVNULL,
        text=True,
    )


def _wait_policy(profile: str, policy: dict[str, int], timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        hwmon = _find_hwmon(HW_MON_NAME)
        if _profile_read() == profile and _policy_snapshot(hwmon) == policy:
            return
        time.sleep(0.15)
    raise RuntimeError("policy did not converge")


def _wait_lifecycle_backend_idle(timeout: float = 30.0) -> None:
    """Wait for the WMI backend to finish resume and report automatic mode."""
    deadline = time.monotonic() + timeout
    last_error = "backend unavailable"
    while time.monotonic() < deadline:
        try:
            if not _backend_available():
                last_error = "backend unavailable"
            else:
                status = _backend_status()
                mode = status.get("mode")
                if mode == "unrecovered":
                    raise RuntimeError(
                        "backend reported unrecovered after lifecycle event"
                    )
                if (
                    status.get("ready") is True
                    and mode == "idle"
                    and status.get("action_pending") is False
                    and status.get("manual_active") is False
                    and status.get("possibly_manual") is False
                    and status.get("lease_armed") is False
                    and status.get("low_lease_armed") is False
                ):
                    return
                last_error = f"backend not idle: mode={mode!r}"
        except RuntimeError as exc:
            if "unrecovered" in str(exc):
                raise
            last_error = str(exc)
        except (OSError, ValueError) as exc:
            last_error = str(exc)
        time.sleep(0.25)
    raise RuntimeError(f"lifecycle backend did not become ready and idle: {last_error}")


def _wait_manual_action_ready(timeout: float = 90.0) -> None:
    deadline = time.monotonic() + timeout
    stable_samples = 0
    while time.monotonic() < deadline:
        try:
            hwmon = _find_hwmon(HW_MON_NAME)
            fans = [int(_read_ascii(hwmon / f"fan{i}_input")) for i in (1, 2)]
            cpu = int(_read_ascii(hwmon / "temp1_input"))
            gpu = int(_read_ascii(hwmon / "temp2_input"))
            if (
                _profile_read() == "performance"
                and _policy_snapshot(hwmon) == EXPECTED_POLICY_PERFORMANCE
                and all(2000 <= fan <= MANUAL_READY_MAX_RPM for fan in fans)
                and cpu <= 85000
                and gpu <= 75000
            ):
                stable_samples += 1
                if stable_samples >= MANUAL_READY_STABLE_SAMPLES:
                    return
            else:
                stable_samples = 0
        except (OSError, RuntimeError, ValueError):
            stable_samples = 0
        time.sleep(0.2)
    raise RuntimeError("manual action preconditions did not converge")


def _restore_performance() -> None:
    hwmon = _find_hwmon(HW_MON_NAME)
    if (
        _profile_read() != "performance"
        or _policy_snapshot(hwmon) != EXPECTED_POLICY_PERFORMANCE
    ):
        _profile_write("performance")
        _wait_policy("performance", EXPECTED_POLICY_PERFORMANCE)


# ── AC detection ───────────────────────────────────────────────────────


def _ac_online_path() -> Path:
    for p in Path("/sys/class/power_supply").glob("AC*"):
        if (p / "online").exists():
            return p / "online"
    for p in Path("/sys/class/power_supply").glob("ADP*"):
        if (p / "online").exists():
            return p / "online"
    raise RuntimeError("AC power supply not found")


def _ac_online() -> bool:
    return _read_ascii(_ac_online_path()) == "1"


def _wait_ac_state(online: bool, timeout: float = 120.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if _ac_online() == online:
            return
        time.sleep(0.5)
    raise RuntimeError(f"AC did not reach online={online}")


# ── state file operations ──────────────────────────────────────────────


def _save_state(run_dir: Path, state: dict[str, object]) -> None:
    state["revision"] = int(state["revision"]) + 1
    state["updated_at_utc"] = _now_iso()
    _write_json_durable(run_dir / "state.json", state)


def _save_authorization(run_dir: Path, auth: dict[str, object]) -> None:
    _write_json_durable(run_dir / "authorization.json", auth)


# ── full state validation ──────────────────────────────────────────────

ALLOWED_OVERALL = frozenset(
    {
        "awaiting_authorization",
        "running",
        "waiting_operator",
        "recovering",
        "failed",
        "unsafe",
        "passed",
        "resume_on_boot",
    }
)
ALLOWED_STAGE_STATUS = frozenset({"pending", "running", "passed", "failed"})


def _validate_state_fully(run_dir: Path, state: dict[str, object]) -> None:
    overall = state.get("overall", "")
    if overall not in ALLOWED_OVERALL:
        raise RuntimeError(f"invalid overall state: {overall!r}")

    stages = state.get("stages", {})
    cursor = state.get("cursor", {})
    passed_ids: list[str] = []
    found_non_passed = False

    for sid in STAGE_ORDER:
        rec = stages.get(sid, {})
        sts = rec.get("status", "?")
        if sts not in ALLOWED_STAGE_STATUS:
            raise RuntimeError(f"stage {sid} invalid status: {sts!r}")
        if sts == "passed":
            if found_non_passed:
                raise RuntimeError(f"passed stage {sid} after non-passed")
            passed_ids.append(sid)
        else:
            found_non_passed = True

    if cursor:
        cs = cursor.get("stage")
        if not cs or cs not in STAGE_ORDER:
            raise RuntimeError(f"cursor stage invalid: {cs!r}")
        if cs in passed_ids:
            raise RuntimeError(f"cursor stage {cs} already passed")
        step = cursor.get("step", 0)
        rep = cursor.get("repetition", 0)
        if not isinstance(step, int) or step < 0 or not isinstance(rep, int) or rep < 0:
            raise RuntimeError("cursor step/repetition invalid")
        expected_next = STAGE_ORDER[len(passed_ids)]
        if cs != expected_next:
            raise RuntimeError(f"cursor {cs} != expected {expected_next}")
    elif len(passed_ids) != len(STAGE_ORDER):
        raise RuntimeError("empty cursor but not all passed")

    if overall == "passed" and len(passed_ids) != len(STAGE_ORDER):
        raise RuntimeError("overall=passed but not all stages passed")
    if overall == "running" and len(passed_ids) == len(STAGE_ORDER):
        raise RuntimeError("overall=running but all stages passed")
    if overall == "waiting_operator" and not state.get("checkpoint"):
        raise RuntimeError("waiting_operator without checkpoint")

    # evidence contracts
    for sid in passed_ids:
        rec = stages[sid]
        ev_list = rec.get("evidence", [])
        STAGE_EVIDENCE_CONTRACTS.get(sid, {})
        if not ev_list:
            raise RuntimeError(f"stage {sid} has no evidence")
        # rehash every evidence file
        for ev in ev_list:
            if isinstance(ev, dict) and "path" in ev:
                p = run_dir / ev["path"]
                if not p.exists() or not stat.S_ISREG(p.lstat().st_mode):
                    raise RuntimeError(f"evidence missing or not regular: {ev['path']}")
                if _sha256_path(p) != ev.get("sha256"):
                    raise RuntimeError(f"evidence hash mismatch: {ev['path']}")

    # inflight/operation consistency
    op = state.get("operation", {})
    if op.get("phase") == "dispatch_intent" and not op.get("action_name"):
        raise RuntimeError("dispatch_intent without action_name")


# ── evidence ───────────────────────────────────────────────────────────


def _evidence_descriptor(path: Path) -> int:
    try:
        fd = os.open(str(path), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as exc:
        raise RuntimeError(f"cannot open evidence: {exc}") from exc
    fst = os.fstat(fd)
    if not stat.S_ISREG(fst.st_mode):
        os.close(fd)
        raise RuntimeError("evidence must be a regular file")
    return fd


def _make_evidence(path: Path, **meta: object) -> dict[str, object]:
    fd = _evidence_descriptor(path)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
    return {"path": path.name, "sha256": _sha256_path(path), **meta}


# ── CSV validation ─────────────────────────────────────────────────────


def _read_csv_snapshot(path: Path) -> tuple[bytes, list[dict[str, str]]]:
    fd = _evidence_descriptor(path)
    try:
        os.fsync(fd)
        with os.fdopen(fd, "rb", closefd=False) as src:
            data = src.read()
    finally:
        os.close(fd)
    try:
        text = data.decode("ascii")
    except UnicodeDecodeError as exc:
        raise RuntimeError("CSV is not ASCII") from exc
    reader = csv.DictReader(io.StringIO(text, newline=""))
    if tuple(reader.fieldnames or ()) != CSV_FIELDS:
        raise RuntimeError("CSV schema invalid")
    return data, list(reader)


def _validate_phase_csv(
    path: Path,
    required_phases: dict[str, tuple[str, dict[str, int], int]],
    *,
    snapshot: tuple[bytes, list[dict[str, str]]] | None = None,
) -> dict[str, object]:
    data, rows = snapshot if snapshot is not None else _read_csv_snapshot(path)
    if not rows:
        raise RuntimeError("CSV empty")
    hot_since: float | None = None
    prev_ts = -math.inf
    current_phase: str | None = None
    completed_phases: set[str] = set()
    max_gap = 0.0
    counts: dict[str, int] = {ph: 0 for ph in required_phases}
    for row in rows:
        ph = row["phase"]
        if ph not in required_phases:
            raise RuntimeError(f"unexpected phase: {ph!r}")
        if ph != current_phase:
            if ph in completed_phases:
                raise RuntimeError(f"phase {ph!r} is not contiguous")
            if current_phase is not None:
                completed_phases.add(current_phase)
            current_phase = ph
            prev_ts = -math.inf
            hot_since = None
        profile, policy, min_fan = required_phases[ph]
        t = float(row["monotonic_seconds"])
        if not math.isfinite(t) or t <= prev_ts:
            raise RuntimeError("timestamps not strictly increasing")
        if prev_ts != -math.inf:
            max_gap = max(max_gap, t - prev_ts)
        prev_ts = t
        f1 = int(row["fan1_rpm"])
        f2 = int(row["fan2_rpm"])
        cpu = max(int(row["cpu_dts_mc"]), int(row["cpu_package_mc"]))
        gpu = int(row["gpu_dts_mc"])
        act_pol = {n: int(row[n]) for n in POLICY_NAMES}
        if min(f1, f2) < min_fan:
            raise RuntimeError(f"fan below min {min_fan}")
        if gpu >= 85000:
            raise RuntimeError("GPU >= 85 C")
        if cpu > 95000:
            hot_since = t if hot_since is None else hot_since
            assert hot_since is not None
            if t - hot_since >= 10.0:
                raise RuntimeError("CPU > 95 C for 10s")
        else:
            hot_since = None
        if row["platform_profile"] != profile or act_pol != policy:
            raise RuntimeError(f"profile/policy changed in {ph}")
        counts[ph] += 1
    if max_gap > 2.5:
        raise RuntimeError(f"gap {max_gap:.2f}s")
    for ph in required_phases:
        if counts[ph] == 0:
            raise RuntimeError(f"phase {ph!r} zero samples")
    return {
        "path": path.name,
        "sha256": _sha256_bytes(data),
        "samples": len(rows),
        "max_gap_s": max_gap,
        "phase_counts": counts,
    }


def _validate_simple_csv(
    path: Path,
    phase: str,
    profile: str = "performance",
    policy: dict[str, int] | None = None,
    min_fan: int = 2000,
) -> dict[str, object]:
    return _validate_phase_csv(
        path, {phase: (profile, policy or EXPECTED_POLICY_PERFORMANCE, min_fan)}
    )


def _validate_stage09_csv(path: Path) -> dict[str, object]:
    phases = {
        "09-comp1": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
        "09-comp2": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
    }
    snapshot = _read_csv_snapshot(path)
    evidence = _validate_phase_csv(path, phases, snapshot=snapshot)
    phase_times: dict[str, list[float]] = {phase: [] for phase in phases}
    companion_peaks = {"09-comp1": 0, "09-comp2": 0}

    _data, rows = snapshot
    for row in rows:
        phase = row["phase"]
        phase_times[phase].append(float(row["monotonic_seconds"]))
        companion = int(row["fan2_rpm"] if phase == "09-comp1" else row["fan1_rpm"])
        companion_peaks[phase] = max(companion_peaks[phase], companion)

    phase_durations: dict[str, float] = {}
    for phase, timestamps in phase_times.items():
        duration = timestamps[-1] - timestamps[0]
        phase_durations[phase] = duration
        if duration < 2.5:
            raise RuntimeError(f"stage09 phase {phase} duration {duration:.2f}s < 2.5s")
        if companion_peaks[phase] < 4200:
            raise RuntimeError(
                f"stage09 phase {phase} companion peak {companion_peaks[phase]} RPM < 4200"
            )

    evidence["phase_duration_s"] = phase_durations
    evidence["companion_peak_rpm"] = companion_peaks
    return evidence


def _validate_stage08_csv(path: Path) -> dict[str, object]:
    expectations = _lifecycle_phase_expectations(list(LIFECYCLE_PLAN))
    data, rows = _read_csv_snapshot(path)
    evidence = _validate_phase_csv(path, expectations, snapshot=(data, rows))
    restart_peaks: dict[str, list[int]] = {}
    for phase in expectations:
        if "-verify-" not in phase:
            continue
        phase_rows = [row for row in rows if row["phase"] == phase]
        fan1_peak = max(int(row["fan1_rpm"]) for row in phase_rows)
        fan2_peak = max(int(row["fan2_rpm"]) for row in phase_rows)
        restart_peaks[phase] = [fan1_peak, fan2_peak]
        if min(fan1_peak, fan2_peak) < LIFECYCLE_RESTART_MIN_RPM:
            raise RuntimeError(
                f"stage08 phase {phase} fans did not restart: "
                f"peaks={[fan1_peak, fan2_peak]}"
            )
    evidence["restart_peak_rpm"] = restart_peaks
    return evidence


# ── load persistent run ────────────────────────────────────────────────


def _load_persistent_run(
    run_dir: Path,
) -> tuple[dict[str, object], dict[str, object], dict[str, object] | None]:
    manifest = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
    state = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
    auth_path = run_dir / "authorization.json"
    authorization = (
        json.loads(auth_path.read_text(encoding="ascii"))
        if auth_path.exists()
        else None
    )
    if manifest.get("schema") != SCHEMA or state.get("schema") != SCHEMA:
        raise RuntimeError("schema must be 4")
    if state.get("run_id") != manifest.get("run_id"):
        raise RuntimeError("state not bound to manifest")
    if state.get("manifest_digest") != _manifest_digest(manifest):
        raise RuntimeError("manifest digest mismatch")
    if set(state.get("stages", {})) != set(STAGE_ORDER):
        raise RuntimeError("state stage set invalid")
    _validate_state_fully(run_dir, state)
    return manifest, state, authorization


# ── authorization ──────────────────────────────────────────────────────


def _verify_run_binding(manifest: dict[str, object], state: dict[str, object]) -> None:
    """Verify run is bound to the current machine and run directory."""
    manifest_machine = (
        manifest.get("snapshot", {}).get("dmi", {}).get("product_name", "")
    )
    cur_machine = _dmi_snapshot()["product_name"]
    if not manifest_machine or manifest_machine != cur_machine:
        raise RuntimeError("manifest machine does not match current machine")

    if "binding" not in state:
        return  # pre-binding run — will bind on next checkpoint

    state_binding = state["binding"]
    if not isinstance(state_binding, dict) or set(state_binding) != {
        "last_boot_id",
        "machine_id",
        "updated_at_utc",
    }:
        raise RuntimeError("run binding is malformed")
    if not all(isinstance(value, str) and value for value in state_binding.values()):
        raise RuntimeError("run binding is incomplete")

    stored_machine = state_binding["machine_id"]
    if stored_machine != manifest_machine:
        raise RuntimeError("run binding does not match manifest machine")


def _update_run_binding(state: dict[str, object]) -> None:
    state["binding"] = {
        "last_boot_id": _boot_id(),
        "machine_id": _dmi_snapshot()["product_name"],
        "updated_at_utc": _now_iso(),
    }


def _validated_waived_stages(manifest: dict[str, object]) -> list[str]:
    waived = manifest.get("waived_stages", [])
    if not isinstance(waived, list) or not all(
        isinstance(item, str) for item in waived
    ):
        raise RuntimeError("waived_stages is malformed")
    if manifest.get("development_start_stage") == "08-lifecycle":
        if waived != list(STAGE_ORDER[:8]):
            raise RuntimeError("late-development waived_stages changed")
    elif waived not in ([], ["08-lifecycle"]):
        raise RuntimeError("unsupported waived_stages")
    return waived


def _scope_summary(manifest: dict[str, object], state: dict[str, object]) -> str:
    artifacts = _artifact_hashes()
    dmi = manifest["snapshot"]["dmi"]
    waived_stages = _validated_waived_stages(manifest)
    lines = [
        f"Run ID              : {state['run_id']}",
        f"Schema              : {SCHEMA}",
        "Scope               : 00-provenance through 09-low-target",
        f"DMI vendor          : {dmi['sys_vendor']}",
        f"DMI product         : {dmi['product_name']}",
        f"BIOS                : {dmi['bios_version']}",
        f"Kernel              : {manifest['snapshot']['kernel']}",
        f"Project             : {PROJECT}",
        f"Capabilities digest : {CAPABILITIES_DIGEST}",
    ]
    if manifest.get("development_start_stage") == "08-lifecycle":
        lines.extend(
            [
                "Run mode            : NON-COMPLIANT late-stage development",
                "Waived stages       : 00-provenance through 07-lease",
                "Executable stages   : 08-lifecycle and 09-low-target only",
            ]
        )
    if "08-lifecycle" in waived_stages:
        lines.extend(
            [
                "Run mode            : operator-approved Stage 08 waiver",
                "Waived stage        : 08-lifecycle",
                f"Waiver reason       : {manifest.get('stage08_waiver_reason', '')}",
            ]
        )
    lines.extend(["", "Capabilities (15):"])
    for c in sorted(BACKEND_CAPABILITIES):
        lines.append(f"  {c}")
    lines.append("")
    lines.append("Low-action semantics:")
    lines.append(f"  {LOW_ACTION_SEMANTICS}")
    lines.append("")
    lines.append("Lifecycle plan:")
    if "08-lifecycle" in waived_stages:
        lines.append(
            "  waived by operator using separately recorded lifecycle evidence"
        )
    else:
        for la, lp, oc in LIFECYCLE_PLAN:
            lines.append(f"  {la} ({lp}) {'[checkpoint]' if oc else ''}")
    lines.append("")
    lines.append("Artifact hashes:")
    for k in sorted(artifacts):
        lines.append(f"  {k}: {artifacts[k]}")
    lines.append("")
    lines.append(
        "After authorization any artifact or capability change invalidates the run."
    )
    return "\n".join(lines)


def _build_authorization(
    manifest: dict[str, object], state: dict[str, object]
) -> dict[str, object]:
    waived_stages = _validated_waived_stages(manifest)
    lifecycle_plan = (
        []
        if "08-lifecycle" in waived_stages
        else [
            {"action": la, "prefix": lp, "operator_checkpoint": oc}
            for la, lp, oc in LIFECYCLE_PLAN
        ]
    )
    return {
        "schema": SCHEMA,
        "timestamp_utc": _now_iso(),
        "run_id": state["run_id"],
        "manifest_digest": _manifest_digest(manifest),
        "scope": list(STAGE_ORDER),
        "capabilities_digest": CAPABILITIES_DIGEST,
        "capabilities": sorted(BACKEND_CAPABILITIES),
        "artifacts_sha256": _artifact_hashes(),
        "low_action_semantics": LOW_ACTION_SEMANTICS,
        "waived_stages": waived_stages,
        "lifecycle_plan": lifecycle_plan,
    }


def _verify_authorization(run_dir: Path) -> None:
    auth_p = run_dir / "authorization.json"
    if not auth_p.exists():
        raise RuntimeError("run not authorized")
    authorization = json.loads(auth_p.read_text(encoding="ascii"))
    manifest = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
    state = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
    for field in (
        "schema",
        "run_id",
        "manifest_digest",
        "scope",
        "capabilities_digest",
        "capabilities",
        "artifacts_sha256",
        "low_action_semantics",
        "waived_stages",
        "lifecycle_plan",
    ):
        if field not in authorization:
            raise RuntimeError(f"authorization missing field: {field}")
    if authorization["run_id"] != state["run_id"]:
        raise RuntimeError("authorization run_id mismatch")
    if authorization["manifest_digest"] != _manifest_digest(manifest):
        raise RuntimeError("manifest digest changed")
    if authorization["artifacts_sha256"] != _artifact_hashes():
        raise RuntimeError("artifacts changed")
    if authorization["capabilities_digest"] != CAPABILITIES_DIGEST:
        raise RuntimeError("capabilities digest changed")
    if set(authorization.get("scope", [])) != set(STAGE_ORDER):
        raise RuntimeError("scope changed")
    if set(authorization.get("capabilities", [])) != BACKEND_CAPABILITIES:
        raise RuntimeError("capabilities set changed")
    if authorization.get("low_action_semantics", "") != LOW_ACTION_SEMANTICS:
        raise RuntimeError("low_action_semantics changed")
    expected_waived = _validated_waived_stages(manifest)
    if authorization.get("waived_stages", []) != expected_waived:
        raise RuntimeError("waived_stages changed")
    expected_plan = (
        []
        if "08-lifecycle" in expected_waived
        else [
            {"action": la, "prefix": lp, "operator_checkpoint": oc}
            for la, lp, oc in LIFECYCLE_PLAN
        ]
    )
    if authorization.get("lifecycle_plan", []) != expected_plan:
        raise RuntimeError("lifecycle_plan changed")
    if _backend_available() and _backend_capabilities() != BACKEND_CAPABILITIES:
        raise RuntimeError("runtime capabilities mismatch")


# ── initial state ──────────────────────────────────────────────────────


def _initial_state(run_id: str, manifest_digest_hex: str) -> dict[str, object]:
    return {
        "schema": SCHEMA,
        "run_id": run_id,
        "manifest_digest": manifest_digest_hex,
        "revision": 1,
        "updated_at_utc": _now_iso(),
        "overall": "awaiting_authorization",
        "cursor": {"stage": "00-provenance", "step": 0, "repetition": 0},
        "stage_context": {},
        "operation": {},
        "stages": {sid: {"status": "pending", "evidence": []} for sid in STAGE_ORDER},
    }


def _set_cursor(
    state: dict[str, object], stage: str, step: int, repetition: int = 0
) -> None:
    state["cursor"] = {"stage": stage, "step": step, "repetition": repetition}


def _clear_stage_context(state: dict[str, object]) -> None:
    state["stage_context"] = {}
    state.pop("operation", None)


def _backend_module_hash() -> str:
    if _FAKE_BACKEND is not None:
        return "0000000000000000000000000000000000000000000000000000000000000000"
    return (
        _module_file_hash(BACKEND_MODULE)
        if BACKEND_MODULE.exists()
        else "0000000000000000000000000000000000000000000000000000000000000000"
    )


def _record_operation(
    state: dict[str, object],
    cursor: dict[str, object],
    action_name: str,
    expected_generation: int,
    expected_sequence: int,
    backend_hash: str,
) -> str:
    op_id = str(uuid.uuid4())
    state["operation"] = {
        "operation_id": op_id,
        "action_name": action_name,
        "phase": "dispatch_intent",
        "stage": cursor.get("stage"),
        "step": cursor.get("step", 0),
        "repetition": cursor.get("repetition", 0),
        "expected_generation": expected_generation,
        "expected_sequence": expected_sequence,
        "backend_module_hash": backend_hash,
        "pre_boot_id": _boot_id(),
    }
    return op_id


def _finish_stage(
    run_dir: Path,
    state: dict[str, object],
    stage_id: str,
    next_stage: str,
    evidence: list[object],
) -> None:
    mfst = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
    manifest_digest = _manifest_digest(mfst)
    if state.get("manifest_digest") != manifest_digest:
        raise RuntimeError("manifest digest changed during stage")
    auth_path = run_dir / "authorization.json"
    if auth_path.exists():
        auth = json.loads(auth_path.read_text(encoding="ascii"))
        if auth.get("artifacts_sha256", {}) != _artifact_hashes():
            raise RuntimeError("artifacts changed during stage")
        if _backend_available() and _backend_capabilities() != BACKEND_CAPABILITIES:
            raise RuntimeError("backend capabilities changed during stage")
        if auth.get("manifest_digest") != manifest_digest:
            raise RuntimeError("manifest digest changed, not matching authorization")
    contract = STAGE_EVIDENCE_CONTRACTS.get(stage_id, {})

    csv_ev_list = [
        ev
        for ev in evidence
        if isinstance(ev, dict) and ev.get("path", "").endswith(".csv")
    ]
    res_ev_list = [
        ev
        for ev in evidence
        if isinstance(ev, dict) and ev.get("path", "").startswith("result-")
    ]

    for ev in evidence:
        if not isinstance(ev, dict) or not ev:
            raise RuntimeError(
                f"stage {stage_id}: evidence entry is not a nonempty dict"
            )
        path_str = ev.get("path", "")
        if not path_str or not isinstance(path_str, str):
            raise RuntimeError(f"stage {stage_id}: evidence entry missing valid path")
        if "/" in path_str or "\0" in path_str:
            raise RuntimeError(
                f"stage {stage_id}: evidence path must be basename: {path_str!r}"
            )
        p = run_dir / path_str
        if not p.exists() or p.is_symlink() or not stat.S_ISREG(p.lstat().st_mode):
            raise RuntimeError(
                f"stage {stage_id}: evidence not a regular file: {path_str!r}"
            )
        if ev.get("sha256") and _sha256_path(p) != ev["sha256"]:
            raise RuntimeError(
                f"stage {stage_id}: evidence hash mismatch: {path_str!r}"
            )

    rows: list[dict[str, str]] = []
    if contract.get("csv"):
        if not csv_ev_list:
            raise RuntimeError(f"stage {stage_id}: CSV evidence required but missing")
        csv_path = run_dir / csv_ev_list[0]["path"]
        if not csv_path.is_file() or csv_path.is_symlink():
            raise RuntimeError(f"stage {stage_id}: CSV evidence not a regular file")
        expected_phases = contract.get("phases", [])
        if stage_id == "09-low-target":
            canonical_csv = _validate_stage09_csv(csv_path)
            if csv_ev_list[0].get("sha256") != canonical_csv["sha256"]:
                raise RuntimeError(
                    "stage 09-low-target CSV changed between validation and finish"
                )
            csv_index = evidence.index(csv_ev_list[0])
            evidence[csv_index] = canonical_csv
            csv_ev_list[0] = canonical_csv
        elif stage_id == "08-lifecycle":
            canonical_csv = _validate_stage08_csv(csv_path)
            if csv_ev_list[0].get("sha256") != canonical_csv["sha256"]:
                raise RuntimeError(
                    "stage 08-lifecycle CSV changed between validation and finish"
                )
            csv_index = evidence.index(csv_ev_list[0])
            evidence[csv_index] = canonical_csv
            csv_ev_list[0] = canonical_csv
            _data, rows = _read_csv_snapshot(csv_path)
        else:
            _data, rows = _read_csv_snapshot(csv_path)
            if not rows:
                raise RuntimeError(f"stage {stage_id}: CSV empty")
            if expected_phases:
                present_phases = {row["phase"] for row in rows}
                missing_phases = set(expected_phases) - present_phases
                if missing_phases:
                    raise RuntimeError(
                        f"stage {stage_id}: missing phases in CSV: {missing_phases}"
                    )
            if not expected_phases and stage_id == "05-max-fans":
                raise RuntimeError(
                    "stage 05-max-fans phases must be explicitly validated by caller"
                )
    expected_actions = contract.get("result_actions", [])
    expected_results = contract.get("results", 0)
    if expected_actions:
        actual_count = len(res_ev_list)
        if actual_count != expected_results:
            raise RuntimeError(
                f"stage {stage_id}: expected exactly {expected_results} result files, got {actual_count}"
            )
        for i, res_ev in enumerate(res_ev_list):
            res_path = run_dir / res_ev["path"]
            if not res_path.is_file() or res_path.is_symlink():
                raise RuntimeError(
                    f"stage {stage_id}: result evidence not a regular file: {res_ev['path']}"
                )
            r = json.loads(res_path.read_text(encoding="ascii"))
            actual_action = r.get("action", "")
            if actual_action != expected_actions[i]:
                raise RuntimeError(
                    f"stage {stage_id}: result[{i}] action {actual_action} != expected {expected_actions[i]}"
                )
            try:
                _validate_backend_result(
                    expected_actions[i],
                    r.get("generation", 0),
                    r.get("sequence", -1),
                    r,
                )
            except RuntimeError as exc:
                raise RuntimeError(
                    f"stage {stage_id}: result[{i}] revalidation failed: {exc}"
                ) from exc
    elif expected_results == 0 and not res_ev_list:
        pass
    elif expected_results > 0 and len(res_ev_list) != expected_results:
        raise RuntimeError(
            f"stage {stage_id}: expected exactly {expected_results} result files, got {len(res_ev_list)}"
        )

    if contract.get("csv"):
        min_duration = contract.get("min_duration", 0)
        if min_duration > 0 and rows:
            try:
                phase_bounds: dict[str, list[float]] = {}
                for row in rows:
                    timestamp = float(row["monotonic_seconds"])
                    bounds = phase_bounds.setdefault(
                        row["phase"], [timestamp, timestamp]
                    )
                    bounds[1] = timestamp
            except (ValueError, KeyError) as exc:
                raise RuntimeError(
                    f"stage {stage_id}: invalid monotonic_seconds duration parse: {exc}"
                ) from exc
            dur = sum(last - first for first, last in phase_bounds.values())
            if dur < min_duration:
                raise RuntimeError(
                    f"stage {stage_id}: summed phase duration {dur:.1f}s < minimum {min_duration}s"
                )

    state["stages"][stage_id]["status"] = "passed"
    state["stages"][stage_id]["evidence"] = list(evidence)
    _clear_stage_context(state)
    _set_cursor(state, next_stage, 0)
    _save_state(run_dir, state)


class _Checkpoint(Exception):
    pass


# ═══════════════════════════════════════════════════════════════════════
# stage implementations
# ═══════════════════════════════════════════════════════════════════════


def _stage00_provenance(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    if dry:
        return
    ev = _make_evidence(
        run_dir / "manifest.json",
        manifest_digest=state["manifest_digest"],
        capabilities_digest=CAPABILITIES_DIGEST,
    )
    _finish_stage(run_dir, state, "00-provenance", "01-baseline", [ev])


def _stage01_baseline(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"01-baseline-{uuid.uuid4()}.csv")
    output = run_dir / oname
    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            return
        _capture_csv(
            output, "01-baseline", 60, "performance", EXPECTED_POLICY_PERFORMANCE, 2000
        )
        ev = _validate_simple_csv(output, "01-baseline")
        _finish_stage(run_dir, state, "01-baseline", "02-standard-profiles", [ev])


def _stage02_profiles(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    profiles = ("low-power", "balanced", "performance")
    DWELL = 15
    oname = ctx.get("output", f"02-profiles-{uuid.uuid4()}.csv")
    output = run_dir / oname
    if step < 3:
        prof = profiles[step]
        pol = PROFILE_POLICIES[prof]
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "02-standard-profiles", step + 1)
            return
        _profile_write(prof)
        _wait_policy(prof, pol)
        _capture_csv(output, f"02-{prof}", DWELL, prof, pol)
        _set_cursor(state, "02-standard-profiles", step + 1)
        _save_state(run_dir, state)
        return
    if not dry:
        _restore_performance()
    expected = {f"02-{p}": (p, PROFILE_POLICIES[p], 1000) for p in profiles}
    if not dry:
        ev = _validate_phase_csv(output, expected)
        _finish_stage(run_dir, state, "02-standard-profiles", "03-auto-quiet", [ev])


def _stage03_auto_quiet(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"03-quiet-{uuid.uuid4()}.csv")
    output = run_dir / oname
    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 1)
            return
        _profile_write("balanced")
        _wait_policy("balanced", PROFILE_POLICIES["balanced"])
        _ensure_backend_loaded()
        _set_cursor(state, "03-auto-quiet", 1)
        _save_state(run_dir, state)
        return
    if step == 1:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 2)
            return
        _dispatch_backend_action(run_dir, state, "quiet_enable")
        _wait_policy("balanced", QUIET_POLICY)
        _set_cursor(state, "03-auto-quiet", 2)
        _save_state(run_dir, state)
        return
    if step == 2:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 3)
            return
        _capture_csv(output, "03-quiet", 30, "balanced", QUIET_POLICY)
        _set_cursor(state, "03-auto-quiet", 3)
        _save_state(run_dir, state)
        return
    if step == 3:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 4)
            return
        _dispatch_backend_action(run_dir, state, "quiet_disable")
        _wait_policy("balanced", PROFILE_POLICIES["balanced"])
        _set_cursor(state, "03-auto-quiet", 4)
        _save_state(run_dir, state)
        return
    if step == 4:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 5)
            return
        _capture_csv(
            output, "03-balanced-restored", 10, "balanced", PROFILE_POLICIES["balanced"]
        )
        _set_cursor(state, "03-auto-quiet", 5)
        _save_state(run_dir, state)
        return
    if step == 5:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "03-auto-quiet", 6)
            return
        _restore_performance()
        _capture_csv(
            output,
            "03-performance-restored",
            10,
            "performance",
            EXPECTED_POLICY_PERFORMANCE,
        )
        _ensure_backend_unloaded()
        expected = {
            "03-quiet": ("balanced", QUIET_POLICY, 1000),
            "03-balanced-restored": ("balanced", PROFILE_POLICIES["balanced"], 1000),
            "03-performance-restored": (
                "performance",
                EXPECTED_POLICY_PERFORMANCE,
                1000,
            ),
        }
        csv_ev = _validate_phase_csv(output, expected)
        res_evs = [
            _make_evidence(run_dir / rn)
            for rn in ctx.get("backend_results", [])
            if (run_dir / rn).exists()
        ]
        _finish_stage(run_dir, state, "03-auto-quiet", "04-sube", [csv_ev] + res_evs)


def _stage04_sube(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"04-sube-{uuid.uuid4()}.csv")
    output = run_dir / oname
    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "04-sube", 1)
            return
        _profile_write("balanced")
        _wait_policy("balanced", PROFILE_POLICIES["balanced"])
        _ensure_backend_loaded()
        _set_cursor(state, "04-sube", 1)
        _save_state(run_dir, state)
        return
    if step == 1:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "04-sube", 2)
            return
        _dispatch_backend_action(run_dir, state, "sube_disable")
        _profile_write("performance")
        _wait_policy("performance", SUBE0_FCMO1_POLICY)
        _capture_csv(output, "04-sube0-perf", 15, "performance", SUBE0_FCMO1_POLICY)
        _set_cursor(state, "04-sube", 2)
        _save_state(run_dir, state)
        return
    if step == 2:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "04-sube", 3)
            return
        _profile_write("balanced")
        _wait_policy("balanced", SUBE0_BALANCED_POLICY)
        _dispatch_backend_action(run_dir, state, "sube_restore")
        _profile_write("performance")
        _wait_policy("performance", EXPECTED_POLICY_PERFORMANCE)
        _capture_csv(
            output, "04-sube1-perf", 15, "performance", EXPECTED_POLICY_PERFORMANCE
        )
        expected = {
            "04-sube0-perf": ("performance", SUBE0_FCMO1_POLICY, 1000),
            "04-sube1-perf": ("performance", EXPECTED_POLICY_PERFORMANCE, 1000),
        }
        csv_ev = _validate_phase_csv(output, expected)
        res_evs = [
            _make_evidence(run_dir / rn)
            for rn in ctx.get("backend_results", [])
            if (run_dir / rn).exists()
        ]
        _ensure_backend_unloaded()
        _finish_stage(run_dir, state, "04-sube", "05-max-fans", [csv_ev] + res_evs)


def _stage05_max_fans(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"05-fans-{uuid.uuid4()}.csv")
    output = run_dir / oname
    sequence = [
        ("fan1_4600", "05-fan1", 30),
        ("auto_reset", "05-reset1", 0),
        ("fan2_4600", "05-fan2", 30),
        ("auto_reset", "05-reset2", 0),
        ("both_4600_12", "05-both12", 30),
        ("auto_reset", "05-reset3", 0),
        ("both_4600_21", "05-both21", 30),
        ("auto_reset", "05-reset4", 0),
        ("both_4600_12", "05-both12-idem", 30),
        ("auto_reset", "05-reset5", 0),
    ]
    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "05-max-fans", 1)
            return
        _ensure_backend_loaded()
        _set_cursor(state, "05-max-fans", 1)
        _save_state(run_dir, state)
        return
    idx = step - 1
    if idx >= len(sequence):
        if not dry:
            expected_static: dict[str, tuple[str, dict[str, int], int]] = {
                "05-fan1": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
                "05-fan2": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
                "05-both12": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
                "05-both21": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
                "05-both12-idem": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
            }
            if output.exists():
                csv_ev = _validate_phase_csv(output, expected_static)
            else:
                csv_ev = _make_evidence(output)
            res_evs = [
                _make_evidence(run_dir / rn)
                for rn in ctx.get("backend_results", [])
                if (run_dir / rn).exists()
            ]
            _ensure_backend_unloaded()
            _finish_stage(
                run_dir, state, "05-max-fans", "06-interactions", [csv_ev] + res_evs
            )
        return
    action, phase_tag, obs = sequence[idx]
    if action == "auto_reset":
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "05-max-fans", step + 1)
            return
        _dispatch_backend_action(run_dir, state, "auto_reset")
        _backend_wait_idle()
    else:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "05-max-fans", step + 1)
            return
        _dispatch_backend_action(run_dir, state, action)
        _capture_csv(
            output, phase_tag, obs, "performance", EXPECTED_POLICY_PERFORMANCE, 2000
        )


def _stage06_interactions(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"06-int-{uuid.uuid4()}.csv")
    output = run_dir / oname

    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 1)
            return
        _ensure_backend_loaded()
        _set_cursor(state, "06-interactions", 1)
        _save_state(run_dir, state)
        return

    if step == 1:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 2)
            return
        _dispatch_backend_action(run_dir, state, "both_4600_12")
        for prof in ("balanced", "low-power", "performance"):
            _profile_write(prof)
            _wait_policy(prof, PROFILE_POLICIES[prof])
            _capture_csv(
                output, f"06-man-{prof}", 10, prof, PROFILE_POLICIES[prof], 2000
            )
        return

    if step == 2:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 3)
            return
        _dispatch_backend_action(run_dir, state, "auto_reset")
        _restore_performance()
        _save_state(run_dir, state)
        return

    if step == 3:
        _set_checkpoint(
            state,
            run_dir,
            "ac-disconnect",
            "ac-disconnected",
            "Please physically disconnect AC power.",
        )
        if dry:
            return
        raise _Checkpoint()

    if step == 4:
        state["overall"] = "running"
        state.pop("checkpoint", None)
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 5)
            return
        _wait_ac_state(False)
        ctx["ac_transition_evidence"] = ctx.get("ac_transition_evidence", []) + [
            {"transition": "1->0", "timestamp_utc": _now_iso(), "boot_id": _boot_id()}
        ]
        _dispatch_backend_action(run_dir, state, "both_4600_12")
        _capture_csv(
            output, "06-ac-off", 15, "performance", EXPECTED_POLICY_PERFORMANCE, 2000
        )
        return

    if step == 5:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 6)
            return
        _dispatch_backend_action(run_dir, state, "auto_reset")
        _restore_performance()
        _save_state(run_dir, state)
        return

    if step == 6:
        _set_checkpoint(
            state,
            run_dir,
            "ac-reconnect",
            "ac-reconnected",
            "Please reconnect AC power.",
        )
        if dry:
            return
        raise _Checkpoint()

    if step == 7:
        state["overall"] = "running"
        state.pop("checkpoint", None)
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "06-interactions", 8)
            return
        _wait_ac_state(True)
        ctx["ac_transition_evidence"] = ctx.get("ac_transition_evidence", []) + [
            {"transition": "0->1", "timestamp_utc": _now_iso(), "boot_id": _boot_id()}
        ]
        _dispatch_backend_action(run_dir, state, "both_4600_12")
        _capture_csv(
            output, "06-ac-on", 15, "performance", EXPECTED_POLICY_PERFORMANCE, 2000
        )
        return

    if step == 8:
        _save_state(run_dir, state)
        if dry:
            return
        _dispatch_backend_action(run_dir, state, "auto_reset")
        _restore_performance()
        _save_state(run_dir, state)
        return

    if step == 9 and not dry:
        expected_static: dict[str, tuple[str, dict[str, int], int]] = {
            "06-man-balanced": ("balanced", PROFILE_POLICIES["balanced"], 2000),
            "06-man-low-power": ("low-power", PROFILE_POLICIES["low-power"], 2000),
            "06-man-performance": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
            "06-ac-off": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
            "06-ac-on": ("performance", EXPECTED_POLICY_PERFORMANCE, 2000),
        }
        if output.exists():
            csv_ev = _validate_phase_csv(output, expected_static)
        else:
            csv_ev = _make_evidence(output)
        res_evs = [
            _make_evidence(run_dir / rn)
            for rn in ctx.get("backend_results", [])
            if (run_dir / rn).exists()
        ]
        _ensure_backend_unloaded()
        _finish_stage(run_dir, state, "06-interactions", "07-lease", [csv_ev] + res_evs)


def _stage07_lease(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    oname = ctx.get("output", f"07-lease-{uuid.uuid4()}.csv")
    output = run_dir / oname
    actions = (
        "lease_expire_test",
        "userspace_exit_test",
        "telemetry_fault_test",
        "driver_remove_test",
    )
    if step == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "07-lease", 1)
            return
        _ensure_backend_loaded()
        _set_cursor(state, "07-lease", 1)
        _save_state(run_dir, state)
        return
    idx = step - 1
    if idx >= 4:
        if not dry:
            expected_static: dict[str, tuple[str, dict[str, int], int]] = {
                "07-lease_expire_test": (
                    "performance",
                    EXPECTED_POLICY_PERFORMANCE,
                    2000,
                ),
                "07-userspace_exit_test": (
                    "performance",
                    EXPECTED_POLICY_PERFORMANCE,
                    2000,
                ),
                "07-telemetry_fault_test": (
                    "performance",
                    EXPECTED_POLICY_PERFORMANCE,
                    2000,
                ),
                "07-driver_remove_test": (
                    "performance",
                    EXPECTED_POLICY_PERFORMANCE,
                    2000,
                ),
            }
            if output.exists():
                csv_ev = _validate_phase_csv(output, expected_static)
            else:
                csv_ev = _make_evidence(output)
            res_evs = [
                _make_evidence(run_dir / rn)
                for rn in ctx.get("backend_results", [])
                if (run_dir / rn).exists()
            ]
            _ensure_backend_unloaded()
            _finish_stage(
                run_dir, state, "07-lease", "08-lifecycle", [csv_ev] + res_evs
            )
        return
    action = actions[idx]
    _save_state(run_dir, state)
    if dry:
        _set_cursor(state, "07-lease", step + 1)
        return
    _dispatch_backend_action(run_dir, state, action)
    _backend_wait_idle()
    _capture_csv(
        output, f"07-{action}", 5, "performance", EXPECTED_POLICY_PERFORMANCE, 2000
    )


def _lifecycle_phase_expectations(
    plan: list[tuple[str, str, bool]],
) -> dict[str, tuple[str, dict[str, int], int]]:
    phases: dict[str, tuple[str, dict[str, int], int]] = {}
    for repetition in range(2):
        for _action, prefix, _checkpoint in plan:
            phases[f"{prefix}-both4600-r{repetition}"] = (
                "performance",
                EXPECTED_POLICY_PERFORMANCE,
                2000,
            )
            phases[f"{prefix}-verify-r{repetition}"] = (
                "performance",
                EXPECTED_POLICY_PERFORMANCE,
                LIFECYCLE_AUTO_SAMPLE_MIN_RPM,
            )
    return phases


def _stage08_lifecycle(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    manifest = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
    if "08-lifecycle" in _validated_waived_stages(manifest):
        waiver_name = manifest.get("stage08_waiver_evidence", "")
        waiver_path = run_dir / waiver_name
        if (
            not waiver_name
            or waiver_path.parent != run_dir
            or not waiver_path.is_file()
        ):
            raise RuntimeError("Stage 08 waiver evidence is missing")
        state["stages"]["08-lifecycle"] = {
            "status": "passed",
            "evidence": [_make_evidence(waiver_path, operator_waived=True)],
            "operator_waived": True,
        }
        _clear_stage_context(state)
        _set_cursor(state, "09-low-target", 0)
        _save_state(run_dir, state)
        return

    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    rep = state["cursor"].get("repetition", 0)
    oname = ctx.get("output", f"08-life-{uuid.uuid4()}.csv")
    output = run_dir / oname

    auth = json.loads((run_dir / "authorization.json").read_text(encoding="ascii"))
    auth_plan = auth.get("lifecycle_plan", [])
    plan = [(p["action"], p["prefix"], p["operator_checkpoint"]) for p in auth_plan]
    total = len(plan) * 2

    if step == 0 and rep == 0:
        ctx["output"] = output.name
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "08-lifecycle", 1, 0)
            return
        _ensure_backend_loaded()
        _set_cursor(state, "08-lifecycle", 1, 0)
        _save_state(run_dir, state)
        return

    if rep >= 2:
        if not dry:
            phases = _lifecycle_phase_expectations(plan)
            if output.exists():
                csv_ev = _validate_phase_csv(output, phases)
            else:
                csv_ev = _make_evidence(output)
            res_evs = [
                _make_evidence(run_dir / rn)
                for rn in ctx.get("backend_results", [])
                if (run_dir / rn).exists()
            ]
            _ensure_backend_unloaded()
            _finish_stage(
                run_dir, state, "08-lifecycle", "09-low-target", [csv_ev] + res_evs
            )
        return

    eff = step - 1
    if eff >= total:
        _set_cursor(state, "08-lifecycle", 1, rep + 1)
        _save_state(run_dir, state)
        return

    lc_idx = eff // 2
    sub = eff % 2
    lc_action, lc_phase, _needs_cp = plan[lc_idx]

    if sub == 0:
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "08-lifecycle", step + 1, rep)
            return
        _dispatch_backend_action(run_dir, state, "both_4600_12")
        _capture_csv(
            output,
            f"{lc_phase}-both4600-r{rep}",
            3,
            "performance",
            EXPECTED_POLICY_PERFORMANCE,
            2000,
        )
        return

    ctx["lifecycle_action"] = lc_action
    _save_state(run_dir, state)
    if dry:
        _set_cursor(state, "08-lifecycle", step + 1, rep)
        return

    pre_id = _boot_id()
    ctx["pre_action_boot_id"] = pre_id
    ctx["lifecycle_phase"] = "transition_intent"
    _save_state(run_dir, state)

    if lc_action == "suspend":
        _run_priv(["/usr/bin/systemctl", "suspend"], timeout=600)
        new_id = _boot_id()
        if new_id != pre_id:
            raise RuntimeError("suspend returned to different boot")
        _wait_lifecycle_backend_idle()
        _dispatch_backend_action(run_dir, state, "auto_reset")
        _capture_csv(
            output,
            f"{lc_phase}-verify-r{rep}",
            10,
            "performance",
            EXPECTED_POLICY_PERFORMANCE,
            LIFECYCLE_AUTO_SAMPLE_MIN_RPM,
        )
        ctx.pop("lifecycle_action", None)
        ctx.pop("pre_action_boot_id", None)
        ctx.pop("lifecycle_phase", None)
        _save_state(run_dir, state)

    elif lc_action == "hibernate":
        state["overall"] = "resume_on_boot"
        _save_state(run_dir, state)
        _run_priv(["/usr/bin/systemctl", "hibernate"], timeout=600)

    elif lc_action == "reboot":
        state["overall"] = "resume_on_boot"
        _save_state(run_dir, state)
        _run_priv(["/usr/bin/systemctl", "reboot"], timeout=600)

    elif lc_action == "s5":
        _set_checkpoint(
            state,
            run_dir,
            "s5-powered-on",
            "s5-powered-on",
            "Machine will power off. After boot, checkpoint RUN_DIR s5-powered-on",
        )
        if dry:
            return
        print(f"OPERATOR: s5-powered-on on {state['run_id']}")
        _run_priv(["/usr/bin/systemctl", "poweroff"], timeout=600)


def _stage09_low_target(run_dir: Path, state: dict[str, object], dry: bool) -> None:
    ctx = state.setdefault("stage_context", {})
    step = state["cursor"].get("step", 0)
    composites = [
        ("fan1_3000_fan2_4600_3s", "09-comp1"),
        ("fan2_3000_fan1_4600_3s", "09-comp2"),
    ]

    if step == 0:
        phase_file = f"09-low-{uuid.uuid4()}.csv"
        ctx["output"] = phase_file
        ctx["phase_files"] = ctx.get("phase_files", {})
        _save_state(run_dir, state)
        if dry:
            _set_cursor(state, "09-low-target", 1)
            return
        _ensure_backend_loaded()
        _set_cursor(state, "09-low-target", 1)
        _save_state(run_dir, state)
        return

    idx = step - 1
    if idx >= 2:
        if not dry:
            csv_ev: dict[str, object] = {}
            output = run_dir / ctx["output"]
            if output.exists():
                csv_ev = _validate_stage09_csv(output)
            all_evs: list[object] = [csv_ev] if csv_ev else []
            for rn in ctx.get("backend_results", []):
                p = run_dir / rn
                if p.exists():
                    all_evs.append(_make_evidence(p))
            _ensure_backend_unloaded()
            _finish_stage(run_dir, state, "09-low-target", "", all_evs)
            state["cursor"] = {}
            state["overall"] = "passed"
            _save_state(run_dir, state)
        return

    action, phase_tag = composites[idx]
    _save_state(run_dir, state)
    if dry:
        _set_cursor(state, "09-low-target", step + 1)
        return

    output = run_dir / ctx["output"]
    if output.exists():
        pre_rows = 0
        with output.open(newline="", encoding="ascii") as f:
            pre_rows = sum(1 for _ in csv.reader(f))
    else:
        pre_rows = 0

    bg = _capture_csv_background(
        output, phase_tag, "performance", EXPECTED_POLICY_PERFORMANCE, 0.1
    )

    ready_timeout = 8.0
    ready_deadline = time.monotonic() + ready_timeout
    fresh_ready = False
    while time.monotonic() < ready_deadline:
        if output.exists():
            with output.open(newline="", encoding="ascii") as check_f:
                rdr = csv.DictReader(check_f)
                if rdr.fieldnames:
                    rows = list(rdr)
                    if len(rows) > pre_rows:
                        for row in rows[pre_rows:]:
                            if row.get("phase") == phase_tag:
                                f1 = int(row.get("fan1_rpm", 0))
                                f2 = int(row.get("fan2_rpm", 0))
                                if min(f1, f2) >= 2000:
                                    fresh_ready = True
                                    break
                        if fresh_ready:
                            break
        time.sleep(0.03)

    if not fresh_ready:
        try:
            bg.terminate()
            bg.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            bg.kill()
        raise RuntimeError(
            f"stage09 collector did not produce fresh row with phase {phase_tag} and >=2000 RPM"
        )

    dispatch_ts = time.monotonic()
    error_in_dispatch: RuntimeError | OSError | None = None
    result: dict[str, object] | None = None
    bg_return: int | None = None
    collector_exited_early: bool = False
    try:
        result = _dispatch_backend_action(run_dir, state, action)
    except (RuntimeError, OSError) as exc:
        error_in_dispatch = exc
    finally:
        bg_pre_exit = bg.poll()
        if bg_pre_exit is not None:
            collector_exited_early = True
            bg_return = bg_pre_exit
        else:
            try:
                bg.terminate()
                bg_return = bg.wait(timeout=5)
            except subprocess.TimeoutExpired:
                bg.kill()
                bg_return = bg.wait(timeout=5)
        try:
            _backend_wait_idle(timeout_s=10.0)
        except RuntimeError:
            if error_in_dispatch is None:
                error_in_dispatch = RuntimeError(
                    "stage09: backend did not reach idle after action"
                )
        if error_in_dispatch is not None:
            raise error_in_dispatch

    assert result is not None
    elapsed = time.monotonic() - dispatch_ts
    if elapsed > 5.0:
        print(
            f"stage09: {action} elapsed {elapsed:.1f}s (kernel deadline, hard 3s impossible)"
        )

    if int(result.get("errno", -1)) != 0:
        raise RuntimeError(f"stage09 result errno={result['errno']}: {result}")

    recovery_state = result.get("recovery_state", "none")
    if recovery_state not in ("low_deadline",):
        raise RuntimeError(f"stage09: recovery_state {recovery_state} != low_deadline")
    if int(result.get("recovery_errno", -1)) != 0:
        raise RuntimeError(
            f"stage09: recovery_errno non-zero: {result.get('recovery_errno')}"
        )
    if int(result.get("recovery_ack", -1)) != 0xAC:
        raise RuntimeError(
            f"stage09: recovery_ack {result.get('recovery_ack')} != 0xAC"
        )

    deadline_kind = result.get("deadline_kind", "")
    if deadline_kind != "low_target":
        raise RuntimeError(f"stage09 unexpected deadline_kind: {deadline_kind}")

    ts_fields = [
        result.get("deadline_armed_ns", 0),
        result.get("reset_queued_ns", 0),
        result.get("reset_call_start_ns", 0),
        result.get("reset_complete_ns", 0),
    ]
    if any(isinstance(t, (int, float)) and not math.isfinite(t) for t in ts_fields):
        raise RuntimeError("stage09: result timestamp fields not finite")

    MAX_QUEUE_DELAY_NS = 3_500_000_000
    if ts_fields[0] > 0:
        if ts_fields[1] > 0 and ts_fields[1] < ts_fields[0]:
            raise RuntimeError("stage09: reset_queued < deadline_armed")
        if (
            ts_fields[1] > 0
            and ts_fields[0] > 0
            and (ts_fields[1] - ts_fields[0]) > MAX_QUEUE_DELAY_NS
        ):
            raise RuntimeError(
                f"stage09: reset_queued delay {(ts_fields[1] - ts_fields[0]) / 1e9:.2f}s > {MAX_QUEUE_DELAY_NS / 1e9:.1f}s"
            )
        if ts_fields[2] > 0 and ts_fields[2] < ts_fields[1]:
            raise RuntimeError("stage09: reset_call_start < reset_queued")
        if ts_fields[3] > 0 and ts_fields[3] < ts_fields[2]:
            raise RuntimeError("stage09: reset_complete < reset_call_start")

    if collector_exited_early:
        raise RuntimeError(
            f"stage09 collector exited before intentional termination (code={bg_return})"
        )
    st = _backend_status()
    if st.get("manual_active") or st.get("mode") != "idle":
        raise RuntimeError("stage09: backend not idle after action")
    final_manual = result.get("final_manual_active", True) or result.get(
        "final_possibly_manual", True
    )
    if final_manual:
        raise RuntimeError(
            "stage09: final manual_active or possibly_manual true after reset"
        )


# ── checkpoint ──────────────────────────────────────────────────────────


def _set_checkpoint(
    state: dict[str, object], run_dir: Path, cp_type: str, awaits: str, msg: str
) -> None:
    state["overall"] = "waiting_operator"
    state["checkpoint"] = {
        "type": cp_type,
        "awaits": awaits,
        "message": msg,
        "nonce": str(uuid.uuid4()),
        "stage": state["cursor"]["stage"],
        "step": state["cursor"]["step"],
        "repetition": state["cursor"].get("repetition", 0),
    }
    _update_run_binding(state)
    _save_state(run_dir, state)


def _handle_checkpoint(run_dir: Path, token: str) -> None:
    run_dir = _resolve_run_dir(run_dir)
    with _machine_lock(), locked_run(run_dir):
        _verify_authorization(run_dir)
        manifest, state, _auth = _load_persistent_run(run_dir)
        _verify_run_binding(manifest, state)
        if state["overall"] != "waiting_operator":
            raise RuntimeError("not waiting for checkpoint")
        cp = state.get("checkpoint", {})
        if cp.get("awaits") != token:
            raise RuntimeError(f"expected '{cp.get('awaits')}', got '{token}'")
        cur = state.get("cursor", {})
        if token == "ac-disconnected":
            if _ac_online():
                raise RuntimeError("AC still online")
            cur["step"] = 4
        elif token == "ac-reconnected":
            if not _ac_online():
                raise RuntimeError("AC not online")
            cur["step"] = 7
        elif token == "s5-powered-on":
            nb = _boot_id()
            pb = state.get("stage_context", {}).get("pre_action_boot_id")
            if nb == pb:
                raise RuntimeError("boot ID unchanged — S5 may not have completed")
            _reconcile_lifecycle_resume(run_dir, state, "s5")
        state["overall"] = "running"
        state.pop("checkpoint", None)
        _update_run_binding(state)
        _save_state(run_dir, state)


# ── lifecycle reconciliation ───────────────────────────────────────────


def _reconcile_lifecycle_resume(
    run_dir: Path, state: dict[str, object], lc_action: str
) -> None:
    ctx = state.get("stage_context", {})
    pre = ctx.get("pre_action_boot_id", "")
    cur_boot = _boot_id()
    cursor = state.get("cursor", {})
    rep = cursor.get("repetition", 0)
    if lc_action in ("reboot", "s5") and cur_boot == pre:
        raise RuntimeError(f"expected new boot after {lc_action}, boot unchanged")
    if lc_action in LIFECYCLE_ONE_SHOT:
        completed_phases = ctx.get("lifecycle_phases_completed", [])
        phase_key = f"{lc_action}-r{rep}"
        if phase_key in completed_phases:
            raise RuntimeError(
                f"lifecycle one-shot phase {phase_key} already completed — no replay"
            )

    auth = json.loads((run_dir / "authorization.json").read_text(encoding="ascii"))
    auth_plan = auth.get("lifecycle_plan", [])
    plan = [(p["action"], p["prefix"], p["operator_checkpoint"]) for p in auth_plan]
    lc_phase = ""
    for la, lp, _oc in plan:
        if la == lc_action:
            lc_phase = lp
            break
    if not lc_phase:
        raise RuntimeError(f"reconcile_lifecycle_resume: no plan entry for {lc_action}")

    output_name = ctx.get("output", "")
    if not output_name:
        raise RuntimeError("reconcile_lifecycle_resume: no output CSV configured")
    output = run_dir / output_name

    _ensure_backend_loaded()
    _wait_lifecycle_backend_idle()
    _dispatch_backend_action(run_dir, state, "auto_reset")
    _capture_csv(
        output,
        f"{lc_phase}-verify-r{rep}",
        10,
        "performance",
        EXPECTED_POLICY_PERFORMANCE,
        LIFECYCLE_AUTO_SAMPLE_MIN_RPM,
    )

    ctx["boot_id"] = cur_boot
    ctx["lifecycle_phase"] = "transition_complete"
    if lc_action in LIFECYCLE_ONE_SHOT:
        ctx.setdefault("lifecycle_phases_completed", []).append(f"{lc_action}-r{rep}")  # type: ignore[attr-defined]
    ctx.pop("lifecycle_action", None)
    ctx.pop("pre_action_boot_id", None)
    state["overall"] = "running"
    _save_state(run_dir, state)


# ── stage failure handler ──────────────────────────────────────────────


def _handle_stage_failure(
    run_dir: Path, state: dict[str, object], stage_id: str, exc: BaseException
) -> None:
    st = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
    st["stages"][stage_id]["status"] = "failed"
    st["stages"][stage_id]["_error"] = str(exc)
    if st["overall"] not in ("waiting_operator", "passed"):
        st["overall"] = "failed"
    _save_state(run_dir, st)  # type: ignore[arg-type]
    try:
        _recovery_restore_machine(run_dir, st)  # type: ignore[arg-type]
    except (OSError, RuntimeError) as rec_err:
        st2 = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
        st2["overall"] = "unsafe"
        st2["stages"][stage_id]["_recovery_error"] = str(rec_err)
        _save_state(run_dir, st2)  # type: ignore[arg-type]


# ── stage runners ──────────────────────────────────────────────────────


STAGE_RUNNERS: dict[str, Any] = {
    "00-provenance": _stage00_provenance,
    "01-baseline": _stage01_baseline,
    "02-standard-profiles": _stage02_profiles,
    "03-auto-quiet": _stage03_auto_quiet,
    "04-sube": _stage04_sube,
    "05-max-fans": _stage05_max_fans,
    "06-interactions": _stage06_interactions,
    "07-lease": _stage07_lease,
    "08-lifecycle": _stage08_lifecycle,
    "09-low-target": _stage09_low_target,
}


# ── main execution loop ────────────────────────────────────────────────


def _execute_resume(run_dir: Path, noninteractive: bool = False) -> None:
    run_dir = _resolve_run_dir(run_dir)
    with _machine_lock(), locked_run(run_dir):
        _verify_authorization(run_dir)
        manifest, state, _ = _load_persistent_run(run_dir)
        _verify_run_binding(manifest, state)

        op = state.get("operation", {})
        if op.get("phase") == "dispatch_intent":
            _reconcile_ambiguous_dispatch(run_dir, state)

        while True:
            overall = state["overall"]
            if overall == "passed":
                if all(state["stages"][s]["status"] == "passed" for s in STAGE_ORDER):
                    return
                raise RuntimeError("overall=passed but not all passed")
            if overall == "failed":
                raise RuntimeError("run has failed")
            if overall == "unsafe":
                raise RuntimeError("run is unsafe")
            if overall == "waiting_operator":
                cp = state.get("checkpoint", {})
                print(f"OPERATOR CHECKPOINT: {cp.get('type')}")
                print(f"  {cp.get('message', '')}")
                if noninteractive:
                    return
                return

            cursor = state.get("cursor", {})
            sid = cursor.get("stage", "")
            if not sid:
                if all(state["stages"][s]["status"] == "passed" for s in STAGE_ORDER):
                    state["overall"] = "passed"
                    state["cursor"] = {}
                    _save_state(run_dir, state)
                    continue
                raise RuntimeError("empty cursor but not all passed")

            rec = state["stages"].get(sid, {})
            if rec.get("status") == "passed":
                idx = STAGE_ORDER.index(sid) + 1
                if idx >= len(STAGE_ORDER):
                    state["overall"] = "passed"
                    state["cursor"] = {}
                    _save_state(run_dir, state)
                    continue
                state["stage_context"] = {}
                state.pop("operation", None)
                _set_cursor(state, STAGE_ORDER[idx], 0)
                _save_state(run_dir, state)
                continue
            if rec.get("status") == "failed":
                raise RuntimeError(f"stage {sid} already failed")
            if rec.get("status") == "pending":
                rec["status"] = "running"
                _save_state(run_dir, state)

            if sid == "08-lifecycle":
                lc_act = state.get("stage_context", {}).get("lifecycle_action")
                if lc_act in ("hibernate", "reboot", "s5"):
                    _reconcile_lifecycle_resume(run_dir, state, str(lc_act))

            runner = STAGE_RUNNERS.get(sid)
            if runner is None:
                raise RuntimeError(f"no runner for {sid}")
            try:
                runner(run_dir, state, dry=False)
            except _Checkpoint:
                return
            except BaseException as exc:
                _handle_stage_failure(run_dir, state, sid, exc)
                raise


# ── public commands ────────────────────────────────────────────────────


def _do_authorize_full(run_dir: Path) -> None:
    run_dir = _resolve_run_dir(run_dir)
    if not sys.stdin.isatty():
        raise RuntimeError("authorize-full requires TTY")
    with locked_run(run_dir):
        manifest, state, _ = _load_persistent_run(run_dir)
        if state["overall"] != "awaiting_authorization":
            raise RuntimeError("run not awaiting authorization")
        print("=" * 72)
        print(_scope_summary(manifest, state))
        print("=" * 72)
        try:
            ans = input("Authorize this full run? (yes/no): ").strip().lower()
        except EOFError:
            raise RuntimeError("TTY required") from None
        if ans != "yes":
            print("Authorization declined.")
            raise SystemExit(0)
        auth = _build_authorization(manifest, state)
        _save_authorization(run_dir, auth)
        state["overall"] = "running"
        _save_state(run_dir, state)
        print("Run authorized. Use 'resume' to execute.")


def _do_init(run_dir: Path) -> None:
    run_dir = _resolve_run_dir(run_dir)
    if run_dir.exists():
        if run_dir.is_symlink() or not run_dir.is_dir() or any(run_dir.iterdir()):
            raise RuntimeError("run directory must be empty")
    else:
        run_dir.mkdir(parents=True, mode=0o700)
    os.chmod(str(run_dir), 0o700)
    _validate_run_dir_owner(run_dir, require_root=True)
    snap = _machine_snapshot()
    _verify_dmi_bios(snap)
    rid = str(uuid.uuid4())
    manifest: dict[str, object] = {
        "schema": SCHEMA,
        "run_id": rid,
        "project": str(PROJECT),
        "created_at_utc": _now_iso(),
        "snapshot": snap,
        "artifacts_sha256": _artifact_hashes(),
        "backend_path": str(BACKEND_DIR),
        "backend_module_hash": _sha256_path(BACKEND_MODULE)
        if BACKEND_MODULE.exists()
        else "",
        "backend_source_hash": _sha256_path(BACKEND_SOURCE)
        if BACKEND_SOURCE.exists()
        else "",
    }
    st = _initial_state(rid, _manifest_digest(manifest))
    with locked_run(run_dir):
        if (run_dir / "manifest.json").exists():
            raise RuntimeError("initialized concurrently")
        _write_json_durable(run_dir / "manifest.json", manifest)
        _write_json_durable(run_dir / "state.json", st)
    print(f"initialized {run_dir}")


def _do_init_late_development(run_dir: Path) -> None:
    """Create a non-compliant run that executes only stages 08 and 09."""
    _do_init(run_dir)
    run_dir = _resolve_run_dir(run_dir)
    with locked_run(run_dir):
        manifest = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
        state = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
        manifest["development_start_stage"] = "08-lifecycle"
        manifest["waived_stages"] = list(STAGE_ORDER[:8])
        state["manifest_digest"] = _manifest_digest(manifest)

        waiver_path = run_dir / "late-development-waiver.json"
        waiver = {
            "schema": SCHEMA,
            "run_id": state["run_id"],
            "non_compliant": True,
            "waived_stages": list(STAGE_ORDER[:8]),
            "reason": "Debug stages 08-09 before a fresh full compliant run",
            "created_at_utc": _now_iso(),
        }
        _write_json_durable(waiver_path, waiver)
        waiver_evidence = _make_evidence(waiver_path, non_compliant=True)
        for stage_id in STAGE_ORDER[:8]:
            state["stages"][stage_id] = {
                "status": "passed",
                "evidence": [waiver_evidence],
                "development_waived": True,
            }
        state["cursor"] = {"stage": "08-lifecycle", "step": 0, "repetition": 0}
        _write_json_durable(run_dir / "manifest.json", manifest)
        _save_state(run_dir, state)
    print(f"initialized non-compliant late-stage development run {run_dir}")


def _do_init_stage08_waived(run_dir: Path) -> None:
    """Create a full run that records and applies an operator Stage 08 waiver."""
    _do_init(run_dir)
    run_dir = _resolve_run_dir(run_dir)
    with locked_run(run_dir):
        manifest = json.loads((run_dir / "manifest.json").read_text(encoding="ascii"))
        state = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
        waiver_name = "stage08-lifecycle-waiver.json"
        reason = (
            "Lifecycle behavior validated separately: suspend/reboot automatic recovery "
            "and isolated high-only S5 shutdown recovery"
        )
        manifest["waived_stages"] = ["08-lifecycle"]
        manifest["stage08_waiver_evidence"] = waiver_name
        manifest["stage08_waiver_reason"] = reason
        state["manifest_digest"] = _manifest_digest(manifest)
        _write_json_durable(
            run_dir / waiver_name,
            {
                "schema": SCHEMA,
                "run_id": state["run_id"],
                "operator_waived": True,
                "waived_stage": "08-lifecycle",
                "reason": reason,
                "created_at_utc": _now_iso(),
            },
        )
        _write_json_durable(run_dir / "manifest.json", manifest)
        _save_state(run_dir, state)
    print(f"initialized full run with Stage 08 waiver {run_dir}")


def _do_status(run_dir: Path) -> None:
    run_dir = _resolve_run_dir(run_dir)
    with locked_run(run_dir):
        _, state, auth = _load_persistent_run(run_dir)
        print(f"run:        {state['run_id']}")
        print(f"revision:   {state['revision']}")
        print(f"overall:    {state['overall']}")
        cur = state.get("cursor", {})
        if cur:
            print(
                f"cursor:     {cur.get('stage')} step={cur.get('step')} rep={cur.get('repetition')}"
            )
        print(f"authorized: {'yes' if auth else 'no'}")
        for sid in STAGE_ORDER:
            print(f"  {sid:22} {state['stages'].get(sid, {}).get('status', '?')}")


def _do_dry_run(run_dir: Path | None = None, through: str | None = None) -> None:
    final = len(STAGE_ORDER) - 1
    if through:
        final = STAGE_ORDER.index(through)
    state: dict[str, object] | None = None
    if run_dir:
        run_dir = _resolve_run_dir(run_dir)
        with locked_run(run_dir):
            _, state, _ = _load_persistent_run(run_dir)
    for sid in STAGE_ORDER[: final + 1]:
        sts = state["stages"][sid]["status"] if state else "?"
        marker = "SKIP" if sts == "passed" else "STAGE"
        print(f"{marker} {sid} (status={sts})")


def _do_plan() -> None:
    for sid in STAGE_ORDER:
        print(f"[{sid}]")
    print()
    print("excluded:")
    for item in EXCLUDED:
        print(f"  - {item}")
    print(f"\nstage09: {LOW_ACTION_SEMANTICS[:160]}...")


# ── systemd ────────────────────────────────────────────────────────────

_LIBEXEC_BASE = Path("/usr/libexec/thinkbook-validation")


def _install_copies(digest: str, expected_hashes: dict[str, str]) -> Path:
    """Install complete package tree to libexec/<digest>/ — root-only.
    Every copied file is hash-verified against the provided expected dict.
    Auth artifact keys are relative to PROJECT (e.g. 'tools/validation_core.py')."""
    if os.geteuid() != 0:
        raise RuntimeError("install_copies requires root (effective uid 0)")
    dest = _LIBEXEC_BASE / digest
    _run_priv(["/usr/bin/mkdir", "-p", str(dest)])
    tools_dest = dest / "tools"
    _run_priv(["/usr/bin/mkdir", "-p", str(tools_dest)])
    name_to_entry: dict[Path, tuple[Path, str]] = {
        Path("README.md"): (PROJECT / "README.md", "README.md"),
        Path("Makefile"): (PROJECT / "Makefile", "Makefile"),
        Path("thinkbook_wmi_fan.c"): (
            PROJECT / "thinkbook_wmi_fan.c",
            "thinkbook_wmi_fan.c",
        ),
        Path("thinkbook_validation.c"): (
            PROJECT / "thinkbook_validation.c",
            "thinkbook_validation.c",
        ),
        Path("tools/validation_harness.py"): (
            HARNESS_PATH,
            "tools/validation_harness.py",
        ),
        Path("tools/validation_core.py"): (CORE_PATH, "tools/validation_core.py"),
        Path("tools/capture_auto_reset.py"): (
            CAPTURE_PATH,
            "tools/capture_auto_reset.py",
        ),
        Path("tools/__init__.py"): (INIT_PATH, "tools/__init__.py"),
        Path("VALIDATION_PLAN.md"): (
            PROJECT / "VALIDATION_PLAN.md",
            "VALIDATION_PLAN.md",
        ),
        Path("thinkbook_validation.ko"): (BACKEND_MODULE, "thinkbook_validation.ko"),
        Path("thinkbook_wmi_fan.ko"): (READ_ONLY_KO, "thinkbook_wmi_fan.ko"),
    }
    for dst_rel, (src, artifact_key) in name_to_entry.items():
        if not src.exists():
            raise RuntimeError(f"required source {artifact_key} not found")
        expected_hash = expected_hashes.get(artifact_key, "")
        if not expected_hash:
            raise RuntimeError(f"no expected hash in auth for {artifact_key}")
        src_hash = _sha256_path(src)
        if src_hash != expected_hash:
            raise RuntimeError(
                f"source hash mismatch for {artifact_key}: {src_hash[:16]} != {expected_hash[:16]}"
            )
        dst = dest / dst_rel
        shutil.copy2(src, dst)
        os.chmod(str(dst), 0o644)
        os.chown(str(dst), 0, 0)
        dst_hash = _sha256_path(dst)
        if dst_hash != src_hash:
            raise RuntimeError(f"copy hash mismatch: {dst_rel}")
    os.chmod(str(tools_dest), 0o755)
    os.chown(str(tools_dest), 0, 0)
    os.chmod(str(dest), 0o755)
    os.chown(str(dest), 0, 0)
    return dest


def _generate_resume_unit(run_dir: Path) -> str:
    _manifest, state, _auth = _load_persistent_run(run_dir)
    auth = json.loads((run_dir / "authorization.json").read_text(encoding="ascii"))
    digest = auth.get("manifest_digest", "")[:16]
    expected_hashes = auth.get("artifacts_sha256", {})
    libexec = _install_copies(digest, expected_hashes)
    harness_abspath = libexec / "tools" / "validation_harness.py"
    run_dir_esc = shlex.quote(str(run_dir))
    run_dir_py = json.dumps(str(run_dir))
    return textwrap.dedent(f"""\
    [Unit]
    Description=ThinkBook Validation Resume for {state["run_id"]}
    After=multi-user.target
    Before=reboot.target shutdown.target poweroff.target

    [Service]
    Type=oneshot
    User=root
    ExecStartPre=/usr/bin/python3 -I -c 'import json,pathlib as p;d=p.Path({run_dir_py});assert d.is_dir();assert d.stat().st_uid==0'
    ExecStartPre=/usr/bin/python3 -I -c 'import json,pathlib as p;a=json.loads((p.Path({run_dir_py})/"authorization.json").read_text());s=json.loads((p.Path({run_dir_py})/"state.json").read_text());assert a.get("run_id")==s["run_id"]'
    ExecStart=/usr/bin/python3 -I {shlex.quote(str(harness_abspath))} resume {run_dir_esc} --noninteractive
    WorkingDirectory={shlex.quote(str(libexec))}
    Environment=PYTHONUNBUFFERED=1
    RemainAfterExit=no

    [Install]
    WantedBy=multi-user.target
    """)


def _do_install_resume_service(run_dir: Path) -> None:
    import re as _re

    run_dir = _resolve_run_dir(run_dir)
    with _machine_lock(), locked_run(run_dir):
        _verify_authorization(run_dir)
        _manifest, state, _auth = _load_persistent_run(run_dir)
        if state["overall"] not in ("running", "resume_on_boot"):
            raise RuntimeError("run must be running/resume_on_boot to install service")
        unit = _generate_resume_unit(run_dir)
        run_name = _re.sub(r"[^a-zA-Z0-9_.@-]", "_", state["run_id"])
        unit_name = f"thinkbook-validation-{run_name}.service"
        unit_path = f"/etc/systemd/system/{unit_name}"
        print(f"Installing at {unit_path}")
        _run_priv(["/usr/bin/tee", unit_path], input_text=unit)
        _run_priv(["/usr/bin/systemctl", "enable", unit_name])
        print("Resume service installed and enabled.")


def _do_remove_resume_service(run_dir: Path | None = None) -> None:
    if run_dir:
        run_dir = _resolve_run_dir(run_dir)
        with _machine_lock(), locked_run(run_dir):
            state = json.loads((run_dir / "state.json").read_text(encoding="ascii"))
            run_name = re.sub(r"[^a-zA-Z0-9_.@-]", "_", state["run_id"])
            unit_name = f"thinkbook-validation-{run_name}"
    else:
        with _machine_lock():
            unit_name = "thinkbook-validation-"
    systemd_dir = Path("/etc/systemd/system")
    removed_any = False
    for svc in systemd_dir.glob(f"{unit_name}*.service"):
        _run_priv(["/usr/bin/systemctl", "disable", svc.name])
        _run_priv(["/usr/bin/rm", str(svc)])
        removed_any = True
        print(f"Removed {svc.name}")
    if not removed_any:
        print("Resume service not found.")
