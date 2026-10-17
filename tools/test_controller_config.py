import copy
import errno
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import controller_config as config


class TimedConfigurationTests(unittest.TestCase):
    def test_manual_duration_is_explicit_and_bounded(self):
        value = {
            "schema": 1,
            "mode": "manual",
            "targets": [1000, 2000],
            "duration_seconds": 60,
        }
        self.assertEqual(config.plan(value)[-1], ("fan_control", "timed 60"))
        for duration in (0, -1, 86401, True):
            with self.subTest(duration=duration), self.assertRaises(ValueError):
                config.validate({**value, "duration_seconds": duration})
        with self.assertRaises(ValueError):
            config.validate({"schema": 1, "mode": "automatic", "duration_seconds": 60})


def curve(source=1):
    return {
        "source": source,
        "hysteresis_mc": 2000,
        "rise_ms": 1000,
        "fall_ms": 3000,
        "points": [[30000, 0], [60000, 3000], [80000, 4600]],
    }


def desired(mode="manual"):
    result = {"schema": 1, "mode": mode, "policy": {"base": "performance"}}
    if mode == "manual":
        result["targets"] = [0, 3101]
    elif mode == "curve":
        result["curves"] = [curve(), curve(2)]
    return result


class Fake:
    def __init__(self, failure=None, reset_failure=False):
        self.values = {
            "name": "thinkbook_21j8",
            "fan_control_enabled": "1",
            "policy_dirty": "0",
            "power_control_qualified": "1",
            "power_dirty": "0",
        }
        self.writes = []
        self.failure = failure
        self.reset_failure = reset_failure

    def read(self, name):
        return self.values[name]

    def write(self, name, value):
        self.writes.append((name, value))
        if len(self.writes) - 1 == self.failure or (
            self.reset_failure and len(self.writes) > 1 and value == "automatic\n"
        ):
            raise OSError(errno.EIO, "uncertain completion")


class ConfigurationTests(unittest.TestCase):
    def test_power_domains_and_plan(self):
        value = desired()
        value["power"] = {"limits": [95, 115]}
        self.assertEqual(config.validate(value), value)
        self.assertEqual(
            config.plan(value),
            [
                ("fan_control", "automatic"),
                ("policy_request", "base=performance"),
                ("power_request", "95 115"),
                ("fan_targets", "0 3101"),
            ],
        )
        for limits in (
            [],
            [1],
            [1, 2, 3],
            [True, 115],
            [-1, 115],
            [95, 4096],
            "95 115",
        ):
            value["power"] = {"limits": limits}
            with self.subTest(limits=limits), self.assertRaises(ValueError):
                config.validate(value)
        for power in ({}, {"limits": [95, 115], "raw": 1}, None):
            value["power"] = power
            with self.assertRaises(ValueError):
                config.validate(value)

    def test_power_admission_before_any_write(self):
        value = desired()
        value["power"] = {"limits": [95, 115]}
        for key, state in (("power_control_qualified", "0"), ("power_dirty", "1")):
            transport = Fake()
            transport.values[key] = state
            with self.assertRaises(ValueError):
                config.apply(value, transport)
            self.assertEqual(transport.writes, [])

    def test_power_uncertainty_stops_without_rollback(self):
        value = desired()
        value["power"] = {"limits": [95, 115]}
        transport = Fake(failure=2)
        with self.assertRaises(config.ApplicationError) as caught:
            config.apply(value, transport)
        self.assertEqual(caught.exception.stage, "power_request")
        self.assertEqual(len(transport.writes), 3)
        self.assertEqual(transport.writes[-1], ("power_request", "95 115\n"))

    def test_valid_modes_and_detached_copy(self):
        for mode in ("automatic", "manual", "curve"):
            value = desired(mode)
            parsed = config.validate(value)
            self.assertEqual(parsed, value)
            parsed["policy"]["base"] = "quiet"
            self.assertEqual(value["policy"]["base"], "performance")

    def test_invalid_schema_and_shape(self):
        for value in (
            None,
            [],
            {},
            {"schema": 2, "mode": "automatic"},
            {"schema": True, "mode": "automatic"},
        ):
            with self.subTest(value=value), self.assertRaises(ValueError):
                config.validate(value)
        for key in ("unexpected", "firmware_snapshot", "raw_payload"):
            value = desired()
            value[key] = 0
            with self.assertRaises(ValueError):
                config.validate(value)

    def test_target_domains(self):
        for target in (-1, 4601, True, 1.0, "3000", None):
            for channel in (0, 1):
                value = desired()
                value["targets"][channel] = target
                with (
                    self.subTest(target=target, channel=channel),
                    self.assertRaises(ValueError),
                ):
                    config.validate(value)
        for targets in ([], [3000], [0, 0, 0], None):
            value = desired()
            value["targets"] = targets
            with self.assertRaises(ValueError):
                config.validate(value)

    def test_mode_specific_fields(self):
        for mode in ("automatic", "curve"):
            value = desired(mode)
            value["targets"] = [0, 0]
            with self.assertRaises(ValueError):
                config.validate(value)
        for mode in ("automatic", "manual"):
            value = desired(mode)
            value["curves"] = [curve(), curve()]
            with self.assertRaises(ValueError):
                config.validate(value)

    def test_curve_bounds(self):
        for key, bad in (
            ("source", 0),
            ("source", 8),
            ("hysteresis_mc", 20001),
            ("rise_ms", 60001),
            ("fall_ms", -1),
        ):
            value = desired("curve")
            value["curves"][1][key] = bad
            with self.subTest(key=key, bad=bad), self.assertRaises(ValueError):
                config.validate(value)
        for points in (
            [],
            [[0, 0]] * 17,
            [[1, 0], [1, 1]],
            [[2, 0], [1, 1]],
            [[0, 3000], [1, 2000]],
            [[150001, 0]],
            [[0, 4601]],
            [[0, 1.0]],
            [[0, 0, 0]],
        ):
            value = desired("curve")
            value["curves"][0]["points"] = points
            with self.subTest(points=points), self.assertRaises(ValueError):
                config.validate(value)

    def test_policy_domains_and_contradictions(self):
        for policy in (
            {"raw": 1},
            {"gaming": True},
            {"intelligent": 3},
            {"base": "custom"},
            {"base": "quiet", "vaqm": 0},
            {"base": "quiet", "intelligent": 1},
            {"vapm": 1, "intelligent": 2},
            {"base": "performance", "sube": 0},
            {"base": "balanced-performance", "sube": 1},
        ):
            value = desired()
            value["policy"] = policy
            with self.subTest(policy=policy), self.assertRaises(ValueError):
                config.validate(value)

    def test_duplicate_keys_size_and_malformed(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            for text in (
                '{"schema":1,"schema":1,"mode":"automatic"}',
                '{"schema":1,"mode":"automatic","policy":{"gaming":0,"gaming":1}}',
                "{",
                "x" * (config.MAX_BYTES + 1),
                "[" * 2000 + "]" * 2000,
            ):
                path.write_text(text)
                with self.assertRaises(ValueError):
                    config.load(path)

    def test_atomic_store_roundtrip_permissions_and_cleanup(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            config.save(path, desired())
            self.assertEqual(config.load(path), desired())
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            config.save(path, desired("curve"))
            self.assertEqual(config.load(path), desired("curve"))
            before = path.read_bytes()
            with (
                patch.object(os, "replace", side_effect=OSError("rename failed")),
                self.assertRaises(OSError),
            ):
                config.save(path, desired())
            self.assertEqual(path.read_bytes(), before)
            self.assertEqual(list(Path(directory).glob(".thinkbook-*")), [])
            link = Path(directory) / "link"
            link.symlink_to(path)
            with self.assertRaises(ValueError):
                config.save(link, desired())

    def test_exact_plans_and_atomic_curve_pair(self):
        self.assertEqual(
            config.plan({"schema": 1, "mode": "automatic"}),
            [("fan_control", "automatic")],
        )
        self.assertEqual(
            config.plan(desired()),
            [
                ("fan_control", "automatic"),
                ("policy_request", "base=performance"),
                ("fan_targets", "0 3101"),
            ],
        )
        self.assertEqual(
            config.plan(desired("curve")),
            [
                ("fan_control", "automatic"),
                ("policy_request", "base=performance"),
                (
                    "fan_curves",
                    "1 2000 1000 3000 30000:0 60000:3000 80000:4600 | 2 2000 1000 3000 30000:0 60000:3000 80000:4600",
                ),
                ("fan_control", "curve"),
            ],
        )

    def test_preflight_zero_writes(self):
        for key, bad in (
            ("name", "thinkbook_wmi_fan"),
            ("fan_control_enabled", "0"),
            ("policy_dirty", "1"),
        ):
            transport = Fake()
            transport.values[key] = bad
            with self.assertRaises(ValueError):
                config.apply(desired(), transport)
            self.assertEqual(transport.writes, [])
        transport = Fake()
        invalid = desired()
        invalid["targets"] = [-1, 0]
        with self.assertRaises(ValueError):
            config.apply(invalid, transport)
        self.assertEqual(transport.writes, [])

    def test_success_and_automatic_without_control(self):
        for mode in ("automatic", "manual", "curve"):
            transport = Fake()
            config.apply(desired(mode), transport)
            self.assertEqual(
                transport.writes,
                [(name, value + "\n") for name, value in config.plan(desired(mode))],
            )
        transport = Fake()
        transport.values["fan_control_enabled"] = "0"
        config.apply({"schema": 1, "mode": "automatic"}, transport)
        self.assertEqual(transport.writes, [("fan_control", "automatic\n")])

    def test_every_failure_position_stops_replay(self):
        for mode in ("manual", "curve"):
            value = desired(mode)
            steps = config.plan(value)
            for index in range(len(steps)):
                transport = Fake(failure=index)
                with (
                    self.subTest(mode=mode, index=index),
                    self.assertRaises(config.ApplicationError) as caught,
                ):
                    config.apply(value, transport)
                self.assertEqual(caught.exception.stage, steps[index][0])
                expected = [(name, text + "\n") for name, text in steps[: index + 1]]
                if index == len(steps) - 1:
                    expected.append(("fan_control", "automatic\n"))
                    self.assertEqual(
                        caught.exception.recovery, "acknowledged automatic"
                    )
                elif index == 0:
                    self.assertEqual(
                        caught.exception.recovery,
                        "automatic reset failed; firmware state uncertain",
                    )
                else:
                    self.assertIsNone(caught.exception.recovery)
                self.assertEqual(transport.writes, expected)

    def test_failed_activation_and_failed_recovery_preserved(self):
        transport = Fake(failure=2, reset_failure=True)
        with self.assertRaises(config.ApplicationError) as caught:
            config.apply(desired(), transport)
        self.assertEqual(caught.exception.stage, "fan_targets")
        self.assertIn("failed:", caught.exception.recovery)
        self.assertEqual(len(transport.writes), 4)

    def test_plan_does_not_mutate_input(self):
        value = desired("curve")
        before = copy.deepcopy(value)
        config.plan(value)
        self.assertEqual(value, before)
        self.assertEqual(json.loads(json.dumps(value)), before)

    def test_filesystem_root_rejects_forged_hwmon_and_symlinks(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            victim = root / "victim"
            victim.write_text("keep this content")
            (root / "name").write_text("thinkbook_21j8")
            (root / "fan_control").symlink_to(victim)
            with self.assertRaises(ValueError):
                config.Sysfs(root)
            self.assertEqual(victim.read_text(), "keep this content")

    def test_retained_directory_noncreating_nonfollowing_io(self):
        # This intentionally mocks only the mount/root gate, never authenticity:
        # ordinary files stand in for attributes to exercise descriptor semantics.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "hwmon0"
            root.mkdir()
            (root / "name").write_text("thinkbook_21j8")
            victim = Path(directory) / "victim"
            victim.write_text("keep this content")
            (root / "fan_control").symlink_to(victim)
            descriptor = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
            with (
                patch.object(config, "open_sysfs_root", return_value=descriptor),
                config.Sysfs(root) as transport,
            ):
                self.assertEqual(transport.read("name"), "thinkbook_21j8")
                with self.assertRaises(OSError):
                    transport.write("fan_control", "automatic\n")
                with self.assertRaises(FileNotFoundError):
                    transport.write("missing", "value\n")
                with self.assertRaises(ValueError):
                    transport.write("../victim", "value\n")
                replacement = Path(directory) / "renamed"
                root.rename(replacement)
                root.mkdir()
                (root / "name").write_text("forged replacement")
                self.assertEqual(transport.read("name"), "thinkbook_21j8")
            self.assertEqual(victim.read_text(), "keep this content")
            self.assertFalse((root / "missing").exists())

    def test_reset_diagnostic_does_not_claim_automatic_ownership(self):
        transport = Fake(failure=0)
        with self.assertRaises(config.ApplicationError) as caught:
            config.apply({"schema": 1, "mode": "automatic"}, transport)
        self.assertIn("firmware state uncertain", str(caught.exception))
        self.assertEqual(transport.writes, [("fan_control", "automatic\n")])


if __name__ == "__main__":
    unittest.main()
