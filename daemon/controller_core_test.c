// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include "controller_core.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file(const char *path, const char *content)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	assert(fd >= 0);
	size_t n = strlen(content);
	assert(write(fd, content, n) == (ssize_t)n);
	close(fd);
}

static void read_file(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY);
	assert(fd >= 0);
	ssize_t n = read(fd, buf, size - 1);
	assert(n >= 0);
	buf[n] = '\0';
	close(fd);
}

static void join_path(char *out, size_t sz, const char *a, const char *b)
{
	int n = snprintf(out, sz, "%s/%s", a, b);
	assert(n > 0 && (size_t)n < sz);
}

static void make_fake_hwmon(const char *root, char *hwmon_dir, size_t sz,
			    const char *acpi_dir, bool enable_control)
{
	char path[PATH_MAX];

	join_path(hwmon_dir, sz, root, "hwmon0");
	assert(mkdir(hwmon_dir, 0755) == 0);
	assert(mkdir(acpi_dir, 0755) == 0);

	const struct {
		const char *name;
		const char *val;
	} attrs[] = {
		{ "name", "thinkbook_21j8\n" },
		{ "fan_control_enabled", enable_control ? "1\n" : "0\n" },
		{ "fan_control", "automatic\n" },
		{ "fan1_input", "2100\n" },
		{ "fan2_input", "2200\n" },
		{ "fan1_target", "0\n" },
		{ "fan2_target", "0\n" },
		{ "fan_targets", "0 0\n" },
		{ "fan1_applied", "-1\n" },
		{ "fan2_applied", "-1\n" },
		{ "fan_session_remaining_ms", "0\n" },
		{ "fan_safety_override", "0\n" },
		{ "fan_possibly_manual", "0\n" },
		{ "fan_curve_generation", "0\n" },
		{ "fan1_curve", "1 0 0 0\n" },
		{ "fan2_curve", "2 0 0 0\n" },
		{ "fan_curves", "" },
		{ "fan_last_error", "0\n" },
		{ "fan_recovery_error", "0\n" },
		{ "temp1_input", "47000\n" },
		{ "temp2_input", "44000\n" },
		{ "temp3_input", "46000\n" },
		{ "temp4_input", "45000\n" },
		{ "temp5_input", "41000\n" },
		{ "temp6_input", "38000\n" },
		{ "temp7_input", "39000\n" },
		{ "policy_fcmo", "1\n" },
		{ "policy_sube", "0\n" },
		{ "policy_function", "1\n" },
		{ "policy_mode", "15\n" },
		{ "policy_flags", "1040\n" },
		{ "policy_gaming", "0\n" },
		{ "policy_smyh", "0\n" },
		{ "policy_smmc", "0\n" },
		{ "policy_saim", "0\n" },
		{ "policy_dirty", "0\n" },
		{ "policy_operation_error", "0\n" },
		{ "policy_recovery_error", "0\n" },
		{ "policy_request", "" },
		{ "policy_reconcile", "" },
		{ "power_control_qualified", "1\n" },
		{ "power1_transport", "95\n" },
		{ "power2_transport", "115\n" },
		{ "power_owned", "0\n" },
		{ "power_dirty", "0\n" },
		{ "power_operation_error", "0\n" },
		{ "power_observation_error", "0\n" },
		{ "power_request", "" },
		{ "power_reconcile", "" },
	};

	for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		join_path(path, sizeof(path), hwmon_dir, attrs[i].name);
		write_file(path, attrs[i].val);
	}
	join_path(path, sizeof(path), acpi_dir, "platform_profile");
	write_file(path, "performance\n");
	join_path(path, sizeof(path), acpi_dir, "platform_profile_choices");
	write_file(path, "low-power quiet balanced balanced-performance performance\n");
}

static void test_json_validation(void)
{
	struct tb21j8_config cfg;
	struct tb21j8_err err = { 0 };
	char *formatted = NULL;

	const char *good_curve =
		"{"
		"  \"schema\": 1,"
		"  \"mode\": \"curve\","
		"  \"curves\": ["
		"    {\"source\": 1, \"hysteresis_mc\": 3000, \"rise_ms\": 1000, \"fall_ms\": 2000, \"points\": [[45000, 1800], [80000, 4200]]},"
		"    {\"source\": 2, \"hysteresis_mc\": 3000, \"rise_ms\": 1000, \"fall_ms\": 2000, \"points\": [[45000, 1800], [80000, 4200]]}"
		"  ],"
		"  \"policy\": {\"base\": \"performance\", \"gaming\": 0},"
		"  \"power\": {\"limits\": [70, 95]}"
		"}";
	assert(tb21j8_parse_config_json(good_curve, strlen(good_curve), &cfg, &err) == 0);
	assert(cfg.mode == TB21J8_MODE_CURVE);
	assert(cfg.has_policy && strcmp(cfg.policy.base, "performance") == 0);
	assert(cfg.has_power && cfg.power_limits[0] == 70 && cfg.power_limits[1] == 95);

	assert(tb21j8_format_config_json(&cfg, &formatted, &err) == 0);
	assert(formatted != NULL);
	struct tb21j8_config roundtrip;
	assert(tb21j8_parse_config_json(formatted, strlen(formatted), &roundtrip, &err) == 0);
	assert(roundtrip.mode == TB21J8_MODE_CURVE);
	assert(roundtrip.power_limits[0] == 70 && roundtrip.power_limits[1] == 95);
	free(formatted);

	/* Duplicate keys must be rejected */
	const char *dup_keys = "{\"schema\": 1, \"mode\": \"automatic\", \"mode\": \"automatic\"}";
	assert(tb21j8_parse_config_json(dup_keys, strlen(dup_keys), &cfg, &err) < 0);

	/* Manual + power rejected */
	const char *manual_power = "{\"schema\": 1, \"mode\": \"manual\", \"targets\": [3000, 3000], \"power\": {\"limits\": [70, 85]}}";
	assert(tb21j8_parse_config_json(manual_power, strlen(manual_power), &cfg, &err) < 0);

	/* CPL1 > CPL2 rejected */
	const char *bad_power = "{\"schema\": 1, \"mode\": \"automatic\", \"power\": {\"limits\": [90, 80]}}";
	assert(tb21j8_parse_config_json(bad_power, strlen(bad_power), &cfg, &err) < 0);

	/* Base + explicit vaqm conflict rejected (base owns VAQM) */
	const char *bad_policy = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"base\": \"performance\", \"vaqm\": 1}}";
	assert(tb21j8_parse_config_json(bad_policy, strlen(bad_policy), &cfg, &err) < 0);
	const char *bad_quiet_vaqm = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"base\": \"quiet\", \"vaqm\": 0}}";
	assert(tb21j8_parse_config_json(bad_quiet_vaqm, strlen(bad_quiet_vaqm), &cfg, &err) < 0);

	/* Base + conflicting SUBE rejected */
	const char *bad_perf_sube = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"base\": \"performance\", \"sube\": 0}}";
	assert(tb21j8_parse_config_json(bad_perf_sube, strlen(bad_perf_sube), &cfg, &err) < 0);
	const char *bad_bp_sube = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"base\": \"balanced-performance\", \"sube\": 1}}";
	assert(tb21j8_parse_config_json(bad_bp_sube, strlen(bad_bp_sube), &cfg, &err) < 0);

	/* Intelligent mode + quiet/VAQM or VAPM conflict rejected */
	const char *bad_intel_quiet = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"base\": \"quiet\", \"intelligent\": 1}}";
	assert(tb21j8_parse_config_json(bad_intel_quiet, strlen(bad_intel_quiet), &cfg, &err) < 0);
	const char *bad_intel_vapm = "{\"schema\": 1, \"mode\": \"automatic\", \"policy\": {\"vapm\": 1, \"intelligent\": 2}}";
	assert(tb21j8_parse_config_json(bad_intel_vapm, strlen(bad_intel_vapm), &cfg, &err) < 0);

	/* Unknown key rejected */
	const char *extra_key = "{\"schema\": 1, \"mode\": \"automatic\", \"bogus\": 1}";
	assert(tb21j8_parse_config_json(extra_key, strlen(extra_key), &cfg, &err) < 0);

	/* Non-monotonic curve temperature rejected */
	const char *bad_curve =
		"{\"schema\": 1, \"mode\": \"curve\", \"curves\": ["
		"{\"source\": 1, \"hysteresis_mc\": 0, \"rise_ms\": 0, \"fall_ms\": 0, \"points\": [[60000, 2000], [60000, 3000]]},"
		"{\"source\": 2, \"hysteresis_mc\": 0, \"rise_ms\": 0, \"fall_ms\": 0, \"points\": [[40000, 2000], [60000, 3000]]}"
		"]}";
	assert(tb21j8_parse_config_json(bad_curve, strlen(bad_curve), &cfg, &err) < 0);
}

static void test_sysfs_operations_and_restore(void)
{
	const char *tmp_base = getenv("TMPDIR");
	char tmpdir[PATH_MAX];
	if (!tmp_base || !*tmp_base)
		tmp_base = "/tmp";
	join_path(tmpdir, sizeof(tmpdir), tmp_base, "tb21j8-core-test-XXXXXX");
	assert(mkdtemp(tmpdir) != NULL);

	char hwmon_root[PATH_MAX], hwmon0[PATH_MAX], acpi_dir[PATH_MAX];
	char config_path[PATH_MAX], lock_path[PATH_MAX], attr_path[PATH_MAX], buf[512];

	join_path(hwmon_root, sizeof(hwmon_root), tmpdir, "hwmon");
	join_path(acpi_dir, sizeof(acpi_dir), tmpdir, "acpi");
	join_path(config_path, sizeof(config_path), tmpdir, "controller.json");
	join_path(lock_path, sizeof(lock_path), tmpdir, "controller.lock");
	assert(mkdir(hwmon_root, 0755) == 0);
	make_fake_hwmon(hwmon_root, hwmon0, sizeof(hwmon0), acpi_dir, true);

	struct tb21j8_options opts;
	tb21j8_options_default(&opts);
	opts.hwmon_root = hwmon_root;
	opts.acpi_root = acpi_dir;
	opts.config_path = config_path;
	opts.lock_path = lock_path;
	opts.allow_fake_sysfs = true;
	opts.require_root_config = false;

	struct tb21j8_err err = { 0 };
	struct tb21j8_status st;
	assert(tb21j8_get_status(&opts, &st, &err) == 0);
	assert(st.props.available && st.props.control_enabled && st.power_qualified);
	assert(st.fan_rpm[0] == 2100 && st.fan_rpm[1] == 2200);
	assert(st.power_limits[0] == 95 && st.power_limits[1] == 115);
	assert(st.props.choice_count == 5);

	/* Fan timed writes targets + timed duration */
	assert(tb21j8_set_fan_timed(&opts, 3200, 3400, 120, &err) == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "fan_targets");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "3200 3400\n") == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "fan_control");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "timed 120\n") == 0);

	/* Power blocked while fan_possibly_manual=1 */
	join_path(attr_path, sizeof(attr_path), hwmon0, "fan_possibly_manual");
	write_file(attr_path, "1\n");
	assert(tb21j8_set_power_limits(&opts, 70, 85, &err) == -EBUSY);
	assert(strcmp(err.dbus_name, TB21J8_ERR_BUSY) == 0);

	/* Clear manual and write power */
	write_file(attr_path, "0\n");
	assert(tb21j8_set_power_limits(&opts, 70, 85, &err) == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "power_request");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "70 85\n") == 0);

	/* Dirty power blocks writes until reconciled */
	join_path(attr_path, sizeof(attr_path), hwmon0, "power_dirty");
	write_file(attr_path, "1\n");
	assert(tb21j8_set_power_limits(&opts, 80, 95, &err) == -EUCLEAN);
	assert(strcmp(err.dbus_name, TB21J8_ERR_DIRTY_STATE) == 0);
	assert(tb21j8_reconcile_power(&opts, &err) == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "power_reconcile");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "adopt\n") == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "power_dirty");
	write_file(attr_path, "0\n");

	/* Save, read back, restore, clear */
	const char *cfg_json =
		"{\"schema\": 1, \"mode\": \"curve\","
		"\"curves\": ["
		"{\"source\": 1, \"hysteresis_mc\": 3000, \"rise_ms\": 1000, \"fall_ms\": 2000, \"points\": [[50000, 2000], [80000, 4200]]},"
		"{\"source\": 2, \"hysteresis_mc\": 3000, \"rise_ms\": 1000, \"fall_ms\": 2000, \"points\": [[50000, 2000], [80000, 4200]]}"
		"],"
		"\"policy\": {\"base\": \"balanced\"},"
		"\"power\": {\"limits\": [65, 85]}}";
	assert(tb21j8_save_config_json(&opts, cfg_json, strlen(cfg_json), &err) == 0);
	char *saved = NULL;
	assert(tb21j8_get_saved_config_json(&opts, &saved, &err) == 0);
	assert(saved && strstr(saved, "\"balanced\"") != NULL);
	free(saved);

	assert(tb21j8_restore_once(&opts, 1.0, &err) == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "policy_request");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "base=balanced\n") == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "power_request");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "65 85\n") == 0);
	join_path(attr_path, sizeof(attr_path), hwmon0, "fan_control");
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "curve\n") == 0);

	/* Duplicate hwmon rejection */
	char hwmon1[PATH_MAX];
	join_path(hwmon1, sizeof(hwmon1), hwmon_root, "hwmon1");
	assert(mkdir(hwmon1, 0755) == 0);
	join_path(attr_path, sizeof(attr_path), hwmon1, "name");
	write_file(attr_path, "thinkbook_21j8\n");
	struct tb21j8_sysfs s = { .dirfd = -1 };
	assert(tb21j8_sysfs_open_unique(&opts, 0.5, &s, &err) == -EEXIST);

	/* Clear config */
	assert(tb21j8_clear_config(&opts, &err) == 0);
	assert(tb21j8_get_saved_config_json(&opts, &saved, &err) == 0);
	assert(saved && saved[0] == '\0');
	free(saved);

	/* Disabled control fails with ControlDisabled */
	unlink(attr_path);
	rmdir(hwmon1);
	join_path(attr_path, sizeof(attr_path), hwmon0, "fan_control_enabled");
	write_file(attr_path, "0\n");
	assert(tb21j8_set_fan_targets(&opts, 3000, 3000, &err) == -EPERM);
	assert(strcmp(err.dbus_name, TB21J8_ERR_CONTROL_DISABLED) == 0);

	/* Runtime enable_control toggle writes fan_control_enabled */
	assert(tb21j8_set_control_enabled(&opts, true, &err) == 0);
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "1\n") == 0);
	assert(tb21j8_set_control_enabled(&opts, false, &err) == 0);
	read_file(attr_path, buf, sizeof(buf));
	assert(strcmp(buf, "0\n") == 0);
}

int main(void)
{
	test_json_validation();
	test_sysfs_operations_and_restore();
	printf("controller_core_test: ok\n");
	return 0;
}
