"""Source regression checks; these do not qualify callback concurrency."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = ROOT / "integration/ideapad"
DEFAULT_SOURCE = ROOT / "packaging/ideapad-upstream/ideapad-laptop.c"


def _pristine_source() -> Path:
    override = os.environ.get("IDEAPAD_SOURCE")
    return Path(override) if override else DEFAULT_SOURCE


def _apply_patches(source: Path) -> str:
    with tempfile.TemporaryDirectory() as directory:
        generated = Path(directory) / "ideapad-laptop.c"
        generated.write_bytes(source.read_bytes())
        for patch in ("bridge.patch", "delegation.patch"):
            subprocess.run(
                [
                    "patch",
                    "--batch",
                    "--forward",
                    "--fuzz=0",
                    "-p0",
                    "-i",
                    str(HERE / patch),
                ],
                cwd=directory,
                check=True,
                capture_output=True,
            )
        return generated.read_text()


class DelegationStructure(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pristine = _pristine_source()
        cls.source = _apply_patches(cls.pristine)
        cls.module = (ROOT / "production/module.c").read_text()
        cls.policy = (ROOT / "production/policy_kernel.c").read_text()

    def body(self, start, end):
        return self.source.split(start, 1)[1].split(end, 1)[0]

    def test_reproducible_patch_chain(self):
        patched = _apply_patches(self.pristine)
        self.assertEqual(patched, self.source)
        generated = HERE / "ideapad-laptop.c"
        if generated.exists() and not os.environ.get("IDEAPAD_SOURCE"):
            self.assertEqual(generated.read_text(), patched)

    def test_get_is_guarded_and_observational(self):
        body = self.body("static int tb21j8_get_locked", "static int dytc_profile_get")
        self.assertIn("lockdep_assert_held(&dytc->mutex)", body)
        self.assertLess(body.index("try_module_get"), body.index("tb_ops->get"))
        self.assertLess(body.index("tb_ops->get"), body.index("module_put"))
        self.assertNotIn("eval_dytc", body)

    def test_exact_machine_set_cannot_fall_back_to_reset(self):
        body = self.body("static int dytc_profile_set", "static int dytc_profile_probe")
        delegate = body.split("if (tb21j8_machine())", 1)[1].split(
            "if (profile == PLATFORM_PROFILE_BALANCED)", 1
        )[0]
        self.assertIn("return -ENODEV", delegate)
        self.assertIn("return err;", delegate)
        self.assertNotIn("eval_dytc", delegate)
        self.assertLess(delegate.index("try_module_get"), delegate.index("tb_ops->set"))
        self.assertLess(delegate.index("tb_ops->set"), delegate.index("module_put"))

    def test_five_choices(self):
        body = self.body(
            "static int dytc_profile_probe", "static void dytc_profile_refresh"
        )
        for name in (
            "LOW_POWER",
            "QUIET",
            "BALANCED",
            "BALANCED_PERFORMANCE",
            "PERFORMANCE",
        ):
            self.assertIn(f"set_bit(PLATFORM_PROFILE_{name}, choices)", body)

    def test_fresh_refresh_avoids_dytc_selector(self):
        body = self.body(
            "static void dytc_profile_refresh", "int ideapad_tb21j8_transaction"
        )
        delegate = body.split("if (tb21j8_machine())", 1)[1].split(
            "err = dytc_cql_command", 1
        )[0]
        self.assertIn("tb21j8_get_locked", delegate)
        self.assertIn("tb21j8_get_locked(priv->dytc, &profile) == -EBUSY", delegate)
        self.assertIn("goto notify", delegate)

    def test_lifecycle_read_gating_and_resume_refresh(self):
        read_sensor = self.module.split("static int read_sensor", 1)[1].split(
            "static int write_sensor", 1
        )[0]
        self.assertIn("data->stopping || data->suspended", read_sensor)
        self.assertIn("ret = -EBUSY;", read_sensor)
        snapshot_locked = self.policy.split("static int snapshot_locked", 1)[1].split(
            "int tb21j8_policy_snapshot", 1
        )[0]
        self.assertIn("control->blocked ? -EBUSY", snapshot_locked)
        self.assertEqual(self.module.count("tb21j8_policy_refresh("), 2)

    def test_unbind_drains_before_controller_lock(self):
        body = self.module.split("static void detach", 1)[1]
        self.assertLess(
            body.index("ideapad_tb21j8_profile_unbind"),
            body.index("mutex_lock(&data->io_lock)"),
        )
        self.assertLess(
            body.index("ideapad_tb21j8_profile_unbind"), body.index("kfree(data)")
        )

    def test_ideapad_removal_revokes_before_unpublication(self):
        body = self.body(
            "static void ideapad_shared_exit", "#define IDEAPAD_EC_TIMEOUT"
        )
        self.assertLess(
            body.index("guard(mutex)(&ideapad_shared_mutex)"),
            body.index("guard(mutex)(&priv->dytc->mutex)"),
        )
        for field in ("tb_ops", "tb_context", "tb_owner"):
            self.assertLess(
                body.index(f"{field} = NULL"), body.index("ideapad_shared = NULL")
            )

    def test_initial_pin_rejects_unloading(self):
        body = self.module.split("static int pin_locked", 1)[1].split(
            "static void unpin_locked", 1
        )[0]
        self.assertIn("if (!try_module_get(THIS_MODULE))", body)
        self.assertIn("return -ESHUTDOWN", body)
        self.assertNotIn("__module_get", body)
        apply = self.module.split("static int apply_locked", 1)[1].split(
            "static void monitor_work", 1
        )[0]
        self.assertIn("ret = pin_locked(data);\n\tif (ret)\n\t\treturn ret;", apply)
        self.assertLess(
            apply.index("pin_locked(data)"), apply.index("set_targets_locked")
        )

    def test_attachment_admission_opens_after_registration(self):
        body = self.module.split("static int attach", 1)[1].split(
            "static void detach", 1
        )[0]
        self.assertLess(
            body.index("data->stopping = true"),
            body.index("hwmon_device_register_with_info"),
        )
        self.assertLess(
            body.index("data->policy_control.blocked = true"),
            body.index("hwmon_device_register_with_info"),
        )
        self.assertLess(
            body.index("if (IS_ERR(data->hwmon))"), body.index("data->stopping = false")
        )
        self.assertLess(
            body.index("if (IS_ERR(data->hwmon))"),
            body.index(
                "data->policy_control.blocked = data->stopping || data->suspended"
            ),
        )

    def test_policy_gate_preserves_attachment_and_pm(self):
        self.assertNotIn("policy_control.blocked = false", self.module)
        self.assertEqual(
            self.module.count(
                "policy_control.blocked = data->stopping || data->suspended"
            ),
            3,
        )

    def test_provider_set_does_not_reenter_bridge(self):
        body = self.policy.split("int tb21j8_policy_provider_set", 1)[1].split(
            "void tb21j8_policy_control_init", 1
        )[0]
        self.assertIn("return execute_locked(vpc, &execution, effective)", body)
        self.assertNotIn("ideapad_tb21j8_transaction", body)


if __name__ == "__main__":
    unittest.main()
