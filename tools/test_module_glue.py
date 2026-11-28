"""Execute selected, verbatim module.c functions with mocked kernel boundaries.

This is not a kernel scheduler/locking or delegation-lifetime test. The generated
include prevents the host harness from testing a second copy of controller logic.
"""

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

from controller_glue_source import functions

ROOT = Path(__file__).resolve().parent.parent
FUNCTIONS = (
    "pin_locked",
    "unpin_locked",
    "reset_locked",
    "expire_session_locked",
    "sample_locked",
    "session_policy_locked",
    "set_targets_locked",
    "curve_targets_locked",
    "apply_locked",
    "monitor_work",
    "fan_control_store",
    "fan_targets_store",
    "fan_control_enabled_store",
    "next_token",
    "parse_curve",
    "curve_store",
    "fan_curves_store",
    "policy_request_store",
    "policy_reconcile_store",
)


def controller_functions(source):
    return functions(source, FUNCTIONS)


class ModuleGlueTests(unittest.TestCase):
    def test_actual_stores_and_fan_recovery(self):
        with tempfile.TemporaryDirectory(prefix="tb21j8-glue-") as temporary:
            work = Path(temporary)
            (work / "module_glue.inc").write_text(
                controller_functions((ROOT / "production/module.c").read_text())
            )
            command = [
                *shlex.split(os.environ.get("HOSTCC", "cc")),
                "-std=c11",
                "-D_GNU_SOURCE",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-parameter",
                "-Wno-sign-compare",
                "-I",
                str(work),
                "-I",
                str(ROOT / "production"),
                *[
                    str(ROOT / "production" / name)
                    for name in (
                        "module_glue_test.c",
                        "control.c",
                        "transaction.c",
                        "supervisor.c",
                    )
                ],
                "-o",
                str(work / "test"),
            ]
            compiled = subprocess.run(
                command, check=False, capture_output=True, text=True
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run(
                [str(work / "test")], check=False, capture_output=True, text=True
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("module glue tests passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
