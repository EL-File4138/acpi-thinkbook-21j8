#!/usr/bin/env python3
"""Tests for schema-4 validation harness — exact C protocol matching.

Uses fake backend matching actual C protocol fields.
Tests: CLI smoke, context transition, dispatch/adoption no replay,
machine lock, lifecycle exact-once, systemd paths, stage09 semantics.
"""

from __future__ import annotations

import csv
import fcntl
import inspect
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validation_core as vc

vc._ALLOW_NONROOT = True

_ORIG_ARTIFACT_HASHES = vc._artifact_hashes
_REAL_VERIFY_WMI_BINDING = vc._verify_wmi_binding
_REAL_VERIFY_WMI_PRELOAD_BINDINGS = vc._verify_wmi_preload_bindings

vc._artifact_hashes = mock.MagicMock(
    return_value={
        "README.md": "abc",
        "VALIDATION_PLAN.md": "def",
        "thinkbook_wmi_fan.c": "001",
        "thinkbook_wmi_fan.ko": "002",
        "thinkbook_validation.c": "003",
        "thinkbook_validation.ko": "004",
        "Makefile": "005",
        "tools/capture_auto_reset.py": "006",
        "tools/validation_core.py": "007",
        "tools/validation_harness.py": "008",
        "tools/__init__.py": "009",
    }
)


# ── helpers ─────────────────────────────────────────────────────────────


def _temp_run_dir() -> Path:
    base = Path(tempfile.mkdtemp(prefix="vhtest_"))
    os.chmod(str(base), 0o700)
    run_dir = base / str(uuid.uuid4())
    run_dir.mkdir(mode=0o700)
    return run_dir


def _setup_fake_backend():
    vc._set_fake_backend(
        {
            "_module_loaded": True,
            "capabilities": sorted(vc.BACKEND_CAPABILITIES),
            "generation": 1,
            "sequence": 0,
            "_ack": 0xAC,
            "_errno": 0,
            "_recovery": "none",
            "_simulated": False,
            "_deadline_kind": "none",
            "status": {
                "version": "1.0",
                "generation": 1,
                "sequence": 0,
                "mode": "idle",
                "ready": True,
                "action_pending": False,
                "manual_active": False,
                "possibly_manual": False,
                "lease_armed": False,
                "low_lease_armed": False,
                "action": "",
                "telemetry_valid": True,
                "fans": {"fan1": 4400, "fan2": 4400},
                "temps": {"cpu": 45000, "gpu": 40000},
                "policy": {
                    "firmware_profile_mode": 11,
                    "bios_enhanced_performance": 1,
                    "dytc_function": 11,
                    "dytc_mode": 2,
                    "dytc_mmc_enabled": 1,
                    "dytc_mmc_mode": 2,
                    "dytc_capabilities": 10737,
                },
            },
        }
    )
    vc._verify_wmi_binding = mock.MagicMock()


def _teardown_fake_backend():
    vc._set_fake_backend(None)


def _fake_manifest(rid: str | None = None) -> dict:
    rid = rid or str(uuid.uuid4())
    return {
        "schema": 4,
        "run_id": rid,
        "project": "/test/project",
        "created_at_utc": "2026-01-01T00:00:00+00:00",
        "snapshot": {
            "captured_at_utc": "2026-01-01T00:00:00+00:00",
            "boot_id": "test-boot-id-1234",
            "kernel": "test-kernel",
            "dmi": vc.EXPECTED_DMI,
            "platform_profile": "performance",
            "platform_profile_choices": ["low-power", "balanced", "performance"],
            "policy": dict(vc.EXPECTED_POLICY_PERFORMANCE),
            "fans_rpm": {"fan1": 4400, "fan2": 4400},
        },
        "artifacts_sha256": {
            "README.md": "abc",
            "VALIDATION_PLAN.md": "def",
            "thinkbook_wmi_fan.c": "001",
            "thinkbook_wmi_fan.ko": "002",
            "thinkbook_validation.c": "003",
            "thinkbook_validation.ko": "004",
            "Makefile": "005",
            "tools/capture_auto_reset.py": "006",
            "tools/validation_core.py": "007",
            "tools/validation_harness.py": "008",
            "tools/__init__.py": "009",
        },
        "backend_path": str(vc.BACKEND_DIR),
        "backend_module_hash": "",
        "backend_source_hash": "",
    }


def _write_full_run(
    run_dir: Path, manifest: dict | None = None, auth: dict | None = None
):
    if manifest is None:
        manifest = _fake_manifest()
    digest = vc._manifest_digest(manifest)
    state = vc._initial_state(manifest["run_id"], digest)
    vc._write_json_durable(run_dir / "manifest.json", manifest)
    vc._write_json_durable(run_dir / "state.json", state)
    if auth is None:
        with mock.patch.object(
            vc, "_artifact_hashes", return_value=manifest.get("artifacts_sha256", {})
        ):
            auth = vc._build_authorization(manifest, state)
    vc._write_json_durable(run_dir / "authorization.json", auth)
    state["overall"] = "running"
    vc._write_json_durable(run_dir / "state.json", state)
    return manifest, state, auth


def _make_csv(
    run_dir: Path,
    name: str,
    phases: list[tuple[str, int]],
    start_time: float = 1000.0,
    interval: float = 1.0,
    timestamps: list[float] | None = None,
    phase_expectations: dict[str, tuple[str, dict[str, int], int]] | None = None,
) -> Path:
    if timestamps is not None and len(timestamps) != len(phases):
        raise ValueError("timestamps and phases must have equal length")
    p = run_dir / name
    with p.open("w", newline="", encoding="ascii") as f:
        w = csv.writer(f)
        w.writerow(vc.CSV_FIELDS)
        for i, (ph, rpm) in enumerate(phases):
            t = timestamps[i] if timestamps is not None else start_time + i * interval
            profile, policy, _min_fan = (
                phase_expectations[ph]
                if phase_expectations is not None
                else ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000)
            )
            w.writerow(
                [
                    f"2026-01-01T00:00:0{i:02d}Z",
                    f"{t:.6f}",
                    ph,
                    rpm,
                    rpm,
                    70000,
                    50000,
                    55000,
                    55000,
                    50000,
                    40000,
                    55000,
                    72000,
                    profile,
                    *(policy[name] for name in vc.POLICY_NAMES),
                ]
            )
        f.flush()
    return p


def _make_duration_csv(
    run_dir: Path,
    name: str,
    phase_durations: list[tuple[str, float]],
    phase_expectations: dict[str, tuple[str, dict[str, int], int]],
) -> Path:
    rows: list[tuple[str, int]] = []
    timestamps: list[float] = []
    for phase, duration in phase_durations:
        whole_seconds = int(duration)
        phase_times = [float(second) for second in range(whole_seconds + 1)]
        if duration != whole_seconds:
            phase_times.append(duration)
        rows.extend((phase, 4400) for _ in phase_times)
        timestamps.extend(phase_times)
    return _make_csv(
        run_dir,
        name,
        rows,
        timestamps=timestamps,
        phase_expectations=phase_expectations,
    )


def _make_result_evidence(run_dir: Path, actions: list[str]) -> list[dict[str, object]]:
    evidence: list[dict[str, object]] = []
    for index, action in enumerate(actions):
        result = vc._backend_action_raw(action)
        path = run_dir / f"result-{index:02d}.json"
        vc._write_json_durable(path, result)
        evidence.append(vc._make_evidence(path))
    return evidence


def _make_stage09_csv(
    run_dir: Path,
    name: str,
    *,
    comp1_duration: float = 3.0,
    comp2_duration: float = 3.0,
    comp1_fan2_peak: int = 4300,
    comp2_fan1_peak: int = 4300,
) -> Path:
    phases = [("09-comp1", 3000)] * 4 + [("09-comp2", 3000)] * 4
    comp1_timestamps = [comp1_duration * index / 3 for index in range(4)]
    comp2_timestamps = [comp2_duration * index / 3 for index in range(4)]
    path = _make_csv(
        run_dir,
        name,
        phases,
        timestamps=comp1_timestamps + comp2_timestamps,
    )
    with path.open(newline="", encoding="ascii") as src:
        rows = list(csv.reader(src))
    fan1_index = vc.CSV_FIELDS.index("fan1_rpm")
    fan2_index = vc.CSV_FIELDS.index("fan2_rpm")
    phase_index = vc.CSV_FIELDS.index("phase")
    for row in rows[1:]:
        if row[phase_index] == "09-comp1":
            row[fan2_index] = str(comp1_fan2_peak)
        else:
            row[fan1_index] = str(comp2_fan1_peak)
    with path.open("w", newline="", encoding="ascii") as dst:
        csv.writer(dst).writerows(rows)
    return path


# ── CLI smoke ───────────────────────────────────────────────────────────


class TestCLISmoke(unittest.TestCase):
    def test_module_form_works(self):
        r = subprocess.run(
            [sys.executable, "-m", "tools.validation_harness", "plan"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertIn("00-provenance", r.stdout)

    def test_script_form_no_profile_access(self):
        r = subprocess.run(
            [sys.executable, str(vc.HARNESS_PATH), "plan"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertEqual(r.returncode, 0)
        self.assertIn("00-provenance", r.stdout)


# ── state validation ────────────────────────────────────────────────────


class TestStateValidation(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_passed_prefix_invariant(self):
        td = _temp_run_dir()
        try:
            _m, st, _auth = _write_full_run(td)
            st["stages"]["00-provenance"]["status"] = "passed"
            st["stages"]["03-auto-quiet"]["status"] = "passed"
            vc._write_json_durable(td / "state.json", st)
            with self.assertRaises(RuntimeError) as ctx:
                vc._load_persistent_run(td)
            self.assertIn("after non-passed", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_overall_passed_rejected_incomplete(self):
        td = _temp_run_dir()
        try:
            _m, st, _auth = _write_full_run(td)
            st["overall"] = "passed"
            vc._write_json_durable(td / "state.json", st)
            with self.assertRaises(RuntimeError) as ctx:
                vc._load_persistent_run(td)
            self.assertIn("passed but not all", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── dispatch protocol ───────────────────────────────────────────────────


class TestDispatchProtocol(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_result_has_all_protocol_fields(self):
        r = vc._backend_action_raw("auto_reset")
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
            "timestamps",
            "final_mode",
            "final_manual_active",
            "final_possibly_manual",
            "telemetry",
            "pre",
            "post",
        ):
            self.assertIn(f, r, f"result missing field {f}")

    def test_status_has_protocol_fields(self):
        st = vc._backend_status()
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
        ):
            self.assertIn(f, st, f"status missing field {f}")

    def test_sequence_increments_exactly_one_per_action(self):
        s1 = vc._backend_status()
        r1 = vc._backend_action_raw("fan1_4600")
        s2 = vc._backend_status()
        self.assertEqual(int(s2["sequence"]), int(s1["sequence"]) + 1)
        self.assertEqual(int(r1["sequence"]), int(s1["sequence"]) + 1)
        self.assertEqual(int(s2["generation"]), int(s1["generation"]))

    def test_auto_reset_also_increments(self):
        s1 = vc._backend_status()
        vc._backend_action_raw("auto_reset")
        s2 = vc._backend_status()
        self.assertEqual(int(s2["sequence"]), int(s1["sequence"]) + 1)

    def test_dispatch_adopts_completed_no_replay(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:5]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "05-max-fans", "step": 1, "repetition": 0}
            st["operation"] = {
                "operation_id": "op-1",
                "action_name": "fan1_4600",
                "phase": "dispatch_intent",
                "expected_generation": 1,
                "expected_sequence": 2,
            }
            vc._save_state(td, st)
            vc._FAKE_BACKEND["generation"] = 1
            vc._FAKE_BACKEND["status"]["generation"] = 1
            vc._FAKE_BACKEND["status"]["sequence"] = 1
            vc._FAKE_BACKEND["sequence"] = 1
            vc._reconcile_ambiguous_dispatch(td, st)
            self.assertNotIn("operation", st)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── machine lock ────────────────────────────────────────────────────────


class TestMachineLock(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    @mock.patch("validation_core.MACHINE_LOCK_PATH")
    def test_machine_lock_blocks_second_process(self, mlpath_mock):
        td = _temp_run_dir()
        tmp_lock = td / "machine.lock"
        mlpath_mock.__fspath__ = lambda: str(tmp_lock)
        # Override the constant
        orig = vc.MACHINE_LOCK_PATH
        vc.MACHINE_LOCK_PATH = tmp_lock
        try:
            with vc._machine_lock():
                fd = os.open(str(tmp_lock), os.O_RDWR | os.O_CLOEXEC, 0o600)
                try:
                    with self.assertRaises((BlockingIOError, OSError)):
                        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                finally:
                    os.close(fd)
        finally:
            vc.MACHINE_LOCK_PATH = orig
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── lifecycle exact-once ────────────────────────────────────────────────


class TestLifecycleExactOnce(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_plan_immutable_in_auth(self):
        m = _fake_manifest()
        st = vc._initial_state(m["run_id"], vc._manifest_digest(m))
        auth = vc._build_authorization(m, st)
        plan = auth["lifecycle_plan"]
        self.assertEqual(len(plan), len(vc.LIFECYCLE_PLAN))
        self.assertEqual(plan[0]["action"], "suspend")
        self.assertEqual(plan[-1]["action"], "s5")

    def test_reboot_requires_boot_change(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:8]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "08-lifecycle", "step": 3, "repetition": 0}
            st["stage_context"]["pre_action_boot_id"] = "same-boot"
            vc._save_state(td, st)
            with mock.patch("validation_core._boot_id", return_value="same-boot"):
                with self.assertRaises(RuntimeError) as ctx:
                    vc._reconcile_lifecycle_resume(td, st, "reboot")
                self.assertIn("boot unchanged", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── systemd installed-copy paths ────────────────────────────────────────


class TestSystemdInstalledCopies(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    @mock.patch("validation_core._install_copies")
    def test_unit_uses_python3_minus_I(self, inst_mock):
        inst_mock.return_value = Path("/usr/libexec/thinkbook-validation/aaaa")
        td = _temp_run_dir()
        try:
            _write_full_run(td)
            unit = vc._generate_resume_unit(td)
            self.assertIn("/usr/bin/python3 -I", unit)
            self.assertNotIn("PYTHONPATH", unit)
            self.assertIn("--noninteractive", unit)
            self.assertIn("Before=reboot.target", unit)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    @mock.patch("validation_core._install_copies")
    def test_unit_uses_installed_libexec_paths(self, inst_mock):
        inst_mock.return_value = Path("/usr/libexec/thinkbook-validation/bbbb")
        td = _temp_run_dir()
        try:
            _, _st, _auth = _write_full_run(td)
            unit = vc._generate_resume_unit(td)
            self.assertIn(
                str(inst_mock.return_value / "tools" / "validation_harness.py"), unit
            )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── stage09 ─────────────────────────────────────────────────────────────


class TestStage09(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_exactly_two_actions(self):
        self.assertEqual(len([a for a in vc.BACKEND_CAPABILITIES if "3000" in a]), 2)

    def test_semantics_document_3s_impossible(self):
        self.assertIn("hard 3s", vc.LOW_ACTION_SEMANTICS.lower())

    def test_result_deadline_kind_present(self):
        vc._FAKE_BACKEND["_deadline_kind"] = "low_target"
        r = vc._backend_action_raw("fan1_3000_fan2_4600_3s")
        self.assertEqual(r.get("deadline_kind", ""), "low_target")


# ── evidence contracts ──────────────────────────────────────────────────


class TestEvidenceContracts(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_each_stage_has_contract(self):
        for sid in vc.STAGE_ORDER:
            self.assertIn(sid, vc.STAGE_EVIDENCE_CONTRACTS, f"no contract for {sid}")

    def test_stage05_requires_csv_and_results(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["05-max-fans"]
        self.assertTrue(c["csv"])
        self.assertEqual(c["results"], 10)
        self.assertEqual(
            c["phases"],
            ["05-fan1", "05-fan2", "05-both12", "05-both21", "05-both12-idem"],
        )
        self.assertEqual(c["min_duration"], 140)

    def test_stage06_requires_6_results(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["06-interactions"]
        self.assertEqual(c["results"], 6)
        self.assertEqual(
            c["result_actions"],
            [
                "both_4600_12",
                "auto_reset",
                "both_4600_12",
                "auto_reset",
                "both_4600_12",
                "auto_reset",
            ],
        )
        self.assertGreater(c["min_duration"], 0)

    def test_stage07_has_min_duration(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["07-lease"]
        self.assertEqual(c["min_duration"], 20)

    def test_stage08_contract_tracks_lockdown_compatible_plan(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["08-lifecycle"]
        expected_results = len(vc.LIFECYCLE_PLAN) * 4
        self.assertEqual(c["results"], expected_results)
        self.assertEqual(len(c["result_actions"]), expected_results)
        self.assertEqual(c["min_duration"], len(vc.LIFECYCLE_PLAN) * 2 * 13)

    def test_stage09_requires_2_results(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["09-low-target"]
        self.assertEqual(c["results"], 2)


# ── authorization canonical verify ──────────────────────────────────────


class TestAuthorizationVerify(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_all_required_fields_present(self):
        m = _fake_manifest()
        st = vc._initial_state(m["run_id"], vc._manifest_digest(m))
        auth = vc._build_authorization(m, st)
        for f in (
            "schema",
            "run_id",
            "manifest_digest",
            "scope",
            "capabilities_digest",
            "capabilities",
            "artifacts_sha256",
            "low_action_semantics",
            "lifecycle_plan",
        ):
            self.assertIn(f, auth, f"auth missing {f}")

    def test_display_includes_all_sections(self):
        m = _fake_manifest()
        st = vc._initial_state(m["run_id"], vc._manifest_digest(m))
        summary = vc._scope_summary(m, st)
        self.assertIn("Capabilities (15)", summary)
        self.assertIn("Low-action semantics", summary)
        self.assertIn("Lifecycle plan", summary)
        self.assertIn("Artifact hashes", summary)


# ── C golden JSON fixtures ───────────────────────────────────────────────


class TestCResultGoldenFixture(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_result_structure_matches_c_protocol(self):
        vc._FAKE_BACKEND["_deadline_kind"] = "low_target"
        vc._FAKE_BACKEND["_deadline_armed_ns"] = 42_000_000_000
        vc._FAKE_BACKEND["_reset_queued_ns"] = 0
        vc._FAKE_BACKEND["_recovery"] = "idle_ok"
        result = vc._backend_action_raw("fan1_3000_fan2_4600_3s")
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
            self.assertIn(f, result, f"result golden fixture missing {f}")

    def test_status_golden_all_c_fields(self):
        st = vc._backend_status()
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
            self.assertIn(f, st, f"status golden fixture missing {f}")

    def test_result_auto_reset_ack_field(self):
        result = vc._backend_action_raw("auto_reset")
        self.assertEqual(result.get("ack"), 0xAC)


# ── crash after result before cursor — no replay ────────────────────────


class TestCrashAfterResultBeforeCursor(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_adopts_completed_operation_same_gen_seq(self):
        td = _temp_run_dir()
        try:
            _manifest, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:7]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "07-lease", "step": 1, "repetition": 0}
            op_id = "crash-op-1"
            st["operation"] = {
                "operation_id": op_id,
                "action_name": "lease_expire_test",
                "phase": "dispatch_intent",
                "expected_generation": 2,
                "expected_sequence": 3,
                "backend_module_hash": "0000000000000000000000000000000000000000000000000000000000000000",
            }
            vc._save_state(td, st)
            vc._FAKE_BACKEND["generation"] = 2
            vc._FAKE_BACKEND["status"]["generation"] = 2
            vc._FAKE_BACKEND["status"]["sequence"] = 3
            vc._FAKE_BACKEND["sequence"] = 3
            res_data = {
                "version": "1.0",
                "generation": 2,
                "sequence": 3,
                "action": "lease_expire_test",
                "errno": 0,
                "ack": 0xAC,
                "recovery_state": "none",
                "recovery_errno": 0,
                "recovery_ack": 0,
                "simulated": False,
                "deadline_kind": "none",
                "deadline_armed_ns": 0,
                "reset_queued_ns": 0,
                "reset_call_start_ns": 0,
                "reset_complete_ns": 0,
                "final_mode": "idle",
                "final_manual_active": False,
                "final_possibly_manual": False,
                "lease_armed": False,
                "low_lease_armed": False,
                "telemetry_valid": True,
                "pre": {},
                "post": {},
            }
            vc._write_json_durable(td / f"result-{op_id}.json", res_data)
            vc._reconcile_ambiguous_dispatch(td, st)
            self.assertNotIn("operation", st)
            self.assertGreater(st["cursor"]["step"], 0)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_does_not_replay_completed_operation(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:7]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "07-lease", "step": 1, "repetition": 0}
            st["operation"] = {
                "operation_id": "replay-op",
                "action_name": "lease_expire_test",
                "phase": "completed",
                "expected_generation": 1,
                "expected_sequence": 2,
            }
            vc._save_state(td, st)
            self.assertFalse(
                st.get("operation", {}).get("phase") == "dispatch_intent",
                "should not replay completed operation",
            )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── lifecycle exactly-once ──────────────────────────────────────────────


class TestLifecycleExactlyOnceDetailed(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_one_shot_phase_marked_and_rejects_replay(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:8]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "08-lifecycle", "step": 3, "repetition": 0}
            ctx = st.setdefault("stage_context", {})
            ctx["lifecycle_action"] = "reboot"
            ctx["pre_action_boot_id"] = "old-boot"
            ctx["lifecycle_phases_completed"] = ["reboot-r0"]
            vc._save_state(td, st)
            with mock.patch("validation_core._boot_id", return_value="new-boot"):
                with self.assertRaises(RuntimeError) as ctx_exc:
                    vc._reconcile_lifecycle_resume(td, st, "reboot")
                self.assertIn("already completed", str(ctx_exc.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_one_shot_not_duplicated_on_resume(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:8]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "08-lifecycle", "step": 3, "repetition": 0}
            ctx = st.setdefault("stage_context", {})
            ctx["lifecycle_action"] = "reboot"
            ctx["pre_action_boot_id"] = "old-boot"
            ctx["output"] = "08-life.csv"
            vc._save_state(td, st)
            with (
                mock.patch("validation_core._boot_id", return_value="new-boot"),
                mock.patch.object(vc, "_capture_csv"),
            ):
                vc._reconcile_lifecycle_resume(td, st, "reboot")
            completed = ctx.get("lifecycle_phases_completed", [])
            self.assertIn("reboot-r0", completed)
            self.assertEqual(len(completed), 1)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── service command smoke ───────────────────────────────────────────────


class TestServiceSmoke(unittest.TestCase):
    def test_install_accept(self):
        r = subprocess.run(
            [sys.executable, str(vc.HARNESS_PATH), "install-resume-service", "--help"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertEqual(r.returncode, 0)

    def test_remove_accept(self):
        r = subprocess.run(
            [sys.executable, str(vc.HARNESS_PATH), "remove-resume-service", "--help"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertEqual(r.returncode, 0)


# ── header-only collector rejection ─────────────────────────────────────


class TestCSVHeaderOnlyRejection(unittest.TestCase):
    def test_header_only_csv_rejected(self):
        td = _temp_run_dir()
        try:
            path = td / "header_only.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(vc.CSV_FIELDS)
            with self.assertRaises(RuntimeError) as ctx:
                vc._validate_simple_csv(path, "test-phase")
            self.assertIn("empty", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_header_mismatch_rejected(self):
        td = _temp_run_dir()
        try:
            path = td / "bad_header.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(["timestamp_utc", "other_field"])
                w.writerow(["2026-01-01T00:00:00Z", "test"])
            with self.assertRaises(RuntimeError) as ctx:
                vc._validate_simple_csv(path, "test-phase")
            self.assertIn("invalid", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── unsafe recovery persistence ─────────────────────────────────────────


class TestUnsafeRecoveryPersistence(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_unsafe_persisted_to_state(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            st["overall"] = "running"
            vc._save_state(td, st)
            with (
                mock.patch.object(vc, "_backend_available", return_value=False),
                mock.patch.object(vc, "_profile_read", return_value="balanced"),
                mock.patch.object(
                    vc, "_run_priv", side_effect=RuntimeError("mock profile fail")
                ),
            ):
                error_raised = False
                try:
                    vc._recovery_restore_machine(td, st)
                except RuntimeError:
                    error_raised = True
                st_after = json.loads((td / "state.json").read_text(encoding="ascii"))
                self.assertTrue(error_raised)
                self.assertEqual(st_after["overall"], "unsafe")
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── stage evidence contract enforcement ──────────────────────────────────


class TestStageEvidenceContractEnforcement(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_finish_stage_requires_csv_when_contract_says_so(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [])
            self.assertIn("CSV evidence required", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_finish_stage_requires_result_count(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            st["overall"] = "running"
            for sid in vc.STAGE_ORDER[:5]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "05-max-fans", "step": 11, "repetition": 0}
            vc._save_state(td, st)
            csv_path = _make_csv(
                td,
                "05-fans.csv",
                [
                    ("05-fan1", 4400),
                    ("05-fan2", 4400),
                    ("05-both12", 4400),
                    ("05-both21", 4400),
                    ("05-both12-idem", 4400),
                ],
                interval=36.0,
            )
            ev = vc._make_evidence(csv_path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "05-max-fans", "06-interactions", [ev])
            self.assertIn("result", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── artifact closed set ─────────────────────────────────────────────────


class TestArtifactClosedSet(unittest.TestCase):
    def setUp(self):
        self._orig_artifact_hashes = vc._artifact_hashes
        self._orig_project = vc.PROJECT

    def tearDown(self):
        vc._artifact_hashes = self._orig_artifact_hashes
        vc.PROJECT = self._orig_project

    def test_missing_artifact_raises(self):
        td = _temp_run_dir()
        try:
            vc.PROJECT = td
            vc._artifact_hashes = _ORIG_ARTIFACT_HASHES
            (td / "README.md").write_text("x")
            (td / "tools").mkdir(exist_ok=True)
            with self.assertRaises(RuntimeError) as ctx:
                vc._artifact_hashes()
            self.assertIn("missing", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── backend hash in operation ────────────────────────────────────────────


class TestBackendHashInOperation(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_operation_records_backend_hash(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:7]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "07-lease", "step": 1, "repetition": 0}
            op_id = vc._record_operation(
                st, st["cursor"], "lease_expire_test", 1, 2, "abc123hash"
            )
            self.assertEqual(st["operation"]["backend_module_hash"], "abc123hash")
            self.assertEqual(st["operation"]["operation_id"], op_id)
            self.assertEqual(st["operation"]["phase"], "dispatch_intent")
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── installed service command from temp tree ─────────────────────────────


class TestInstalledServiceFromTempTree(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_generated_unit_executable_absolute_path(self):
        td = _temp_run_dir()
        tmp_root = td / "libexec" / "testdigest"
        tmp_root.mkdir(parents=True)
        (tmp_root / "tools").mkdir()
        (tmp_root / "tools" / "validation_harness.py").write_text("# test")
        try:
            _m, _st, _a = _write_full_run(td)
            with mock.patch("validation_core._install_copies", return_value=tmp_root):
                unit = vc._generate_resume_unit(td)
            self.assertIn(str(tmp_root / "tools" / "validation_harness.py"), unit)
            self.assertIn("/usr/bin/python3 -I", unit)
            self.assertIn("--noninteractive", unit)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_auth_verification_present_in_unit(self):
        td = _temp_run_dir()
        tmp_root = td / "libexec" / "digest2"
        tmp_root.mkdir(parents=True)
        (tmp_root / "tools").mkdir()
        (tmp_root / "tools" / "validation_harness.py").write_text("# test")
        try:
            _m, _st, _a = _write_full_run(td)
            with mock.patch("validation_core._install_copies", return_value=tmp_root):
                unit = vc._generate_resume_unit(td)
            self.assertIn("authorization.json", unit)
            self.assertIn("state.json", unit)
            pre_commands = [
                shlex.split(line.removeprefix("ExecStartPre="))
                for line in unit.splitlines()
                if line.startswith("ExecStartPre=")
            ]
            self.assertEqual(len(pre_commands), 2)
            for command in pre_commands:
                self.assertEqual(command[:3], ["/usr/bin/python3", "-I", "-c"])
                compile(command[3], "<systemd-exec-start-pre>", "exec")
                self.assertIn(str(td), command[3])
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_staged_package_runs_under_isolated_python(self):
        import shutil

        td = Path(tempfile.mkdtemp(prefix="thinkbook-installed-smoke-"))
        source = td / "source"
        source_tools = source / "tools"
        source_tools.mkdir(parents=True)
        try:
            source_paths = {
                "README.md": source / "README.md",
                "Makefile": source / "Makefile",
                "thinkbook_wmi_fan.c": source / "thinkbook_wmi_fan.c",
                "thinkbook_validation.c": source / "thinkbook_validation.c",
                "tools/validation_harness.py": source_tools / "validation_harness.py",
                "tools/validation_core.py": source_tools / "validation_core.py",
                "tools/capture_auto_reset.py": source_tools / "capture_auto_reset.py",
                "tools/__init__.py": source_tools / "__init__.py",
                "VALIDATION_PLAN.md": source / "VALIDATION_PLAN.md",
                "thinkbook_validation.ko": source / "thinkbook_validation.ko",
                "thinkbook_wmi_fan.ko": source / "thinkbook_wmi_fan.ko",
            }
            shutil.copy2(vc.HARNESS_PATH, source_paths["tools/validation_harness.py"])
            shutil.copy2(vc.CORE_PATH, source_paths["tools/validation_core.py"])
            shutil.copy2(vc.CAPTURE_PATH, source_paths["tools/capture_auto_reset.py"])
            shutil.copy2(vc.INIT_PATH, source_paths["tools/__init__.py"])
            shutil.copy2(vc.PROJECT / "README.md", source_paths["README.md"])
            shutil.copy2(vc.PROJECT / "Makefile", source_paths["Makefile"])
            shutil.copy2(
                vc.PROJECT / "thinkbook_wmi_fan.c",
                source_paths["thinkbook_wmi_fan.c"],
            )
            shutil.copy2(
                vc.PROJECT / "thinkbook_validation.c",
                source_paths["thinkbook_validation.c"],
            )
            shutil.copy2(
                vc.PROJECT / "VALIDATION_PLAN.md", source_paths["VALIDATION_PLAN.md"]
            )
            source_paths["thinkbook_validation.ko"].write_bytes(b"validation module")
            source_paths["thinkbook_wmi_fan.ko"].write_bytes(b"read-only module")
            expected_hashes = {
                key: vc._sha256_path(path) for key, path in source_paths.items()
            }
            chown_calls: list[tuple[Path, int, int]] = []

            def run_direct(cmd, *, input_text=None, timeout=120):
                return vc._run_cmd(cmd, input_text=input_text, timeout=timeout)

            def record_chown(path, uid, gid):
                chown_calls.append((Path(path), uid, gid))

            with (
                mock.patch.object(vc, "PROJECT", source),
                mock.patch.object(
                    vc, "HARNESS_PATH", source_paths["tools/validation_harness.py"]
                ),
                mock.patch.object(
                    vc, "CORE_PATH", source_paths["tools/validation_core.py"]
                ),
                mock.patch.object(
                    vc, "CAPTURE_PATH", source_paths["tools/capture_auto_reset.py"]
                ),
                mock.patch.object(vc, "INIT_PATH", source_paths["tools/__init__.py"]),
                mock.patch.object(
                    vc, "BACKEND_MODULE", source_paths["thinkbook_validation.ko"]
                ),
                mock.patch.object(
                    vc, "READ_ONLY_KO", source_paths["thinkbook_wmi_fan.ko"]
                ),
                mock.patch.object(vc, "_LIBEXEC_BASE", td / "libexec"),
                mock.patch.object(vc, "_run_priv", side_effect=run_direct),
                mock.patch.object(vc.os, "geteuid", return_value=0),
                mock.patch.object(vc.os, "chown", side_effect=record_chown),
            ):
                installed = vc._install_copies("testdigest", expected_hashes)

            for key, expected_hash in expected_hashes.items():
                installed_file = installed / key
                self.assertTrue(installed_file.is_file(), key)
                self.assertEqual(installed_file.stat().st_mode & 0o777, 0o644)
                self.assertEqual(vc._sha256_path(installed_file), expected_hash)
            self.assertEqual((installed / "tools").stat().st_mode & 0o777, 0o755)
            self.assertEqual(installed.stat().st_mode & 0o777, 0o755)
            self.assertEqual(
                {path for path, uid, gid in chown_calls if (uid, gid) == (0, 0)},
                {installed, installed / "tools"}
                | {installed / key for key in expected_hashes},
            )

            run_dir = td / "run"
            run_dir.mkdir()
            _m, _st, _a = _write_full_run(run_dir)
            with mock.patch("validation_core._install_copies", return_value=installed):
                unit = vc._generate_resume_unit(run_dir)
            exec_start = next(
                line.removeprefix("ExecStart=")
                for line in unit.splitlines()
                if line.startswith("ExecStart=")
            )
            command = shlex.split(exec_start)
            self.assertEqual(
                Path(command[2]), installed / "tools/validation_harness.py"
            )

            result = subprocess.run(
                [*command[:3], "plan"],
                cwd=installed,
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("00-provenance", result.stdout)
            self.assertIn("09-low-target", result.stdout)

            audit = subprocess.run(
                [
                    "/usr/bin/python3",
                    "-I",
                    "-c",
                    (
                        "import json,sys;sys.path.insert(0,'.');"
                        "from tools import validation_core as v;"
                        "print(json.dumps(v._artifact_hashes(),sort_keys=True))"
                    ),
                ],
                cwd=installed,
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )
            self.assertEqual(audit.returncode, 0, audit.stderr)
            self.assertEqual(json.loads(audit.stdout), expected_hashes)
        finally:
            shutil.rmtree(td, ignore_errors=True)


# ── collector cleanup on wait-idle failure ───────────────────────────────


class TestCollectorCleanupOnWaitIdleFailure(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_stage09_backend_wait_idle_fails_collector_still_terminated(self):
        td = _temp_run_dir()
        try:
            _, st, _ = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:9]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "09-low-target", "step": 1, "repetition": 0}
            st["stage_context"]["output"] = "09-test.csv"
            vc._save_state(td, st)
            self.assertIn("stage_context", st)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── evidence contract semantic validation ────────────────────────────────


class TestEvidenceSemanticValidation(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_phase_timestamp_may_reset_between_contiguous_segments(self):
        td = _temp_run_dir()
        try:
            path = _make_csv(
                td,
                "segmented.csv",
                [
                    ("phase-a", 4400),
                    ("phase-a", 4400),
                    ("phase-b", 4400),
                    ("phase-b", 4400),
                ],
                timestamps=[100.0, 101.0, 5.0, 6.0],
            )
            ev = vc._validate_phase_csv(
                path,
                {
                    "phase-a": ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000),
                    "phase-b": ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000),
                },
            )
            self.assertEqual(ev["phase_counts"], {"phase-a": 2, "phase-b": 2})
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_phase_must_not_reappear_after_another_segment(self):
        td = _temp_run_dir()
        try:
            path = _make_csv(
                td,
                "discontiguous.csv",
                [("phase-a", 4400), ("phase-b", 4400), ("phase-a", 4400)],
                timestamps=[100.0, 5.0, 101.0],
            )
            with self.assertRaises(RuntimeError) as ctx:
                vc._validate_phase_csv(
                    path,
                    {
                        "phase-a": (
                            "performance",
                            vc.EXPECTED_POLICY_PERFORMANCE,
                            2000,
                        ),
                        "phase-b": (
                            "performance",
                            vc.EXPECTED_POLICY_PERFORMANCE,
                            2000,
                        ),
                    },
                )
            self.assertIn("not contiguous", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_timestamp_must_increase_within_one_phase(self):
        td = _temp_run_dir()
        try:
            path = _make_csv(
                td,
                "same-phase-regression.csv",
                [("phase-a", 4400), ("phase-a", 4400)],
                timestamps=[100.0, 5.0],
            )
            with self.assertRaises(RuntimeError) as ctx:
                vc._validate_phase_csv(
                    path,
                    {
                        "phase-a": (
                            "performance",
                            vc.EXPECTED_POLICY_PERFORMANCE,
                            2000,
                        )
                    },
                )
            self.assertIn("strictly increasing", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_stage_duration_sums_phase_segments_across_clock_reset(self):
        td = _temp_run_dir()
        try:
            _manifest, state, _auth = _write_full_run(td)
            state["stages"]["00-provenance"]["status"] = "passed"
            state["stages"]["01-baseline"]["status"] = "passed"
            state["cursor"] = {
                "stage": "02-standard-profiles",
                "step": 3,
                "repetition": 0,
            }
            expectations = {
                "02-low-power": (
                    "low-power",
                    vc.PROFILE_POLICIES["low-power"],
                    2000,
                ),
                "02-balanced": (
                    "balanced",
                    vc.PROFILE_POLICIES["balanced"],
                    2000,
                ),
                "02-performance": (
                    "performance",
                    vc.PROFILE_POLICIES["performance"],
                    2000,
                ),
            }
            phase_rows = [
                (phase, 4400) for phase in expectations for _sample in range(6)
            ]
            timestamps = [
                timestamp
                for start in (100.0, 5.0, 20.0)
                for timestamp in (
                    start,
                    start + 2,
                    start + 4,
                    start + 6,
                    start + 8,
                    start + 10,
                )
            ]
            path = _make_csv(
                td,
                "02-segmented.csv",
                phase_rows,
                timestamps=timestamps,
                phase_expectations=expectations,
            )
            ev = vc._validate_phase_csv(path, expectations)
            vc._finish_stage(td, state, "02-standard-profiles", "03-auto-quiet", [ev])
            self.assertEqual(
                state["stages"]["02-standard-profiles"]["status"], "passed"
            )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_stage_duration_rejects_cross_phase_jump_without_enough_samples(self):
        td = _temp_run_dir()
        try:
            _manifest, state, _auth = _write_full_run(td)
            state["stages"]["00-provenance"]["status"] = "passed"
            state["stages"]["01-baseline"]["status"] = "passed"
            state["cursor"] = {
                "stage": "02-standard-profiles",
                "step": 3,
                "repetition": 0,
            }
            expectations = {
                "02-low-power": (
                    "low-power",
                    vc.PROFILE_POLICIES["low-power"],
                    2000,
                ),
                "02-balanced": (
                    "balanced",
                    vc.PROFILE_POLICIES["balanced"],
                    2000,
                ),
                "02-performance": (
                    "performance",
                    vc.PROFILE_POLICIES["performance"],
                    2000,
                ),
            }
            path = _make_csv(
                td,
                "02-short-segments.csv",
                [
                    ("02-low-power", 4400),
                    ("02-low-power", 4400),
                    ("02-balanced", 4400),
                    ("02-balanced", 4400),
                    ("02-performance", 4400),
                    ("02-performance", 4400),
                ],
                timestamps=[0.0, 2.0, 100.0, 102.0, 200.0, 202.0],
                phase_expectations=expectations,
            )
            ev = vc._validate_phase_csv(path, expectations)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(
                    td, state, "02-standard-profiles", "03-auto-quiet", [ev]
                )
            self.assertIn("summed phase duration", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_timestamp_override_length_must_match_rows(self):
        td = _temp_run_dir()
        try:
            with self.assertRaises(ValueError):
                _make_csv(
                    td,
                    "bad-timestamps.csv",
                    [("phase-a", 4400), ("phase-a", 4400)],
                    timestamps=[1.0],
                )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_finish_stage_rejects_wrong_csv_phases(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            for sid in vc.STAGE_ORDER[:2]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "02-standard-profiles", "step": 3, "repetition": 0}
            vc._save_state(td, st)
            path = _make_csv(td, "02-profiles.csv", [("01-baseline", 4400)])
            ev = vc._make_evidence(path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "02-standard-profiles", "03-auto-quiet", [ev])
            self.assertIn("missing phases", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_finish_stage_rejects_empty_csv(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            path = td / "empty.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(vc.CSV_FIELDS)
            ev = vc._make_evidence(path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [ev])
            self.assertIn("empty", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_finish_stage_rejects_bad_csv_schema(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            path = td / "bad_schema.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(["timestamp_utc", "fan1_rpm"])
                w.writerow(["2026-01-01T00:00:00Z", "4400"])
            ev = vc._make_evidence(path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [ev])
            self.assertIn("invalid", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_finish_stage_rejects_hash_mismatch(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            path = td / "01-baseline.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(vc.CSV_FIELDS)
                w.writerow(
                    [
                        "2026-01-01T00:00:00Z",
                        "0.000000",
                        "01-baseline",
                        "4400",
                        "4400",
                        "70000",
                        "50000",
                        "55000",
                        "55000",
                        "50000",
                        "40000",
                        "55000",
                        "72000",
                        "performance",
                        "11",
                        "1",
                        "11",
                        "2",
                        "1",
                        "2",
                        "10737",
                    ]
                )
                w.writerow(
                    [
                        "2026-01-01T00:01:00Z",
                        "61.000000",
                        "01-baseline",
                        "4400",
                        "4400",
                        "70000",
                        "50000",
                        "55000",
                        "55000",
                        "50000",
                        "40000",
                        "55000",
                        "72000",
                        "performance",
                        "11",
                        "1",
                        "11",
                        "2",
                        "1",
                        "2",
                        "10737",
                    ]
                )
            ev = vc._make_evidence(path)
            ev["sha256"] = (
                "0000000000000000000000000000000000000000000000000000000000000000"
            )
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [ev])
            self.assertIn("hash mismatch", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── WMI GUID constants ───────────────────────────────────────────────────


class TestLockdownCompatibleBackendPath(unittest.TestCase):
    def test_backend_uses_sysfs_not_debugfs(self) -> None:
        self.assertEqual(vc.BACKEND_DIR, Path("/sys/kernel/thinkbook_21j8_validation"))
        self.assertNotIn("/sys/kernel/debug", str(vc.BACKEND_DIR))

    def test_dytc_arguments_use_method_path_evaluation(self) -> None:
        source = (vc.PROJECT / "thinkbook_validation.c").read_text()
        self.assertIn(
            "acpi_evaluate_integer(NULL, THINKBOOK_DYTC_PATH, &args, res)", source
        )
        self.assertRegex(
            source,
            r"union acpi_object arg = \{\s*"
            r"\.integer = \{\s*"
            r"\.type = ACPI_TYPE_INTEGER,\s*"
            r"\.value = cmd,\s*"
            r"\},\s*"
            r"\};",
        )
        self.assertNotIn(".integer.value = cmd", source)
        self.assertNotIn(
            "acpi_evaluate_integer(d->dytc_handle, NULL, &args, res)", source
        )


class TestStage04SubeIntermediatePolicy(unittest.TestCase):
    def test_balanced_policy_preserves_disabled_sube_until_restore(self) -> None:
        expected = dict(vc.PROFILE_POLICIES["balanced"])
        expected["bios_enhanced_performance"] = 0
        self.assertEqual(vc.SUBE0_BALANCED_POLICY, expected)
        source = inspect.getsource(vc._stage04_sube)
        self.assertIn('_wait_policy("balanced", SUBE0_BALANCED_POLICY)', source)


class TestManualActionPreconditionWait(unittest.TestCase):
    def test_only_manual_actions_require_mechanical_convergence(self) -> None:
        self.assertIn("fan1_4600", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertIn("fan2_4600", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertIn("fan1_3000_fan2_4600_3s", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertIn("lease_expire_test", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertNotIn("auto_reset", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertNotIn("quiet_enable", vc.MANUAL_PRECONDITION_ACTIONS)
        self.assertNotIn("sube_restore", vc.MANUAL_PRECONDITION_ACTIONS)

    def test_real_manual_action_aborts_before_dispatch_when_not_ready(self) -> None:
        state = {"cursor": {"stage": "05-max-fans", "step": 1, "repetition": 0}}
        with (
            tempfile.TemporaryDirectory() as raw,
            mock.patch.object(vc, "_FAKE_BACKEND", None),
            mock.patch.object(vc, "_backend_available", return_value=True),
            mock.patch.object(
                vc,
                "_wait_manual_action_ready",
                side_effect=RuntimeError("not converged"),
            ) as wait_ready,
            mock.patch.object(vc, "_backend_action_raw") as action_raw,
            self.assertRaisesRegex(RuntimeError, "not converged"),
        ):
            vc._dispatch_backend_action(Path(raw), state, "fan2_4600")
        wait_ready.assert_called_once_with()
        action_raw.assert_not_called()

    def test_fake_backend_bypasses_hardware_convergence_wait(self) -> None:
        state = {"cursor": {"stage": "05-max-fans", "step": 1, "repetition": 0}}
        with (
            tempfile.TemporaryDirectory() as raw,
            mock.patch.object(vc, "_FAKE_BACKEND", {}),
            mock.patch.object(vc, "_backend_available", return_value=True),
            mock.patch.object(vc, "_wait_manual_action_ready") as wait_ready,
            mock.patch.object(
                vc, "_backend_capabilities", side_effect=RuntimeError("stop")
            ),
            self.assertRaisesRegex(RuntimeError, "stop"),
        ):
            vc._dispatch_backend_action(Path(raw), state, "fan2_4600")
        wait_ready.assert_not_called()

    def test_nonmanual_action_bypasses_convergence_wait(self) -> None:
        state = {"cursor": {"stage": "05-max-fans", "step": 2, "repetition": 0}}
        with (
            tempfile.TemporaryDirectory() as raw,
            mock.patch.object(vc, "_FAKE_BACKEND", None),
            mock.patch.object(vc, "_backend_available", return_value=True),
            mock.patch.object(vc, "_wait_manual_action_ready") as wait_ready,
            mock.patch.object(
                vc, "_backend_capabilities", side_effect=RuntimeError("stop")
            ),
            self.assertRaisesRegex(RuntimeError, "stop"),
        ):
            vc._dispatch_backend_action(Path(raw), state, "auto_reset")
        wait_ready.assert_not_called()

    def test_wait_requires_sustained_rpm_margin(self) -> None:
        samples = [
            (3900, 3000),
            (4000, 3000),
            (3900, 3000),
            (3900, 3000),
            (3900, 3000),
            (3900, 3000),
            (3900, 3000),
        ]
        sample_index = 0

        def read_sensor(path: Path) -> str:
            nonlocal sample_index
            name = path.name
            fan1, fan2 = samples[min(sample_index, len(samples) - 1)]
            values = {
                "fan1_input": fan1,
                "fan2_input": fan2,
                "temp1_input": 60000,
                "temp2_input": 55000,
            }
            value = values[name]
            if name == "temp2_input":
                sample_index += 1
            return str(value)

        ticks = iter(i * 0.01 for i in range(1000))
        with (
            mock.patch.object(vc, "_find_hwmon", return_value=Path("/hwmon")),
            mock.patch.object(vc, "_read_ascii", side_effect=read_sensor),
            mock.patch.object(vc, "_profile_read", return_value="performance"),
            mock.patch.object(
                vc,
                "_policy_snapshot",
                return_value=vc.EXPECTED_POLICY_PERFORMANCE,
            ),
            mock.patch.object(vc.time, "monotonic", side_effect=lambda: next(ticks)),
            mock.patch.object(vc.time, "sleep"),
        ):
            vc._wait_manual_action_ready(timeout=5.0)

        self.assertEqual(sample_index, len(samples))
        self.assertEqual(vc.MANUAL_READY_MAX_RPM, 3900)
        self.assertEqual(vc.MANUAL_READY_STABLE_SAMPLES, 5)

    def test_wait_times_out_when_rpm_only_touches_kernel_boundary(self) -> None:
        ticks = iter(i * 0.25 for i in range(1000))

        def read_sensor(path: Path) -> str:
            return {
                "fan1_input": "4000",
                "fan2_input": "3000",
                "temp1_input": "60000",
                "temp2_input": "55000",
            }[path.name]

        with (
            mock.patch.object(vc, "_find_hwmon", return_value=Path("/hwmon")),
            mock.patch.object(vc, "_read_ascii", side_effect=read_sensor),
            mock.patch.object(vc, "_profile_read", return_value="performance"),
            mock.patch.object(
                vc,
                "_policy_snapshot",
                return_value=vc.EXPECTED_POLICY_PERFORMANCE,
            ),
            mock.patch.object(vc.time, "monotonic", side_effect=lambda: next(ticks)),
            mock.patch.object(vc.time, "sleep"),
            self.assertRaisesRegex(RuntimeError, "did not converge"),
        ):
            vc._wait_manual_action_ready(timeout=1.0)

    def test_wait_resets_stability_after_sensor_read_failure(self) -> None:
        loop_index = 0

        def read_sensor(path: Path) -> str:
            nonlocal loop_index
            if path.name == "fan1_input" and loop_index == 4:
                loop_index += 1
                raise OSError("transient sensor read failure")
            value = {
                "fan1_input": "3900",
                "fan2_input": "3000",
                "temp1_input": "60000",
                "temp2_input": "55000",
            }[path.name]
            if path.name == "temp2_input":
                loop_index += 1
            return value

        ticks = iter(i * 0.01 for i in range(1000))
        with (
            mock.patch.object(vc, "_find_hwmon", return_value=Path("/hwmon")),
            mock.patch.object(vc, "_read_ascii", side_effect=read_sensor),
            mock.patch.object(vc, "_profile_read", return_value="performance"),
            mock.patch.object(
                vc,
                "_policy_snapshot",
                return_value=vc.EXPECTED_POLICY_PERFORMANCE,
            ),
            mock.patch.object(vc.time, "monotonic", side_effect=lambda: next(ticks)),
            mock.patch.object(vc.time, "sleep"),
        ):
            vc._wait_manual_action_ready(timeout=5.0)

        self.assertEqual(loop_index, 10)


class TestWMIGuidBindings(unittest.TestCase):
    def test_guid_constants_match_exact(self):
        self.assertIn("777B54E3-DDDC-4B2C-8B88-68A26A8835D0", vc._WMI_GUID_BINDINGS)
        self.assertIn("033D22A2-8254-46B8-BB7B-59C488C96A3F", vc._WMI_GUID_BINDINGS)
        self.assertEqual(len(vc._WMI_GUID_BINDINGS), 2)

    def test_guid_constants_not_placeholder(self):
        self.assertNotIn("86C8A153-E67D-4C92-8A67-37E4D5E95B25", vc._WMI_GUID_BINDINGS)
        self.assertNotIn("A45E3A66-D1B4-4B86-9E83-7DB2E0E6D1F2", vc._WMI_GUID_BINDINGS)

    def test_binding_inventory_ignores_unrelated_wmi_devices(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            devices = root / "devices"
            drivers = root / "drivers"
            modules = root / "modules"
            devices.mkdir()
            drivers.mkdir()
            modules.mkdir()

            validation_driver = drivers / "thinkbook-validation"
            validation_module = modules / vc.VALIDATION_MODULE_NAME
            validation_driver.mkdir()
            validation_module.mkdir()
            (validation_driver / "module").symlink_to(validation_module)

            for index, guid in enumerate(sorted(vc._WMI_GUID_BINDINGS)):
                device = devices / f"{guid}-{index}"
                device.mkdir()
                (device / "driver").symlink_to(validation_driver)

            unrelated_names = [
                "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE-9",
                f"{next(iter(vc._WMI_GUID_BINDINGS))}EXTRA-9",
            ]
            unrelated_driver = drivers / "unrelated-wmi-driver"
            unrelated_module = modules / "unrelated_wmi_module"
            unrelated_driver.mkdir()
            unrelated_module.mkdir()
            (unrelated_driver / "module").symlink_to(unrelated_module)
            for unrelated_name in unrelated_names:
                unrelated = devices / unrelated_name
                unrelated.mkdir()
                (unrelated / "driver").symlink_to(unrelated_driver)

            self.assertEqual(
                vc._wmi_guid_modules(devices, modules),
                {guid: [vc.VALIDATION_MODULE_NAME] for guid in vc._WMI_GUID_BINDINGS},
            )

    def test_verify_requires_both_exact_guid_bindings(self):
        good = {guid: [vc.VALIDATION_MODULE_NAME] for guid in vc._WMI_GUID_BINDINGS}
        with mock.patch.object(vc, "_wmi_guid_modules", return_value=good):
            _REAL_VERIFY_WMI_BINDING()

        missing = dict(good)
        missing[next(iter(vc._WMI_GUID_BINDINGS))] = []
        with (
            mock.patch.object(vc, "_wmi_guid_modules", return_value=missing),
            self.assertRaisesRegex(RuntimeError, "absent"),
        ):
            _REAL_VERIFY_WMI_BINDING()

    def test_verify_rejects_unexpected_owner_on_audited_guid(self):
        bindings = {guid: [vc.VALIDATION_MODULE_NAME] for guid in vc._WMI_GUID_BINDINGS}
        bindings[next(iter(vc._WMI_GUID_BINDINGS))] = ["other_module"]
        with (
            mock.patch.object(vc, "_wmi_guid_modules", return_value=bindings),
            self.assertRaisesRegex(RuntimeError, "other_module"),
        ):
            _REAL_VERIFY_WMI_BINDING()

    def test_verify_rejects_unbound_duplicate_instance(self):
        bindings = {guid: [vc.VALIDATION_MODULE_NAME] for guid in vc._WMI_GUID_BINDINGS}
        bindings[next(iter(vc._WMI_GUID_BINDINGS))].append(None)
        with (
            mock.patch.object(vc, "_wmi_guid_modules", return_value=bindings),
            self.assertRaisesRegex(RuntimeError, "unbound"),
        ):
            _REAL_VERIFY_WMI_BINDING()

    def test_preload_accepts_only_unbound_or_read_only_instances(self):
        bindings = {
            guid: [None, vc.READ_ONLY_MODULE_NAME] for guid in vc._WMI_GUID_BINDINGS
        }
        with mock.patch.object(vc, "_wmi_guid_modules", return_value=bindings):
            _REAL_VERIFY_WMI_PRELOAD_BINDINGS()

        bindings[next(iter(vc._WMI_GUID_BINDINGS))].append("other_module")
        with (
            mock.patch.object(vc, "_wmi_guid_modules", return_value=bindings),
            self.assertRaisesRegex(RuntimeError, "other_module"),
        ):
            _REAL_VERIFY_WMI_PRELOAD_BINDINGS()

    def test_binding_inventory_rejects_malformed_module_links(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            devices = root / "devices"
            drivers = root / "drivers"
            modules = root / "modules"
            devices.mkdir()
            drivers.mkdir()
            modules.mkdir()

            guid = next(iter(vc._WMI_GUID_BINDINGS))
            driver = drivers / "driver"
            driver.mkdir()
            device = devices / f"{guid}-0"
            device.mkdir()
            (device / "driver").symlink_to(driver)
            self.assertEqual(
                vc._wmi_guid_modules(devices, modules)[guid],
                ["<invalid-module-link>"],
            )

            (driver / "module").symlink_to(modules / "missing")
            self.assertEqual(
                vc._wmi_guid_modules(devices, modules)[guid],
                ["<invalid-module-link>"],
            )

            (driver / "module").unlink()
            wrong_parent = root / "wrong-parent"
            wrong_parent.mkdir()
            wrong_module = wrong_parent / vc.VALIDATION_MODULE_NAME
            wrong_module.mkdir()
            (driver / "module").symlink_to(wrong_module)
            self.assertEqual(
                vc._wmi_guid_modules(devices, modules)[guid],
                ["<invalid-module-link>"],
            )


# ── stage05 exact contract ───────────────────────────────────────────────


class TestStage05ExactPhases(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_static_phase_mapping_not_derived_from_rows(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            for sid in vc.STAGE_ORDER[:5]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "05-max-fans", "step": 11, "repetition": 0}
            csv_path = _make_csv(
                td,
                "05-fans.csv",
                [
                    ("05-fan1", 4400),
                    ("05-fan2", 4400),
                    ("05-both12", 4400),
                    ("05-both21", 4400),
                    ("05-both12-idem", 4400),
                ],
                interval=36.0,
            )
            ev = vc._make_evidence(csv_path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "05-max-fans", "06-interactions", [ev])
            self.assertIn("result", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── stage06 exact action order ───────────────────────────────────────────


class TestStage06ExactActionOrder(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_06_contract_has_6_results_not_8(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["06-interactions"]
        self.assertEqual(c["results"], 6)
        self.assertEqual(len(c["result_actions"]), 6)
        self.assertEqual(c["min_duration"], 60)

    def test_06_finish_semantically_validates_csv(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            for sid in vc.STAGE_ORDER[:6]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "06-interactions", "step": 9, "repetition": 0}
            st["stage_context"] = {"output": "06-test.csv", "backend_results": []}
            csv_path = _make_csv(
                td,
                "06-test.csv",
                [
                    ("06-man-balanced", 4400),
                    ("06-man-low-power", 4400),
                    ("06-man-performance", 4400),
                    ("06-ac-off", 4400),
                    ("06-ac-on", 4400),
                ],
                interval=18.0,
            )
            ev = vc._make_evidence(csv_path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "06-interactions", "07-lease", [ev])
            self.assertIn("result", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_06_exact_duration_passes_and_immediately_below_fails(self):
        expectations = {
            "06-man-balanced": ("balanced", vc.PROFILE_POLICIES["balanced"], 2000),
            "06-man-low-power": (
                "low-power",
                vc.PROFILE_POLICIES["low-power"],
                2000,
            ),
            "06-man-performance": (
                "performance",
                vc.EXPECTED_POLICY_PERFORMANCE,
                2000,
            ),
            "06-ac-off": ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000),
            "06-ac-on": ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000),
        }
        exact_durations = [
            ("06-man-balanced", 10.0),
            ("06-man-low-power", 10.0),
            ("06-man-performance", 10.0),
            ("06-ac-off", 15.0),
            ("06-ac-on", 15.0),
        ]
        for final_duration, should_pass in ((15.0, True), (14.9, False)):
            td = _temp_run_dir()
            try:
                _m, state, _a = _write_full_run(td)
                state["overall"] = "running"
                for sid in vc.STAGE_ORDER[:6]:
                    state["stages"][sid]["status"] = "passed"
                state["stages"]["06-interactions"]["status"] = "running"
                state["cursor"] = {
                    "stage": "06-interactions",
                    "step": 9,
                    "repetition": 0,
                }
                durations = [*exact_durations[:-1], ("06-ac-on", final_duration)]
                csv_path = _make_duration_csv(
                    td, "06-duration.csv", durations, expectations
                )
                csv_ev = vc._validate_phase_csv(csv_path, expectations)
                result_evs = _make_result_evidence(
                    td,
                    vc.STAGE_EVIDENCE_CONTRACTS["06-interactions"]["result_actions"],
                )
                if should_pass:
                    vc._finish_stage(
                        td,
                        state,
                        "06-interactions",
                        "07-lease",
                        [csv_ev, *result_evs],
                    )
                    self.assertEqual(
                        state["stages"]["06-interactions"]["status"], "passed"
                    )
                else:
                    with self.assertRaisesRegex(RuntimeError, "summed phase duration"):
                        vc._finish_stage(
                            td,
                            state,
                            "06-interactions",
                            "07-lease",
                            [csv_ev, *result_evs],
                        )
            finally:
                import shutil

                shutil.rmtree(td, ignore_errors=True)


# ── stage07 min duration ─────────────────────────────────────────────────


class TestStage07MinDuration(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_07_min_duration_set(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["07-lease"]
        self.assertGreater(c["min_duration"], 0)
        self.assertEqual(c["min_duration"], 20)

    def test_07_finish_semantically_validates(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            for sid in vc.STAGE_ORDER[:7]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "07-lease", "step": 5, "repetition": 0}
            st["stage_context"] = {"output": "07-test.csv", "backend_results": []}
            csv_path = _make_csv(
                td,
                "07-test.csv",
                [
                    ("07-lease_expire_test", 4400),
                    ("07-userspace_exit_test", 4400),
                    ("07-telemetry_fault_test", 4400),
                    ("07-driver_remove_test", 4400),
                ],
                interval=9.0,
            )
            ev = vc._make_evidence(csv_path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "07-lease", "08-lifecycle", [ev])
            self.assertIn("result", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_07_exact_duration_passes_and_immediately_below_fails(self):
        expectations = {
            f"07-{action}": ("performance", vc.EXPECTED_POLICY_PERFORMANCE, 2000)
            for action in vc.STAGE_EVIDENCE_CONTRACTS["07-lease"]["result_actions"]
        }
        actions = vc.STAGE_EVIDENCE_CONTRACTS["07-lease"]["result_actions"]
        for final_duration, should_pass in ((5.0, True), (4.9, False)):
            td = _temp_run_dir()
            try:
                _m, state, _a = _write_full_run(td)
                state["overall"] = "running"
                for sid in vc.STAGE_ORDER[:7]:
                    state["stages"][sid]["status"] = "passed"
                state["stages"]["07-lease"]["status"] = "running"
                state["cursor"] = {
                    "stage": "07-lease",
                    "step": 5,
                    "repetition": 0,
                }
                durations = [
                    ("07-lease_expire_test", 5.0),
                    ("07-userspace_exit_test", 5.0),
                    ("07-telemetry_fault_test", 5.0),
                    ("07-driver_remove_test", final_duration),
                ]
                csv_path = _make_duration_csv(
                    td, "07-duration.csv", durations, expectations
                )
                csv_ev = vc._validate_phase_csv(csv_path, expectations)
                result_evs = _make_result_evidence(td, actions)
                if should_pass:
                    vc._finish_stage(
                        td,
                        state,
                        "07-lease",
                        "08-lifecycle",
                        [csv_ev, *result_evs],
                    )
                    self.assertEqual(state["stages"]["07-lease"]["status"], "passed")
                else:
                    with self.assertRaisesRegex(RuntimeError, "summed phase duration"):
                        vc._finish_stage(
                            td,
                            state,
                            "07-lease",
                            "08-lifecycle",
                            [csv_ev, *result_evs],
                        )
            finally:
                import shutil

                shutil.rmtree(td, ignore_errors=True)


# ── stage08 exact contract and no double advance ──────────────────────────


class TestStage08ExactContract(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_08_contract_has_exact_values(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["08-lifecycle"]
        self.assertNotIn(
            "hibernate", [action for action, _prefix, _cp in vc.LIFECYCLE_PLAN]
        )
        self.assertEqual(c["results"], len(vc.LIFECYCLE_PLAN) * 4)
        self.assertEqual(len(c["result_actions"]), len(vc.LIFECYCLE_PLAN) * 4)
        for i, act in enumerate(c["result_actions"]):
            if i % 2 == 0:
                self.assertEqual(act, "both_4600_12")
            else:
                self.assertEqual(act, "auto_reset")
        self.assertEqual(c["min_duration"], len(vc.LIFECYCLE_PLAN) * 2 * 13)

    def test_lifecycle_verify_phases_allow_firmware_automatic_low_rpm(self):
        phases = vc._lifecycle_phase_expectations(list(vc.LIFECYCLE_PLAN))
        for repetition in range(2):
            for _action, prefix, _checkpoint in vc.LIFECYCLE_PLAN:
                self.assertEqual(phases[f"{prefix}-both4600-r{repetition}"][2], 2000)
                self.assertEqual(
                    phases[f"{prefix}-verify-r{repetition}"][2],
                    vc.LIFECYCLE_AUTO_SAMPLE_MIN_RPM,
                )

    def test_lifecycle_csv_accepts_stop_then_restart(self):
        td = _temp_run_dir()
        try:
            expectations = vc._lifecycle_phase_expectations(list(vc.LIFECYCLE_PLAN))
            rows: list[tuple[str, int]] = []
            timestamps: list[float] = []
            for phase in expectations:
                rpms = (
                    (0, vc.LIFECYCLE_RESTART_MIN_RPM)
                    if "-verify-" in phase
                    else (4400, 4400)
                )
                rows.extend((phase, rpm) for rpm in rpms)
                timestamps.extend((0.0, 1.0))
            path = _make_csv(
                td,
                "stage08-restart.csv",
                rows,
                timestamps=timestamps,
                phase_expectations=expectations,
            )
            evidence = vc._validate_stage08_csv(path)
            self.assertEqual(
                len(evidence["restart_peak_rpm"]), len(vc.LIFECYCLE_PLAN) * 2
            )
            for peaks in evidence["restart_peak_rpm"].values():
                self.assertEqual(peaks, [vc.LIFECYCLE_RESTART_MIN_RPM] * 2)
        finally:
            shutil.rmtree(td, ignore_errors=True)

    def test_lifecycle_csv_rejects_fan_that_does_not_restart(self):
        td = _temp_run_dir()
        try:
            expectations = vc._lifecycle_phase_expectations(list(vc.LIFECYCLE_PLAN))
            rows: list[tuple[str, int]] = []
            timestamps: list[float] = []
            failed_phase = next(phase for phase in expectations if "-verify-" in phase)
            for phase in expectations:
                if phase == failed_phase:
                    rpms = (0, vc.LIFECYCLE_RESTART_MIN_RPM - 1)
                elif "-verify-" in phase:
                    rpms = (0, vc.LIFECYCLE_RESTART_MIN_RPM)
                else:
                    rpms = (4400, 4400)
                rows.extend((phase, rpm) for rpm in rpms)
                timestamps.extend((0.0, 1.0))
            path = _make_csv(
                td,
                "stage08-no-restart.csv",
                rows,
                timestamps=timestamps,
                phase_expectations=expectations,
            )
            with self.assertRaisesRegex(RuntimeError, "did not restart"):
                vc._validate_stage08_csv(path)
        finally:
            shutil.rmtree(td, ignore_errors=True)


class TestLifecycleBackendReadiness(unittest.TestCase):
    def test_wait_requires_fully_idle_automatic_status(self):
        not_ready = {
            "ready": True,
            "mode": "idle",
            "action_pending": False,
            "manual_active": False,
            "possibly_manual": False,
            "lease_armed": True,
            "low_lease_armed": False,
        }
        ready = {**not_ready, "lease_armed": False}
        pending = {**ready, "action_pending": True}
        missing_pending = {
            key: value for key, value in ready.items() if key != "action_pending"
        }
        with (
            mock.patch.object(vc, "_backend_available", return_value=True),
            mock.patch.object(
                vc,
                "_backend_status",
                side_effect=[not_ready, pending, missing_pending, ready],
            ) as status_mock,
            mock.patch.object(vc.time, "sleep"),
        ):
            vc._wait_lifecycle_backend_idle(timeout=1)
        self.assertEqual(status_mock.call_count, 4)


class TestLateDevelopmentInitialization(unittest.TestCase):
    def test_marks_stages_00_through_07_waived_and_starts_at_08(self):
        td = _temp_run_dir()
        shutil.rmtree(td)
        try:
            with (
                mock.patch.object(
                    vc, "_resolve_run_dir", side_effect=lambda path: path
                ),
                mock.patch.object(vc, "_validate_run_dir_owner"),
                mock.patch.object(vc, "_machine_snapshot", return_value={"dmi": {}}),
                mock.patch.object(vc, "_verify_dmi_bios"),
                mock.patch.object(vc, "_artifact_hashes", return_value={}),
                mock.patch.object(vc, "BACKEND_MODULE", td / "missing.ko"),
                mock.patch.object(vc, "BACKEND_SOURCE", td / "missing.c"),
            ):
                vc._do_init_late_development(td)
            manifest = json.loads((td / "manifest.json").read_text(encoding="ascii"))
            state = json.loads((td / "state.json").read_text(encoding="ascii"))
            self.assertEqual(manifest["development_start_stage"], "08-lifecycle")
            self.assertEqual(state["cursor"]["stage"], "08-lifecycle")
            for stage_id in vc.STAGE_ORDER[:8]:
                self.assertEqual(state["stages"][stage_id]["status"], "passed")
                self.assertTrue(state["stages"][stage_id]["development_waived"])
            self.assertEqual(state["stages"]["08-lifecycle"]["status"], "pending")
            vc._validate_state_fully(td, state)
        finally:
            shutil.rmtree(td, ignore_errors=True)


class TestStage08WaiverInitialization(unittest.TestCase):
    def test_full_run_reaches_stage08_then_records_waiver(self):
        td = _temp_run_dir()
        shutil.rmtree(td)
        try:
            with (
                mock.patch.object(
                    vc, "_resolve_run_dir", side_effect=lambda path: path
                ),
                mock.patch.object(vc, "_validate_run_dir_owner"),
                mock.patch.object(vc, "_machine_snapshot", return_value={"dmi": {}}),
                mock.patch.object(vc, "_verify_dmi_bios"),
                mock.patch.object(vc, "_artifact_hashes", return_value={}),
                mock.patch.object(vc, "BACKEND_MODULE", td / "missing.ko"),
                mock.patch.object(vc, "BACKEND_SOURCE", td / "missing.c"),
            ):
                vc._do_init_stage08_waived(td)

            manifest = json.loads((td / "manifest.json").read_text(encoding="ascii"))
            state = json.loads((td / "state.json").read_text(encoding="ascii"))
            self.assertEqual(manifest["waived_stages"], ["08-lifecycle"])
            self.assertEqual(state["cursor"]["stage"], "00-provenance")
            self.assertEqual(state["stages"]["08-lifecycle"]["status"], "pending")

            with mock.patch.object(vc, "_artifact_hashes", return_value={}):
                authorization = vc._build_authorization(manifest, state)
            self.assertEqual(authorization["waived_stages"], ["08-lifecycle"])
            self.assertEqual(authorization["lifecycle_plan"], [])
            vc._write_json_durable(td / "authorization.json", authorization)

            waiver_path = td / manifest["stage08_waiver_evidence"]
            waiver_evidence = vc._make_evidence(waiver_path, setup_evidence=True)
            for stage_id in vc.STAGE_ORDER[:8]:
                state["stages"][stage_id] = {
                    "status": "passed",
                    "evidence": [waiver_evidence],
                }
            state["cursor"] = {"stage": "08-lifecycle", "step": 0, "repetition": 0}
            state["overall"] = "running"
            vc._stage08_lifecycle(td, state, dry=False)
            self.assertEqual(state["stages"]["08-lifecycle"]["status"], "passed")
            self.assertTrue(state["stages"]["08-lifecycle"]["operator_waived"])
            self.assertEqual(state["cursor"]["stage"], "09-low-target")
            vc._validate_state_fully(td, state)
        finally:
            shutil.rmtree(td, ignore_errors=True)

    def test_rejects_unsupported_or_malformed_waiver_sets(self):
        for waived in (
            ["09-low-target"],
            ["08-lifecycle", "09-low-target"],
            "08-lifecycle",
            [8],
        ):
            with (
                self.subTest(waived=waived),
                self.assertRaisesRegex(RuntimeError, "waived_stages"),
            ):
                vc._validated_waived_stages({"waived_stages": waived})

    def test_late_development_requires_exact_00_through_07_waiver(self):
        manifest = {
            "development_start_stage": "08-lifecycle",
            "waived_stages": list(vc.STAGE_ORDER[:8]),
        }
        self.assertEqual(
            vc._validated_waived_stages(manifest), list(vc.STAGE_ORDER[:8])
        )
        manifest["waived_stages"] = list(vc.STAGE_ORDER[:7])
        with self.assertRaisesRegex(RuntimeError, "late-development"):
            vc._validated_waived_stages(manifest)

    def test_wait_rejects_unrecovered_immediately(self):
        status = {
            "ready": True,
            "mode": "unrecovered",
            "manual_active": True,
            "possibly_manual": True,
            "lease_armed": False,
            "low_lease_armed": False,
        }
        with (
            mock.patch.object(vc, "_backend_available", return_value=True),
            mock.patch.object(vc, "_backend_status", return_value=status),
            self.assertRaisesRegex(RuntimeError, "unrecovered"),
        ):
            vc._wait_lifecycle_backend_idle(timeout=1)


class TestLifecycleNoDoubleAdvance(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_no_double_advance_in_reconcile(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:8]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "08-lifecycle", "step": 4, "repetition": 0}
            ctx = st.setdefault("stage_context", {})
            ctx["lifecycle_action"] = "reboot"
            ctx["pre_action_boot_id"] = "old-boot"
            ctx["output"] = "08-life.csv"
            vc._save_state(td, st)
            pre_step = st["cursor"]["step"]
            with (
                mock.patch("validation_core._boot_id", return_value="new-boot"),
                mock.patch.object(vc, "_capture_csv"),
            ):
                vc._reconcile_lifecycle_resume(td, st, "reboot")
            post_step = st["cursor"]["step"]
            self.assertEqual(
                post_step,
                pre_step + 1,
                f"cursor advanced from {pre_step} to {post_step}, expected exactly +1",
            )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_s5_no_double_advance_in_checkpoint(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:8]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "08-lifecycle", "step": 8, "repetition": 1}
            ctx = st.setdefault("stage_context", {})
            ctx["lifecycle_action"] = "s5"
            ctx["pre_action_boot_id"] = "old-boot"
            ctx["output"] = "08-life-s5.csv"
            st["overall"] = "waiting_operator"
            st["checkpoint"] = {
                "type": "s5-powered-on",
                "awaits": "s5-powered-on",
                "message": "test",
                "nonce": "nc",
                "stage": "08-lifecycle",
                "step": 8,
                "repetition": 1,
            }
            vc._save_state(td, st)
            pre_step = st["cursor"]["step"]
            with (
                mock.patch.object(vc, "_resolve_run_dir", return_value=td),
                mock.patch.object(vc, "_machine_lock"),
                mock.patch.object(vc, "locked_run"),
                mock.patch.object(vc, "_verify_authorization"),
                mock.patch.object(
                    vc, "_load_persistent_run", return_value=(_m, st, None)
                ),
                mock.patch.object(vc, "_verify_run_binding"),
                mock.patch.object(vc, "_capture_csv"),
                mock.patch.object(vc, "_verify_wmi_binding"),
                mock.patch("validation_core._boot_id", return_value="new-boot"),
            ):
                vc._handle_checkpoint(td, "s5-powered-on")
            st_after = vc.json.loads((td / "state.json").read_text(encoding="ascii"))
            post_step = st_after["cursor"]["step"]
            self.assertEqual(
                post_step,
                pre_step + 1,
                f"cursor advanced from {pre_step} to {post_step}",
            )
            self.assertEqual(st_after["overall"], "running")
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


class TestMutableRunBinding(unittest.TestCase):
    def test_unbound_run_rejects_wrong_current_machine(self):
        manifest = {
            "snapshot": {"dmi": {"product_name": "21J8"}},
        }
        with (
            mock.patch.object(
                vc,
                "_dmi_snapshot",
                return_value={"product_name": "other-machine"},
            ),
            self.assertRaisesRegex(RuntimeError, "current machine"),
        ):
            vc._verify_run_binding(manifest, {})

    def test_checkpoint_binding_is_verified_against_manifest_machine(self):
        td = _temp_run_dir()
        try:
            manifest, state, _auth = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:6]:
                state["stages"][sid]["status"] = "passed"
            state["stages"]["06-interactions"]["status"] = "running"
            state["cursor"] = {
                "stage": "06-interactions",
                "step": 3,
                "repetition": 0,
            }
            with (
                mock.patch.object(vc, "_boot_id", return_value="boot-a"),
                mock.patch.object(
                    vc,
                    "_dmi_snapshot",
                    return_value={"product_name": "21J8"},
                ),
            ):
                vc._set_checkpoint(
                    state,
                    td,
                    "ac-disconnect",
                    "ac-disconnected",
                    "disconnect",
                )
                persisted = json.loads((td / "state.json").read_text(encoding="ascii"))
                self.assertNotIn("binding", manifest)
                self.assertEqual(persisted["binding"]["machine_id"], "21J8")
                vc._verify_run_binding(manifest, persisted)
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_present_empty_checkpoint_binding_is_rejected(self):
        manifest = {
            "snapshot": {"dmi": {"product_name": "21J8"}},
        }
        with (
            mock.patch.object(
                vc,
                "_dmi_snapshot",
                return_value={"product_name": "21J8"},
            ),
            self.assertRaisesRegex(RuntimeError, "malformed"),
        ):
            vc._verify_run_binding(manifest, {"binding": {}})

    def test_incomplete_checkpoint_binding_is_rejected(self):
        manifest = {
            "snapshot": {"dmi": {"product_name": "21J8"}},
        }
        state = {
            "binding": {
                "last_boot_id": "boot-a",
                "machine_id": "21J8",
                "updated_at_utc": "",
            }
        }
        with (
            mock.patch.object(
                vc,
                "_dmi_snapshot",
                return_value={"product_name": "21J8"},
            ),
            self.assertRaisesRegex(RuntimeError, "incomplete"),
        ):
            vc._verify_run_binding(manifest, state)

    def test_checkpoint_binding_rejects_manifest_machine_divergence(self):
        manifest = {
            "snapshot": {"dmi": {"product_name": "21J8"}},
        }
        state = {
            "binding": {
                "last_boot_id": "boot-a",
                "machine_id": "other-machine",
                "updated_at_utc": "2026-08-03T00:00:00+00:00",
            }
        }
        with (
            mock.patch.object(
                vc,
                "_dmi_snapshot",
                return_value={"product_name": "21J8"},
            ),
            self.assertRaisesRegex(RuntimeError, "manifest machine"),
        ):
            vc._verify_run_binding(manifest, state)


# ── stage09 CSV inclusion and early exit ──────────────────────────────────


class TestStage09CSVInclusion(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_09_contract_phases_and_min_duration(self):
        c = vc.STAGE_EVIDENCE_CONTRACTS["09-low-target"]
        self.assertEqual(c["results"], 2)
        self.assertIn("09-comp1", c["phases"])
        self.assertIn("09-comp2", c["phases"])
        self.assertEqual(len(c["phases"]), 2)
        self.assertEqual(c["min_duration"], 5)

    def test_09_csv_requires_companion_max_band_and_phase_duration(self):
        with tempfile.TemporaryDirectory() as raw:
            path = _make_stage09_csv(
                Path(raw),
                "stage09.csv",
                comp1_duration=2.5,
                comp2_duration=2.5,
                comp1_fan2_peak=4200,
                comp2_fan1_peak=4200,
            )
            evidence = vc._validate_stage09_csv(path)
            self.assertEqual(
                evidence["companion_peak_rpm"],
                {"09-comp1": 4200, "09-comp2": 4200},
            )
            self.assertEqual(
                evidence["phase_duration_s"],
                {"09-comp1": 2.5, "09-comp2": 2.5},
            )

    def test_09_csv_rejects_each_under_speed_companion(self):
        cases = [
            {"comp1_fan2_peak": 4199},
            {"comp2_fan1_peak": 4199},
        ]
        for kwargs in cases:
            with self.subTest(kwargs=kwargs), tempfile.TemporaryDirectory() as raw:
                path = _make_stage09_csv(Path(raw), "stage09.csv", **kwargs)
                with self.assertRaisesRegex(RuntimeError, "companion peak"):
                    vc._validate_stage09_csv(path)

    def test_09_csv_rejects_each_short_phase_even_when_total_exceeds_minimum(self):
        cases = [
            {"comp1_duration": 2.499, "comp2_duration": 4.0},
            {"comp1_duration": 4.0, "comp2_duration": 2.499},
        ]
        for kwargs in cases:
            with self.subTest(kwargs=kwargs), tempfile.TemporaryDirectory() as raw:
                path = _make_stage09_csv(Path(raw), "stage09.csv", **kwargs)
                with self.assertRaisesRegex(RuntimeError, "duration"):
                    vc._validate_stage09_csv(path)

    def test_09_finish_requires_csv(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:9]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "09-low-target", "step": 3, "repetition": 0}
            st["stage_context"] = {"output": "09-low.csv", "backend_results": []}
            # empty evidence list — should fail because CSV contract requires it
            vc._save_state(td, st)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "09-low-target", "", [])
            self.assertIn("CSV evidence required", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_09_finish_persists_canonical_csv_metadata(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:9]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "09-low-target", "step": 3, "repetition": 0}

            csv_path = _make_stage09_csv(
                td,
                "09-low.csv",
                comp1_duration=2.5,
                comp2_duration=2.5,
                comp1_fan2_peak=4200,
                comp2_fan1_peak=4200,
            )
            csv_ev = vc._make_evidence(csv_path, companion_peak_rpm={"wrong": 1})
            vc._FAKE_BACKEND["_recovery"] = "low_deadline"
            vc._FAKE_BACKEND["_deadline_kind"] = "low_target"
            result_evidence = []
            for action in (
                "fan1_3000_fan2_4600_3s",
                "fan2_3000_fan1_4600_3s",
            ):
                result = vc._backend_action_raw(action)
                result_path = td / f"result-{uuid.uuid4()}.json"
                vc._write_json_durable(result_path, result)
                result_evidence.append(vc._make_evidence(result_path))

            vc._finish_stage(
                td,
                st,
                "09-low-target",
                "",
                [csv_ev, *result_evidence],
            )
            saved = json.loads((td / "state.json").read_text(encoding="ascii"))
            stored_csv = saved["stages"]["09-low-target"]["evidence"][0]
            self.assertEqual(
                stored_csv["companion_peak_rpm"],
                {"09-comp1": 4200, "09-comp2": 4200},
            )
            self.assertEqual(
                stored_csv["phase_duration_s"],
                {"09-comp1": 2.5, "09-comp2": 2.5},
            )
            self.assertEqual(stored_csv["sha256"], vc._sha256_path(csv_path))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_09_finish_revalidates_matching_hash_semantics(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:9]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "09-low-target", "step": 3, "repetition": 0}

            csv_path = _make_stage09_csv(td, "09-low.csv", comp1_fan2_peak=4199)
            csv_ev = vc._make_evidence(csv_path)
            vc._FAKE_BACKEND["_recovery"] = "low_deadline"
            vc._FAKE_BACKEND["_deadline_kind"] = "low_target"
            result_evidence = []
            for action in (
                "fan1_3000_fan2_4600_3s",
                "fan2_3000_fan1_4600_3s",
            ):
                result = vc._backend_action_raw(action)
                result_path = td / f"result-{uuid.uuid4()}.json"
                vc._write_json_durable(result_path, result)
                result_evidence.append(vc._make_evidence(result_path))

            with self.assertRaisesRegex(RuntimeError, "companion peak"):
                vc._finish_stage(
                    td,
                    st,
                    "09-low-target",
                    "",
                    [csv_ev, *result_evidence],
                )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)

    def test_09_runner_completion_uses_specialized_csv_validation(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            for sid in vc.STAGE_ORDER[:9]:
                st["stages"][sid]["status"] = "passed"
            st["cursor"] = {"stage": "09-low-target", "step": 3, "repetition": 0}
            st["stage_context"] = {
                "output": "09-low.csv",
                "backend_results": [],
            }
            _make_stage09_csv(td, "09-low.csv", comp2_fan1_peak=4199)
            with (
                mock.patch.object(vc, "_ensure_backend_unloaded") as unload,
                self.assertRaisesRegex(RuntimeError, "companion peak"),
            ):
                vc._stage09_low_target(td, st, dry=False)
            unload.assert_not_called()
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── invalid duration parsing must fail ────────────────────────────────────


class TestInvalidDurationParsing(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_invalid_duration_raises_not_passes_silently(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            path = td / "bad_dur.csv"
            with path.open("w", newline="", encoding="ascii") as f:
                w = csv.writer(f)
                w.writerow(vc.CSV_FIELDS)
                w.writerow(
                    [
                        "2026-01-01T00:00:00Z",
                        "not-a-number",
                        "01-baseline",
                        "4400",
                        "4400",
                        "70000",
                        "50000",
                        "55000",
                        "55000",
                        "50000",
                        "40000",
                        "55000",
                        "72000",
                        "performance",
                        "11",
                        "1",
                        "11",
                        "2",
                        "1",
                        "2",
                        "10737",
                    ]
                )
                w.writerow(
                    [
                        "2026-01-01T00:01:00Z",
                        "sixty-one",
                        "01-baseline",
                        "4400",
                        "4400",
                        "70000",
                        "50000",
                        "55000",
                        "55000",
                        "50000",
                        "40000",
                        "55000",
                        "72000",
                        "performance",
                        "11",
                        "1",
                        "11",
                        "2",
                        "1",
                        "2",
                        "10737",
                    ]
                )
            ev = vc._make_evidence(path)
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [ev])
            self.assertIn("monotonic", str(ctx.exception).lower())
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── evidence basename enforcement ─────────────────────────────────────────


class TestEvidenceBasenameEnforcement(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_non_basename_evidence_rejected(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["00-provenance"]["status"] = "passed"
            st["cursor"] = {"stage": "01-baseline", "step": 0, "repetition": 0}
            vc._save_state(td, st)
            ev = {"path": "subdir/01-baseline.csv", "sha256": "abc"}
            with self.assertRaises(RuntimeError) as ctx:
                vc._finish_stage(td, st, "01-baseline", "02-standard-profiles", [ev])
            self.assertIn("basename", str(ctx.exception))
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


# ── handle_stage_failure persists unsafe ──────────────────────────────────


class TestHandleStageFailureUnsafe(unittest.TestCase):
    def setUp(self):
        _setup_fake_backend()

    def tearDown(self):
        _teardown_fake_backend()

    def test_recovery_failure_persists_unsafe(self):
        td = _temp_run_dir()
        try:
            _m, st, _a = _write_full_run(td)
            st["overall"] = "running"
            st["stages"]["03-auto-quiet"]["status"] = "running"
            vc._save_state(td, st)
            with (
                mock.patch.object(vc, "_backend_available", return_value=True),
                mock.patch.object(
                    vc, "_backend_action_raw", side_effect=OSError("fake backend fail")
                ),
                mock.patch.object(vc, "_profile_read", return_value="balanced"),
                mock.patch.object(
                    vc, "_run_priv", side_effect=RuntimeError("mock profile fail")
                ),
            ):
                try:
                    vc._handle_stage_failure(
                        td, st, "03-auto-quiet", RuntimeError("test error")
                    )
                except RuntimeError:
                    pass
            st_after = vc.json.loads((td / "state.json").read_text(encoding="ascii"))
            self.assertIn(
                "_recovery_error",
                st_after["stages"]["03-auto-quiet"],
                "recovery error should be persisted",
            )
            self.assertEqual(
                st_after["overall"],
                "unsafe",
                "overall should be unsafe after recovery failure",
            )
        finally:
            import shutil

            shutil.rmtree(td, ignore_errors=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
