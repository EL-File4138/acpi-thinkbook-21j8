/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB21J8_CONTROLLER_CORE_H
#define TB21J8_CONTROLLER_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#define TB21J8_BUS_NAME       "io.github.el_file4138.ThinkBook21J8"
#define TB21J8_OBJECT_PATH    "/io/github/el_file4138/ThinkBook21J8"
#define TB21J8_INTERFACE_NAME "io.github.el_file4138.ThinkBook21J8.Controller1"

#define TB21J8_ERR_UNAUTHORIZED     "io.github.el_file4138.ThinkBook21J8.Error.Unauthorized"
#define TB21J8_ERR_INVALID_ARGUMENT "io.github.el_file4138.ThinkBook21J8.Error.InvalidArgument"
#define TB21J8_ERR_UNAVAILABLE      "io.github.el_file4138.ThinkBook21J8.Error.Unavailable"
#define TB21J8_ERR_BUSY             "io.github.el_file4138.ThinkBook21J8.Error.Busy"
#define TB21J8_ERR_CONTROL_DISABLED "io.github.el_file4138.ThinkBook21J8.Error.ControlDisabled"
#define TB21J8_ERR_DIRTY_STATE      "io.github.el_file4138.ThinkBook21J8.Error.DirtyState"
#define TB21J8_ERR_FAILED           "io.github.el_file4138.ThinkBook21J8.Error.Failed"

#define TB21J8_ACTION_CONTROL_FANS  "io.github.el_file4138.ThinkBook21J8.control-fans"
#define TB21J8_ACTION_CONTROL_POLICY "io.github.el_file4138.ThinkBook21J8.control-policy"
#define TB21J8_ACTION_CONTROL_POWER "io.github.el_file4138.ThinkBook21J8.control-power"
#define TB21J8_ACTION_RECONCILE     "io.github.el_file4138.ThinkBook21J8.reconcile"
#define TB21J8_ACTION_TOGGLE_CONTROL "io.github.el_file4138.ThinkBook21J8.toggle-control"
#define TB21J8_ACTION_MANAGE_CONFIG "io.github.el_file4138.ThinkBook21J8.manage-configuration"

#define TB21J8_DEFAULT_HWMON_ROOT   "/sys/class/hwmon"
#define TB21J8_DEFAULT_ACPI_ROOT    "/sys/firmware/acpi"
#define TB21J8_DEFAULT_CONFIG_PATH  "/etc/thinkbook-21j8/controller.json"
#define TB21J8_DEFAULT_LOCK_PATH    "/run/lock/thinkbook-validation.lock"

#define TB21J8_FAN_COUNT            2U
#define TB21J8_TEMP_COUNT           7U
#define TB21J8_FAN_RPM_MAX          4600U
#define TB21J8_DURATION_MIN         1U
#define TB21J8_DURATION_MAX         86400U
#define TB21J8_CURVE_MIN_POINTS     2U
#define TB21J8_CURVE_MAX_POINTS     8U
#define TB21J8_CURVE_TEMP_MAX       150000U
#define TB21J8_CURVE_HYST_MAX       20000U
#define TB21J8_CURVE_DELAY_MAX      60000U
#define TB21J8_POWER_CPL1_MIN       35U
#define TB21J8_POWER_CPL1_MAX       95U
#define TB21J8_POWER_CPL2_MIN       35U
#define TB21J8_POWER_CPL2_MAX       115U
#define TB21J8_MAX_CONFIG_BYTES     65536U
#define TB21J8_WAIT_SECONDS_MAX     60.0

struct tb21j8_err {
	const char *dbus_name;
	char msg[512];
};

struct tb21j8_options {
	const char *hwmon_root;
	const char *acpi_root;
	const char *config_path;
	const char *lock_path;
	bool allow_fake_sysfs;
	bool require_root_config;
};

struct tb21j8_sysfs {
	int dirfd;
	dev_t st_dev;
};

struct tb21j8_curve_point {
	int32_t temp_mc;
	uint32_t rpm;
};

struct tb21j8_curve {
	bool configured;
	uint32_t source;
	uint32_t hysteresis_mc;
	uint32_t rise_ms;
	uint32_t fall_ms;
	size_t point_count;
	struct tb21j8_curve_point points[TB21J8_CURVE_MAX_POINTS];
};

enum tb21j8_fan_mode {
	TB21J8_MODE_AUTOMATIC = 0,
	TB21J8_MODE_MANUAL = 1,
	TB21J8_MODE_CURVE = 2,
};

struct tb21j8_policy_req {
	bool has_base;
	char base[32];
	bool has_vstp;
	uint32_t vstp;
	bool has_vapm;
	uint32_t vapm;
	bool has_vaqm;
	uint32_t vaqm;
	bool has_viep;
	uint32_t viep;
	bool has_vibs;
	uint32_t vibs;
	bool has_gaming;
	uint32_t gaming;
	bool has_intelligent;
	uint32_t intelligent;
	bool has_sube;
	uint32_t sube;
};

struct tb21j8_config {
	enum tb21j8_fan_mode mode;
	uint32_t targets[TB21J8_FAN_COUNT];
	bool has_duration;
	uint32_t duration_seconds;
	struct tb21j8_curve curves[TB21J8_FAN_COUNT];
	bool has_policy;
	struct tb21j8_policy_req policy;
	bool has_power;
	uint32_t power_limits[2];
};

struct tb21j8_properties {
	bool available;
	bool control_enabled;
	bool power_control_qualified;
	char fan_control_mode[32];
	char platform_profile[32];
	size_t choice_count;
	char platform_profile_choices[8][32];
	bool policy_dirty;
	bool power_owned;
	bool power_dirty;
};

struct tb21j8_temp_reading {
	uint32_t channel;
	const char *label;
	int32_t temp_mc;
	bool valid;
};

struct tb21j8_telemetry {
	uint32_t fan_rpm[TB21J8_FAN_COUNT];
	struct tb21j8_temp_reading temps[TB21J8_TEMP_COUNT];
};

struct tb21j8_policy_flag_entry {
	uint8_t bit;
	const char *name;
};

extern const char *const TB21J8_TEMP_LABELS[TB21J8_TEMP_COUNT];
extern const struct tb21j8_policy_flag_entry TB21J8_POLICY_FLAG_BITS[];
extern const size_t TB21J8_POLICY_FLAG_BIT_COUNT;

struct tb21j8_status {
	struct tb21j8_properties props;
	uint32_t fan_rpm[TB21J8_FAN_COUNT];
	uint32_t fan_targets[TB21J8_FAN_COUNT];
	int32_t fan_applied[TB21J8_FAN_COUNT];
	uint64_t session_remaining_ms;
	bool safety_override;
	bool possibly_manual;
	uint32_t curve_generation;
	struct tb21j8_curve curves[TB21J8_FAN_COUNT];
	int32_t fan_last_error;
	int32_t fan_recovery_error;
	struct tb21j8_temp_reading temps[TB21J8_TEMP_COUNT];
	uint32_t policy_fcmo;
	uint32_t policy_sube;
	uint32_t policy_function;
	uint32_t policy_mode;
	uint32_t policy_flags;
	bool policy_gaming;
	uint32_t policy_smyh;
	uint32_t policy_smmc;
	uint32_t policy_saim;
	bool policy_dirty;
	int32_t policy_operation_error;
	int32_t policy_recovery_error;
	bool power_qualified;
	uint32_t power_limits[2];
	bool power_owned;
	bool power_dirty;
	int32_t power_operation_error;
	int32_t power_observation_error;
};

void tb21j8_options_default(struct tb21j8_options *opts);
void tb21j8_err_set(struct tb21j8_err *err, const char *dbus_name, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
void tb21j8_err_from_errno(struct tb21j8_err *err, int errnum, const char *context);

bool tb21j8_profile_valid(const char *profile);
int tb21j8_validate_curve(const struct tb21j8_curve *curve, const char *label,
			  struct tb21j8_err *err);
int tb21j8_validate_policy_req(const struct tb21j8_policy_req *req,
			       struct tb21j8_err *err);
int tb21j8_format_policy_req(const struct tb21j8_policy_req *req,
			     char *buf, size_t buf_size, struct tb21j8_err *err);
int tb21j8_format_curve_line(const struct tb21j8_curve *curve,
			     char *buf, size_t buf_size, struct tb21j8_err *err);

int tb21j8_parse_config_json(const char *json_text, size_t len,
			     struct tb21j8_config *out, struct tb21j8_err *err);
int tb21j8_format_config_json(const struct tb21j8_config *cfg, char **out_json,
			      struct tb21j8_err *err);
int tb21j8_config_load_trusted(const char *path, bool require_root,
			       struct tb21j8_config *out, struct tb21j8_err *err);
int tb21j8_config_save_atomic(const char *path, const struct tb21j8_config *cfg,
			      struct tb21j8_err *err);
int tb21j8_config_clear(const char *path, struct tb21j8_err *err);

int tb21j8_sysfs_open_unique(const struct tb21j8_options *opts, double wait_seconds,
			     struct tb21j8_sysfs *out, struct tb21j8_err *err);
void tb21j8_sysfs_close(struct tb21j8_sysfs *sysfs);
int tb21j8_sysfs_read(const struct tb21j8_sysfs *sysfs, const char *attr,
		      char *buf, size_t buf_size);
int tb21j8_sysfs_write(const struct tb21j8_sysfs *sysfs, const char *attr,
		       const char *value, size_t len);

int tb21j8_lock_acquire(const struct tb21j8_options *opts, int *out_fd,
			struct tb21j8_err *err);
void tb21j8_lock_release(int fd);

void tb21j8_read_properties(const struct tb21j8_options *opts,
			    struct tb21j8_properties *out);
bool tb21j8_properties_equal(const struct tb21j8_properties *a,
			     const struct tb21j8_properties *b);
int tb21j8_get_telemetry(const struct tb21j8_options *opts,
			 struct tb21j8_telemetry *out, struct tb21j8_err *err);
int tb21j8_get_status(const struct tb21j8_options *opts,
		      struct tb21j8_status *out, struct tb21j8_err *err);
int tb21j8_get_saved_config_json(const struct tb21j8_options *opts, char **out_json,
				 struct tb21j8_err *err);

int tb21j8_set_control_enabled(const struct tb21j8_options *opts, bool enabled,
			       struct tb21j8_err *err);
int tb21j8_set_fan_automatic(const struct tb21j8_options *opts, struct tb21j8_err *err);
int tb21j8_set_fan_targets(const struct tb21j8_options *opts,
			   uint32_t fan1_rpm, uint32_t fan2_rpm,
			   struct tb21j8_err *err);
int tb21j8_set_fan_timed(const struct tb21j8_options *opts,
			 uint32_t fan1_rpm, uint32_t fan2_rpm,
			 uint32_t duration_seconds, struct tb21j8_err *err);
int tb21j8_set_fan_curves(const struct tb21j8_options *opts,
			  const struct tb21j8_curve *c1,
			  const struct tb21j8_curve *c2,
			  bool activate, struct tb21j8_err *err);
int tb21j8_set_fan_curve_mode(const struct tb21j8_options *opts, struct tb21j8_err *err);

int tb21j8_set_platform_profile(const struct tb21j8_options *opts,
				const char *profile, struct tb21j8_err *err);
int tb21j8_set_policy(const struct tb21j8_options *opts,
		      const struct tb21j8_policy_req *req, struct tb21j8_err *err);
int tb21j8_reconcile_policy(const struct tb21j8_options *opts, struct tb21j8_err *err);
int tb21j8_recover_policy(const struct tb21j8_options *opts, struct tb21j8_err *err);

int tb21j8_set_power_limits(const struct tb21j8_options *opts,
			    uint32_t cpl1_watts, uint32_t cpl2_watts,
			    struct tb21j8_err *err);
int tb21j8_reconcile_power(const struct tb21j8_options *opts, struct tb21j8_err *err);

int tb21j8_apply_config_on_sysfs(const struct tb21j8_sysfs *sysfs,
				 const struct tb21j8_config *cfg,
				 struct tb21j8_err *err);
int tb21j8_apply_config_json(const struct tb21j8_options *opts,
			     const char *json_text, size_t len,
			     struct tb21j8_err *err);
int tb21j8_save_config_json(const struct tb21j8_options *opts,
			    const char *json_text, size_t len,
			    struct tb21j8_err *err);
int tb21j8_clear_config(const struct tb21j8_options *opts, struct tb21j8_err *err);
int tb21j8_restore_once(const struct tb21j8_options *opts, double wait_seconds,
			struct tb21j8_err *err);

#endif /* TB21J8_CONTROLLER_CORE_H */
