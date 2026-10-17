import contextlib
import errno
import json
import stat
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import controller_restore as restore


class Transport:
    def __init__(self, name, errors=None):
        self.name = name
        self.errors = errors or {}
        self.closed = False

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.closed = True

    def read(self, name):
        if name in self.errors:
            raise self.errors[name]
        return self.name


class RestorationTests(unittest.TestCase):
    def test_trusted_file_and_validation(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "desired.json"
            desired = {"schema": 1, "mode": "automatic"}
            path.write_text(json.dumps(desired))
            info = SimpleNamespace(st_uid=0, st_mode=stat.S_IFREG | 0o644)
            with mock.patch.object(restore.os, "fstat", return_value=info):
                self.assertEqual(restore.trusted_configuration(path), desired)
                path.write_text('{"schema":1,"mode":"automatic","schema":1}')
                with self.assertRaises(ValueError):
                    restore.trusted_configuration(path)
                path.write_bytes(b" " * (restore.config.MAX_BYTES + 1))
                with self.assertRaises(ValueError):
                    restore.trusted_configuration(path)

    def test_refuse_untrusted_or_symlink_configuration(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "desired.json"
            path.write_text('{"schema":1,"mode":"automatic"}')
            for uid, mode in ((1000, 0o600), (0, 0o666), (0, 0o620)):
                info = SimpleNamespace(st_uid=uid, st_mode=stat.S_IFREG | mode)
                with (
                    mock.patch.object(restore.os, "fstat", return_value=info),
                    self.assertRaises(ValueError),
                ):
                    restore.trusted_configuration(path)
            link = Path(temporary) / "link"
            link.symlink_to(path)
            with self.assertRaises(OSError):
                restore.trusted_configuration(link)

    def discovery(self, names):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            transports = []
            for index, name in enumerate(names):
                (root / f"hwmon{index}").mkdir()
                transports.append(Transport(name))
            with mock.patch.object(restore.config, "Sysfs", side_effect=transports):
                if names.count("thinkbook_21j8") != 1:
                    with self.assertRaises(ValueError), restore.controller(root):
                        self.fail("ambiguous controller selected")
                else:
                    with restore.controller(root) as transport:
                        self.assertEqual(transport.name, "thinkbook_21j8")
                        self.assertFalse(transport.closed)
            self.assertTrue(all(t.closed for t in transports))

    def test_discovery_requires_unique_retained_controller(self):
        for names in (
            [],
            ["other"],
            ["thinkbook_21j8", "thinkbook_21j8"],
            ["other", "thinkbook_21j8"],
        ):
            self.discovery(names)

    def test_discovery_waits_for_deferred_hwmon_and_ebusy_readiness(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            busy = Transport(
                "thinkbook_21j8", {"temp1_input": OSError(errno.EBUSY, "busy")}
            )
            ready = Transport("thinkbook_21j8")
            attempts = {"n": 0}

            def fake_sysfs(_path):
                return [busy, ready][attempts["n"] - 1]

            def fake_sleep(_duration):
                attempts["n"] += 1
                if attempts["n"] == 1:
                    (root / "hwmon0").mkdir()

            with (
                mock.patch.object(restore.config, "Sysfs", side_effect=fake_sysfs),
                mock.patch.object(
                    restore.time, "sleep", side_effect=fake_sleep
                ) as sleep,
                restore.controller(
                    root, wait_seconds=5.0, poll_interval=0.05
                ) as transport,
            ):
                self.assertIs(transport, ready)
                self.assertFalse(ready.closed)
                self.assertTrue(busy.closed)
                self.assertEqual(sleep.call_count, 2)
            self.assertTrue(ready.closed)

    def test_discovery_duplicate_fails_immediately_even_with_wait(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "hwmon0").mkdir()
            (root / "hwmon1").mkdir()
            transports = [Transport("thinkbook_21j8"), Transport("thinkbook_21j8")]
            with (
                mock.patch.object(restore.config, "Sysfs", side_effect=transports),
                mock.patch.object(restore.time, "sleep") as sleep,
                self.assertRaises(ValueError),
            ):
                with restore.controller(root, wait_seconds=5.0):
                    self.fail("ambiguous controller selected")
            sleep.assert_not_called()
            self.assertTrue(all(t.closed for t in transports))

    def test_wait_seconds_bounds_checked(self):
        for bad in (-1.0, 61.0, float("nan")):
            with self.assertRaises(ValueError), restore.controller(wait_seconds=bad):
                self.fail("invalid wait accepted")

    def test_restore_has_no_retry_or_reconciliation(self):
        desired = {"schema": 1, "mode": "automatic"}
        transport = Transport("thinkbook_21j8")
        with (
            mock.patch.object(restore, "trusted_configuration", return_value=desired),
            mock.patch.object(restore.config, "machine_lock", contextlib.nullcontext),
            mock.patch.object(
                restore, "controller", return_value=contextlib.nullcontext(transport)
            ),
            mock.patch.object(
                restore.config, "apply", side_effect=OSError("uncertain")
            ) as apply,
        ):
            with self.assertRaises(OSError):
                restore.restore()
            apply.assert_called_once_with(desired, transport)

    def test_deployment_files_are_opt_in_not_installation(self):
        root = Path(__file__).resolve().parent.parent / "integration/systemd"
        unit = (root / "thinkbook-21j8-restore.service").read_text()
        hook = (root / "thinkbook-21j8-sleep").read_text()
        self.assertIn("Type=oneshot", unit)
        self.assertNotIn("RemainAfterExit=yes", unit)
        self.assertIn("TimeoutStartSec=infinity", unit)
        self.assertIn("systemd-udevd.service", unit)
        self.assertIn("systemd-suspend.service", unit)
        self.assertIn("--wait-seconds", unit)
        self.assertIn("is-enabled", hook)
        self.assertIn("--no-block start", hook)
        self.assertNotIn("modprobe", hook + unit)
        self.assertNotIn("controller_restore", hook)

    def test_sleep_hook_schedules_only_enabled_post_sleep_actions(self):
        import os
        import subprocess

        hook = (
            Path(__file__).resolve().parent.parent
            / "integration/systemd/thinkbook-21j8-sleep"
        ).read_text()
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            systemctl = root / "systemctl"
            systemctl.write_text(
                '#!/bin/sh\nprintf "%s\\n" "$*" >> "$CALLS"\ncase "$1" in --quiet) exit "$ENABLED_STATUS";; esac\n'
            )
            systemctl.chmod(0o755)
            script = root / "hook"
            script.write_text(hook.replace("/usr/bin/systemctl", str(systemctl)))
            calls = root / "calls"
            for phase, action, enabled, expected in (
                ("post", "suspend", "0", 2),
                ("post", "hibernate", "0", 2),
                ("post", "hybrid-sleep", "0", 2),
                ("post", "suspend-then-hibernate", "0", 2),
                ("post", "suspend", "1", 1),
                ("pre", "suspend", "0", 0),
                ("post", "unknown", "0", 0),
            ):
                calls.write_text("")
                result = subprocess.run(
                    ["/bin/sh", str(script), phase, action],
                    env={**os.environ, "CALLS": str(calls), "ENABLED_STATUS": enabled},
                    check=False,
                )
                self.assertEqual(result.returncode, 0)
                observed = calls.read_text().splitlines()
                self.assertEqual(len(observed), expected, (phase, action, enabled))
                if expected == 2:
                    self.assertEqual(
                        observed[1], "--no-block start thinkbook-21j8-restore.service"
                    )


if __name__ == "__main__":
    unittest.main()
