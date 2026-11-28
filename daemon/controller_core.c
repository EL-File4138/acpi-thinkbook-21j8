// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include "controller_core.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <systemd/sd-json.h>
#include <time.h>
#include <unistd.h>

#ifndef SYSFS_MAGIC
#define SYSFS_MAGIC 0x62656572U
#endif

const char *const TB21J8_TEMP_LABELS[TB21J8_TEMP_COUNT] = {
	"CPU DTS",
	"GPU DTS",
	"CPU thermistor",
	"GPU thermistor",
	"Charge thermistor",
	"Ambient",
	"USB 5V",
};

const struct tb21j8_policy_flag_entry TB21J8_POLICY_FLAG_BITS[] = {
	{ 0,  "vstd" },
	{ 2,  "vfbc" },
	{ 3,  "vmyh" },
	{ 4,  "vstp" },
	{ 5,  "vapm" },
	{ 6,  "vaqm" },
	{ 7,  "viep" },
	{ 8,  "vibs" },
	{ 10, "vaaa" },
	{ 11, "vmmc" },
	{ 13, "vaim" },
};

const size_t TB21J8_POLICY_FLAG_BIT_COUNT =
	sizeof(TB21J8_POLICY_FLAG_BITS) / sizeof(TB21J8_POLICY_FLAG_BITS[0]);

static const char *const VALID_PROFILES[] = {
	"low-power",
	"quiet",
	"balanced",
	"balanced-performance",
	"performance",
};

void tb21j8_options_default(struct tb21j8_options *opts)
{
	memset(opts, 0, sizeof(*opts));
	opts->hwmon_root = TB21J8_DEFAULT_HWMON_ROOT;
	opts->acpi_root = TB21J8_DEFAULT_ACPI_ROOT;
	opts->config_path = TB21J8_DEFAULT_CONFIG_PATH;
	opts->lock_path = TB21J8_DEFAULT_LOCK_PATH;
	opts->allow_fake_sysfs = false;
	opts->require_root_config = (geteuid() == 0);
}

void tb21j8_err_set(struct tb21j8_err *err, const char *dbus_name, const char *fmt, ...)
{
	va_list ap;

	if (!err)
		return;
	err->dbus_name = dbus_name ? dbus_name : TB21J8_ERR_FAILED;
	va_start(ap, fmt);
	vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
	va_end(ap);
}

static const char *classify_errno(int errnum)
{
	switch (errnum) {
	case EPERM:
	case EACCES:
		return TB21J8_ERR_CONTROL_DISABLED;
	case EBUSY:
	case EAGAIN:
		return TB21J8_ERR_BUSY;
	case EINVAL:
	case ERANGE:
		return TB21J8_ERR_INVALID_ARGUMENT;
	case ENODEV:
	case ENOENT:
		return TB21J8_ERR_UNAVAILABLE;
	case EUCLEAN:
		return TB21J8_ERR_DIRTY_STATE;
	default:
		return TB21J8_ERR_FAILED;
	}
}

void tb21j8_err_from_errno(struct tb21j8_err *err, int errnum, const char *context)
{
	if (!err)
		return;
	if (errnum < 0)
		errnum = -errnum;
	if (context && *context)
		tb21j8_err_set(err, classify_errno(errnum), "%s: %s", context, strerror(errnum));
	else
		tb21j8_err_set(err, classify_errno(errnum), "%s", strerror(errnum));
}

bool tb21j8_profile_valid(const char *profile)
{
	if (!profile)
		return false;
	for (size_t i = 0; i < sizeof(VALID_PROFILES) / sizeof(VALID_PROFILES[0]); i++) {
		if (strcmp(profile, VALID_PROFILES[i]) == 0)
			return true;
	}
	return false;
}

static void trim_trailing_ws(char *s)
{
	size_t n = strlen(s);

	while (n > 0 && isspace((unsigned char)s[n - 1]))
		s[--n] = '\0';
}

static int parse_i64_strict(const char *s, int64_t *out)
{
	char *end = NULL;
	long long val;

	if (!s)
		return -EINVAL;
	while (isspace((unsigned char)*s))
		s++;
	if (*s == '\0')
		return -EINVAL;
	errno = 0;
	val = strtoll(s, &end, 10);
	if (errno != 0 || end == s)
		return -EINVAL;
	while (isspace((unsigned char)*end))
		end++;
	if (*end != '\0')
		return -EINVAL;
	*out = (int64_t)val;
	return 0;
}

static int parse_u64_strict(const char *s, uint64_t *out)
{
	char *end = NULL;
	unsigned long long val;

	if (!s)
		return -EINVAL;
	while (isspace((unsigned char)*s))
		s++;
	if (*s == '\0' || *s == '-')
		return -EINVAL;
	errno = 0;
	val = strtoull(s, &end, 10);
	if (errno != 0 || end == s)
		return -EINVAL;
	while (isspace((unsigned char)*end))
		end++;
	if (*end != '\0')
		return -EINVAL;
	*out = (uint64_t)val;
	return 0;
}

int tb21j8_validate_curve(const struct tb21j8_curve *curve, const char *label,
			  struct tb21j8_err *err)
{
	if (!curve) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "%s: missing curve", label);
		return -EINVAL;
	}
	if (curve->source < 1 || curve->source > TB21J8_TEMP_COUNT) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.source: expected integer 1..%u", label, TB21J8_TEMP_COUNT);
		return -EINVAL;
	}
	if (curve->hysteresis_mc > TB21J8_CURVE_HYST_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.hysteresis_mc: expected integer 0..%u",
			       label, TB21J8_CURVE_HYST_MAX);
		return -EINVAL;
	}
	if (curve->rise_ms > TB21J8_CURVE_DELAY_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.rise_ms: expected integer 0..%u",
			       label, TB21J8_CURVE_DELAY_MAX);
		return -EINVAL;
	}
	if (curve->fall_ms > TB21J8_CURVE_DELAY_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.fall_ms: expected integer 0..%u",
			       label, TB21J8_CURVE_DELAY_MAX);
		return -EINVAL;
	}
	if (curve->point_count < TB21J8_CURVE_MIN_POINTS ||
	    curve->point_count > TB21J8_CURVE_MAX_POINTS) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.points: expected %u..%u points",
			       label, TB21J8_CURVE_MIN_POINTS, TB21J8_CURVE_MAX_POINTS);
		return -EINVAL;
	}
	for (size_t i = 0; i < curve->point_count; i++) {
		int32_t t = curve->points[i].temp_mc;
		uint32_t r = curve->points[i].rpm;

		if (t < 0 || (uint32_t)t > TB21J8_CURVE_TEMP_MAX) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s.points[%zu]: temperature out of 0..%u mC",
				       label, i, TB21J8_CURVE_TEMP_MAX);
			return -EINVAL;
		}
		if (r > TB21J8_FAN_RPM_MAX) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s.points[%zu]: RPM out of 0..%u",
				       label, i, TB21J8_FAN_RPM_MAX);
			return -EINVAL;
		}
		if (i > 0) {
			if (t <= curve->points[i - 1].temp_mc) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.points: temperatures must strictly increase",
					       label);
				return -EINVAL;
			}
			if (r < curve->points[i - 1].rpm) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.points: RPM values must be non-decreasing",
					       label);
				return -EINVAL;
			}
		}
	}
	return 0;
}

static bool policy_has_any(const struct tb21j8_policy_req *req)
{
	return req->has_base || req->has_vstp || req->has_vapm || req->has_vaqm ||
	       req->has_viep || req->has_vibs || req->has_gaming ||
	       req->has_intelligent || req->has_sube;
}

int tb21j8_validate_policy_req(const struct tb21j8_policy_req *req,
			       struct tb21j8_err *err)
{
	if (!req || !policy_has_any(req)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "policy request must contain at least one field");
		return -EINVAL;
	}
	if (req->has_base && !tb21j8_profile_valid(req->base)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "unknown platform profile: %s", req->base);
		return -EINVAL;
	}
	if ((req->has_vstp && req->vstp > 1) ||
	    (req->has_vapm && req->vapm > 1) ||
	    (req->has_vaqm && req->vaqm > 1) ||
	    (req->has_viep && req->viep > 1) ||
	    (req->has_vibs && req->vibs > 1) ||
	    (req->has_gaming && req->gaming > 1) ||
	    (req->has_sube && req->sube > 1)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "policy boolean flag must be 0 or 1");
		return -EINVAL;
	}
	if (req->has_intelligent && req->intelligent > 2) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "intelligent must be 0, 1, or 2");
		return -EINVAL;
	}
	if (req->has_base && req->has_vaqm) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "vaqm cannot be combined with base profile (base owns VAQM)");
		return -EINVAL;
	}
	if (req->has_base && strcmp(req->base, "performance") == 0 &&
	    req->has_sube && req->sube == 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "sube=0 conflicts with base=performance");
		return -EINVAL;
	}
	if (req->has_base && strcmp(req->base, "balanced-performance") == 0 &&
	    req->has_sube && req->sube == 1) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "sube=1 conflicts with base=balanced-performance");
		return -EINVAL;
	}
	if (req->has_intelligent && req->intelligent >= 1 &&
	    ((req->has_base && strcmp(req->base, "quiet") == 0) ||
	     (req->has_vaqm && req->vaqm == 1) ||
	     (req->has_vapm && req->vapm == 1))) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "intelligent mode conflicts with quiet/VAQM or VAPM");
		return -EINVAL;
	}
	return 0;
}

static int append_fmt(char *buf, size_t buf_size, size_t *pos, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));

static int append_fmt(char *buf, size_t buf_size, size_t *pos, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*pos >= buf_size)
		return -ENOBUFS;
	va_start(ap, fmt);
	n = vsnprintf(buf + *pos, buf_size - *pos, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= buf_size - *pos)
		return -ENOBUFS;
	*pos += (size_t)n;
	return 0;
}

int tb21j8_format_policy_req(const struct tb21j8_policy_req *req,
			     char *buf, size_t buf_size, struct tb21j8_err *err)
{
	size_t pos = 0;
	int r;

	r = tb21j8_validate_policy_req(req, err);
	if (r < 0)
		return r;

	/* Deterministic sorted key order matching kernel policy_request parser. */
	if (req->has_base && append_fmt(buf, buf_size, &pos, "%sbase=%s", pos ? " " : "", req->base) < 0)
		goto oob;
	if (req->has_gaming && append_fmt(buf, buf_size, &pos, "%sgaming=%u", pos ? " " : "", req->gaming) < 0)
		goto oob;
	if (req->has_intelligent && append_fmt(buf, buf_size, &pos, "%sintelligent=%u", pos ? " " : "", req->intelligent) < 0)
		goto oob;
	if (req->has_sube && append_fmt(buf, buf_size, &pos, "%ssube=%u", pos ? " " : "", req->sube) < 0)
		goto oob;
	if (req->has_vapm && append_fmt(buf, buf_size, &pos, "%svapm=%u", pos ? " " : "", req->vapm) < 0)
		goto oob;
	if (req->has_vaqm && append_fmt(buf, buf_size, &pos, "%svaqm=%u", pos ? " " : "", req->vaqm) < 0)
		goto oob;
	if (req->has_vibs && append_fmt(buf, buf_size, &pos, "%svibs=%u", pos ? " " : "", req->vibs) < 0)
		goto oob;
	if (req->has_viep && append_fmt(buf, buf_size, &pos, "%sviep=%u", pos ? " " : "", req->viep) < 0)
		goto oob;
	if (req->has_vstp && append_fmt(buf, buf_size, &pos, "%svstp=%u", pos ? " " : "", req->vstp) < 0)
		goto oob;
	if (append_fmt(buf, buf_size, &pos, "\n") < 0)
		goto oob;
	return 0;

oob:
	tb21j8_err_set(err, TB21J8_ERR_FAILED, "policy request buffer overflow");
	return -ENOBUFS;
}

int tb21j8_format_curve_line(const struct tb21j8_curve *curve,
			     char *buf, size_t buf_size, struct tb21j8_err *err)
{
	size_t pos = 0;
	int r;

	r = tb21j8_validate_curve(curve, "curve", err);
	if (r < 0)
		return r;
	if (append_fmt(buf, buf_size, &pos, "%u %u %u %u",
		       curve->source, curve->hysteresis_mc,
		       curve->rise_ms, curve->fall_ms) < 0)
		goto oob;
	for (size_t i = 0; i < curve->point_count; i++) {
		if (append_fmt(buf, buf_size, &pos, " %d:%u",
			       curve->points[i].temp_mc, curve->points[i].rpm) < 0)
			goto oob;
	}
	return 0;

oob:
	tb21j8_err_set(err, TB21J8_ERR_FAILED, "curve text buffer overflow");
	return -ENOBUFS;
}

/* ---------- JSON validation (sd-json) ---------- */

static int json_check_no_duplicate_keys(sd_json_variant *v, int depth, struct tb21j8_err *err)
{
	size_t n;

	if (!v)
		return 0;
	if (depth > 32) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "JSON nesting too deep");
		return -EINVAL;
	}
	if (sd_json_variant_is_object(v)) {
		n = sd_json_variant_elements(v);
		for (size_t i = 0; i < n; i += 2) {
			sd_json_variant *ki = sd_json_variant_by_index(v, i);
			sd_json_variant *vi = sd_json_variant_by_index(v, i + 1);
			const char *si = sd_json_variant_string(ki);

			if (!si)
				return -EINVAL;
			for (size_t j = 0; j < i; j += 2) {
				const char *sj = sd_json_variant_string(
					sd_json_variant_by_index(v, j));
				if (sj && strcmp(si, sj) == 0) {
					tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
						       "duplicate JSON key: %s", si);
					return -EINVAL;
				}
			}
			if (json_check_no_duplicate_keys(vi, depth + 1, err) < 0)
				return -EINVAL;
		}
	} else if (sd_json_variant_is_array(v)) {
		n = sd_json_variant_elements(v);
		for (size_t i = 0; i < n; i++) {
			if (json_check_no_duplicate_keys(
				    sd_json_variant_by_index(v, i), depth + 1, err) < 0)
				return -EINVAL;
		}
	}
	return 0;
}

static int json_read_u32_range(sd_json_variant *v, uint32_t min_v, uint32_t max_v,
			       const char *label, uint32_t *out, struct tb21j8_err *err)
{
	uint64_t u;

	if (!v || sd_json_variant_is_boolean(v)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s: expected integer %u..%u", label, min_v, max_v);
		return -EINVAL;
	}
	if (sd_json_variant_is_unsigned(v)) {
		u = sd_json_variant_unsigned(v);
	} else if (sd_json_variant_is_integer(v)) {
		int64_t i = sd_json_variant_integer(v);
		if (i < 0) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s: expected integer %u..%u", label, min_v, max_v);
			return -EINVAL;
		}
		u = (uint64_t)i;
	} else {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s: expected integer %u..%u", label, min_v, max_v);
		return -EINVAL;
	}
	if (u < min_v || u > max_v) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s: expected integer %u..%u", label, min_v, max_v);
		return -EINVAL;
	}
	*out = (uint32_t)u;
	return 0;
}

static int json_parse_curve(sd_json_variant *v, const char *label,
			    struct tb21j8_curve *out, struct tb21j8_err *err)
{
	size_t n;
	sd_json_variant *pts;
	bool seen_src = false, seen_hyst = false, seen_rise = false, seen_fall = false, seen_pts = false;

	memset(out, 0, sizeof(*out));
	if (!v || !sd_json_variant_is_object(v)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "%s: expected curve object", label);
		return -EINVAL;
	}
	n = sd_json_variant_elements(v);
	for (size_t i = 0; i < n; i += 2) {
		const char *k = sd_json_variant_string(sd_json_variant_by_index(v, i));
		sd_json_variant *val = sd_json_variant_by_index(v, i + 1);
		char sublabel[64];

		snprintf(sublabel, sizeof(sublabel), "%s.%s", label, k);
		if (strcmp(k, "source") == 0) {
			if (json_read_u32_range(val, 1, TB21J8_TEMP_COUNT, sublabel, &out->source, err) < 0)
				return -EINVAL;
			seen_src = true;
		} else if (strcmp(k, "hysteresis_mc") == 0) {
			if (json_read_u32_range(val, 0, TB21J8_CURVE_HYST_MAX, sublabel, &out->hysteresis_mc, err) < 0)
				return -EINVAL;
			seen_hyst = true;
		} else if (strcmp(k, "rise_ms") == 0) {
			if (json_read_u32_range(val, 0, TB21J8_CURVE_DELAY_MAX, sublabel, &out->rise_ms, err) < 0)
				return -EINVAL;
			seen_rise = true;
		} else if (strcmp(k, "fall_ms") == 0) {
			if (json_read_u32_range(val, 0, TB21J8_CURVE_DELAY_MAX, sublabel, &out->fall_ms, err) < 0)
				return -EINVAL;
			seen_fall = true;
		} else if (strcmp(k, "points") == 0) {
			pts = val;
			seen_pts = true;
		} else {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s: unexpected key '%s'", label, k);
			return -EINVAL;
		}
	}
	if (!seen_src || !seen_hyst || !seen_rise || !seen_fall || !seen_pts) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s: missing required curve field", label);
		return -EINVAL;
	}
	if (!sd_json_variant_is_array(pts)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.points: expected array", label);
		return -EINVAL;
	}
	out->point_count = sd_json_variant_elements(pts);
	if (out->point_count < TB21J8_CURVE_MIN_POINTS ||
	    out->point_count > TB21J8_CURVE_MAX_POINTS) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s.points: expected %u..%u points",
			       label, TB21J8_CURVE_MIN_POINTS, TB21J8_CURVE_MAX_POINTS);
		return -EINVAL;
	}
	for (size_t i = 0; i < out->point_count; i++) {
		sd_json_variant *pair = sd_json_variant_by_index(pts, i);
		uint32_t t = 0, r = 0;
		char plabel[64];

		if (!sd_json_variant_is_array(pair) || sd_json_variant_elements(pair) != 2) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s.points[%zu]: expected [millidegrees, RPM]", label, i);
			return -EINVAL;
		}
		snprintf(plabel, sizeof(plabel), "%s.points[%zu][0]", label, i);
		if (json_read_u32_range(sd_json_variant_by_index(pair, 0),
					0, TB21J8_CURVE_TEMP_MAX, plabel, &t, err) < 0)
			return -EINVAL;
		snprintf(plabel, sizeof(plabel), "%s.points[%zu][1]", label, i);
		if (json_read_u32_range(sd_json_variant_by_index(pair, 1),
					0, TB21J8_FAN_RPM_MAX, plabel, &r, err) < 0)
			return -EINVAL;
		out->points[i].temp_mc = (int32_t)t;
		out->points[i].rpm = r;
	}
	out->configured = true;
	return tb21j8_validate_curve(out, label, err);
}

static int json_parse_policy(sd_json_variant *v, struct tb21j8_policy_req *out,
			     struct tb21j8_err *err)
{
	size_t n;

	memset(out, 0, sizeof(*out));
	if (!v || !sd_json_variant_is_object(v)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy: expected object");
		return -EINVAL;
	}
	n = sd_json_variant_elements(v);
	if (n == 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy: expected non-empty object");
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i += 2) {
		const char *k = sd_json_variant_string(sd_json_variant_by_index(v, i));
		sd_json_variant *val = sd_json_variant_by_index(v, i + 1);

		if (strcmp(k, "base") == 0) {
			if (!sd_json_variant_is_string(val)) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "policy.base: expected string");
				return -EINVAL;
			}
			const char *s = sd_json_variant_string(val);
			if (!tb21j8_profile_valid(s)) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "unknown profile: %s", s);
				return -EINVAL;
			}
			snprintf(out->base, sizeof(out->base), "%s", s);
			out->has_base = true;
		} else if (strcmp(k, "vstp") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.vstp", &out->vstp, err) < 0)
				return -EINVAL;
			out->has_vstp = true;
		} else if (strcmp(k, "vapm") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.vapm", &out->vapm, err) < 0)
				return -EINVAL;
			out->has_vapm = true;
		} else if (strcmp(k, "vaqm") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.vaqm", &out->vaqm, err) < 0)
				return -EINVAL;
			out->has_vaqm = true;
		} else if (strcmp(k, "viep") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.viep", &out->viep, err) < 0)
				return -EINVAL;
			out->has_viep = true;
		} else if (strcmp(k, "vibs") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.vibs", &out->vibs, err) < 0)
				return -EINVAL;
			out->has_vibs = true;
		} else if (strcmp(k, "gaming") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.gaming", &out->gaming, err) < 0)
				return -EINVAL;
			out->has_gaming = true;
		} else if (strcmp(k, "sube") == 0) {
			if (json_read_u32_range(val, 0, 1, "policy.sube", &out->sube, err) < 0)
				return -EINVAL;
			out->has_sube = true;
		} else if (strcmp(k, "intelligent") == 0) {
			if (json_read_u32_range(val, 0, 2, "policy.intelligent", &out->intelligent, err) < 0)
				return -EINVAL;
			out->has_intelligent = true;
		} else {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "policy: unknown key '%s'", k);
			return -EINVAL;
		}
	}
	return tb21j8_validate_policy_req(out, err);
}

int tb21j8_parse_config_json(const char *json_text, size_t len,
			     struct tb21j8_config *out, struct tb21j8_err *err)
{
	sd_json_variant *root = NULL;
	unsigned line = 0, col = 0;
	bool seen_schema = false, seen_mode = false, seen_targets = false;
	bool seen_curves = false, seen_duration = false;
	size_t n;
	int r;

	memset(out, 0, sizeof(*out));
	if (!json_text) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "missing JSON payload");
		return -EINVAL;
	}
	if (len > TB21J8_MAX_CONFIG_BYTES) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration exceeds %u bytes", TB21J8_MAX_CONFIG_BYTES);
		return -EINVAL;
	}
	if (memchr(json_text, '\0', len) != NULL) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration contains NUL byte");
		return -EINVAL;
	}
	char *copy = strndup(json_text, len);
	if (!copy) {
		tb21j8_err_from_errno(err, ENOMEM, "parse_config_json");
		return -ENOMEM;
	}
	r = sd_json_parse(copy, SD_JSON_PARSE_MUST_BE_OBJECT, &root, &line, &col);
	free(copy);
	if (r < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "invalid JSON at line %u column %u", line, col);
		return -EINVAL;
	}
	r = json_check_no_duplicate_keys(root, 0, err);
	if (r < 0)
		goto out;

	n = sd_json_variant_elements(root);
	for (size_t i = 0; i < n; i += 2) {
		const char *k = sd_json_variant_string(sd_json_variant_by_index(root, i));
		sd_json_variant *val = sd_json_variant_by_index(root, i + 1);

		if (strcmp(k, "schema") == 0) {
			uint32_t schema = 0;
			r = json_read_u32_range(val, 1, 1, "schema", &schema, err);
			if (r < 0)
				goto out;
			seen_schema = true;
		} else if (strcmp(k, "mode") == 0) {
			if (!sd_json_variant_is_string(val)) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "mode: expected string");
				r = -EINVAL;
				goto out;
			}
			const char *m = sd_json_variant_string(val);
			if (strcmp(m, "automatic") == 0) {
				out->mode = TB21J8_MODE_AUTOMATIC;
			} else if (strcmp(m, "manual") == 0) {
				out->mode = TB21J8_MODE_MANUAL;
			} else if (strcmp(m, "curve") == 0) {
				out->mode = TB21J8_MODE_CURVE;
			} else {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "unknown mode: %s", m);
				r = -EINVAL;
				goto out;
			}
			seen_mode = true;
		} else if (strcmp(k, "targets") == 0) {
			if (!sd_json_variant_is_array(val) || sd_json_variant_elements(val) != 2) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "targets: expected [fan1_rpm, fan2_rpm]");
				r = -EINVAL;
				goto out;
			}
			r = json_read_u32_range(sd_json_variant_by_index(val, 0),
						0, TB21J8_FAN_RPM_MAX, "targets[0]",
						&out->targets[0], err);
			if (r < 0)
				goto out;
			r = json_read_u32_range(sd_json_variant_by_index(val, 1),
						0, TB21J8_FAN_RPM_MAX, "targets[1]",
						&out->targets[1], err);
			if (r < 0)
				goto out;
			seen_targets = true;
		} else if (strcmp(k, "duration_seconds") == 0) {
			r = json_read_u32_range(val, TB21J8_DURATION_MIN, TB21J8_DURATION_MAX,
						"duration_seconds", &out->duration_seconds, err);
			if (r < 0)
				goto out;
			out->has_duration = true;
			seen_duration = true;
		} else if (strcmp(k, "curves") == 0) {
			if (!sd_json_variant_is_array(val) || sd_json_variant_elements(val) != 2) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "curves: expected array of 2 curves");
				r = -EINVAL;
				goto out;
			}
			r = json_parse_curve(sd_json_variant_by_index(val, 0), "curves[0]",
					     &out->curves[0], err);
			if (r < 0)
				goto out;
			r = json_parse_curve(sd_json_variant_by_index(val, 1), "curves[1]",
					     &out->curves[1], err);
			if (r < 0)
				goto out;
			seen_curves = true;
		} else if (strcmp(k, "policy") == 0) {
			r = json_parse_policy(val, &out->policy, err);
			if (r < 0)
				goto out;
			out->has_policy = true;
		} else if (strcmp(k, "power") == 0) {
			if (!sd_json_variant_is_object(val) ||
			    sd_json_variant_elements(val) != 2 ||
			    strcmp(sd_json_variant_string(sd_json_variant_by_index(val, 0)), "limits") != 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "power: expected {\"limits\": [cpl1, cpl2]}");
				r = -EINVAL;
				goto out;
			}
			sd_json_variant *lim = sd_json_variant_by_index(val, 1);
			if (!sd_json_variant_is_array(lim) || sd_json_variant_elements(lim) != 2) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "power.limits: expected [cpl1, cpl2]");
				r = -EINVAL;
				goto out;
			}
			r = json_read_u32_range(sd_json_variant_by_index(lim, 0),
						TB21J8_POWER_CPL1_MIN, TB21J8_POWER_CPL1_MAX,
						"power.limits[0]", &out->power_limits[0], err);
			if (r < 0)
				goto out;
			r = json_read_u32_range(sd_json_variant_by_index(lim, 1),
						TB21J8_POWER_CPL2_MIN, TB21J8_POWER_CPL2_MAX,
						"power.limits[1]", &out->power_limits[1], err);
			if (r < 0)
				goto out;
			if (out->power_limits[1] < out->power_limits[0]) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "power.limits: CPL2 must be >= CPL1");
				r = -EINVAL;
				goto out;
			}
			out->has_power = true;
		} else {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "unexpected top-level key '%s'", k);
			r = -EINVAL;
			goto out;
		}
	}

	if (!seen_schema || !seen_mode) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration requires 'schema' and 'mode'");
		r = -EINVAL;
		goto out;
	}
	if (out->mode == TB21J8_MODE_AUTOMATIC) {
		if (seen_targets || seen_curves || seen_duration) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "automatic mode forbids targets, curves, and duration_seconds");
			r = -EINVAL;
			goto out;
		}
	} else if (out->mode == TB21J8_MODE_MANUAL) {
		if (!seen_targets || seen_curves) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "manual mode requires targets and forbids curves");
			r = -EINVAL;
			goto out;
		}
		if (out->has_power) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "power limits cannot be combined with manual fan mode");
			r = -EINVAL;
			goto out;
		}
	} else if (out->mode == TB21J8_MODE_CURVE) {
		if (!seen_curves || seen_targets || seen_duration) {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "curve mode requires curves and forbids targets and duration_seconds");
			r = -EINVAL;
			goto out;
		}
	}

	r = 0;
out:
	sd_json_variant_unref(root);
	return r;
}

static int build_curve_json(const struct tb21j8_curve *c, sd_json_variant **ret)
{
	sd_json_variant *pts[TB21J8_CURVE_MAX_POINTS] = { 0 };
	sd_json_variant *pts_arr = NULL;
	int r = 0;

	for (size_t i = 0; i < c->point_count; i++) {
		r = sd_json_build(&pts[i], SD_JSON_BUILD_ARRAY(
					  SD_JSON_BUILD_INTEGER(c->points[i].temp_mc),
					  SD_JSON_BUILD_UNSIGNED(c->points[i].rpm)));
		if (r < 0)
			goto fail;
	}
	r = sd_json_variant_new_array(&pts_arr, pts, c->point_count);
	if (r < 0)
		goto fail;
	r = sd_json_build(ret, SD_JSON_BUILD_OBJECT(
				  SD_JSON_BUILD_PAIR_UNSIGNED("fall_ms", c->fall_ms),
				  SD_JSON_BUILD_PAIR_UNSIGNED("hysteresis_mc", c->hysteresis_mc),
				  SD_JSON_BUILD_PAIR_VARIANT("points", pts_arr),
				  SD_JSON_BUILD_PAIR_UNSIGNED("rise_ms", c->rise_ms),
				  SD_JSON_BUILD_PAIR_UNSIGNED("source", c->source)));
fail:
	sd_json_variant_unref(pts_arr);
	for (size_t i = 0; i < c->point_count; i++)
		sd_json_variant_unref(pts[i]);
	return r;
}

int tb21j8_format_config_json(const struct tb21j8_config *cfg, char **out_json,
			      struct tb21j8_err *err)
{
	sd_json_variant *obj = NULL;
	sd_json_variant *c0 = NULL, *c1 = NULL, *carr = NULL;
	sd_json_variant *pol = NULL, *pwr = NULL, *tarr = NULL;
	const char *mode_s = cfg->mode == TB21J8_MODE_AUTOMATIC ? "automatic" :
			     cfg->mode == TB21J8_MODE_MANUAL ? "manual" : "curve";
	int r;

	r = sd_json_build(&obj, SD_JSON_BUILD_OBJECT(
				  SD_JSON_BUILD_PAIR_STRING("mode", mode_s),
				  SD_JSON_BUILD_PAIR_UNSIGNED("schema", 1)));
	if (r < 0)
		goto fail;

	if (cfg->mode == TB21J8_MODE_MANUAL) {
		r = sd_json_build(&tarr, SD_JSON_BUILD_ARRAY(
					  SD_JSON_BUILD_UNSIGNED(cfg->targets[0]),
					  SD_JSON_BUILD_UNSIGNED(cfg->targets[1])));
		if (r < 0)
			goto fail;
		r = sd_json_variant_set_field(&obj, "targets", tarr);
		if (r < 0)
			goto fail;
		if (cfg->has_duration) {
			r = sd_json_variant_set_field_unsigned(&obj, "duration_seconds",
							       cfg->duration_seconds);
			if (r < 0)
				goto fail;
		}
	} else if (cfg->mode == TB21J8_MODE_CURVE) {
		r = build_curve_json(&cfg->curves[0], &c0);
		if (r < 0)
			goto fail;
		r = build_curve_json(&cfg->curves[1], &c1);
		if (r < 0)
			goto fail;
		sd_json_variant *pair[2] = { c0, c1 };
		r = sd_json_variant_new_array(&carr, pair, 2);
		if (r < 0)
			goto fail;
		r = sd_json_variant_set_field(&obj, "curves", carr);
		if (r < 0)
			goto fail;
	}

	if (cfg->has_policy) {
		const struct tb21j8_policy_req *p = &cfg->policy;
		r = sd_json_variant_new_object(&pol, NULL, 0);
		if (r < 0)
			goto fail;
		if (p->has_base && (r = sd_json_variant_set_field_string(&pol, "base", p->base)) < 0)
			goto fail;
		if (p->has_gaming && (r = sd_json_variant_set_field_unsigned(&pol, "gaming", p->gaming)) < 0)
			goto fail;
		if (p->has_intelligent && (r = sd_json_variant_set_field_unsigned(&pol, "intelligent", p->intelligent)) < 0)
			goto fail;
		if (p->has_sube && (r = sd_json_variant_set_field_unsigned(&pol, "sube", p->sube)) < 0)
			goto fail;
		if (p->has_vapm && (r = sd_json_variant_set_field_unsigned(&pol, "vapm", p->vapm)) < 0)
			goto fail;
		if (p->has_vaqm && (r = sd_json_variant_set_field_unsigned(&pol, "vaqm", p->vaqm)) < 0)
			goto fail;
		if (p->has_vibs && (r = sd_json_variant_set_field_unsigned(&pol, "vibs", p->vibs)) < 0)
			goto fail;
		if (p->has_viep && (r = sd_json_variant_set_field_unsigned(&pol, "viep", p->viep)) < 0)
			goto fail;
		if (p->has_vstp && (r = sd_json_variant_set_field_unsigned(&pol, "vstp", p->vstp)) < 0)
			goto fail;
		r = sd_json_variant_set_field(&obj, "policy", pol);
		if (r < 0)
			goto fail;
	}

	if (cfg->has_power) {
		r = sd_json_build(&pwr, SD_JSON_BUILD_OBJECT(
					  SD_JSON_BUILD_PAIR_ARRAY(
						  "limits",
						  SD_JSON_BUILD_UNSIGNED(cfg->power_limits[0]),
						  SD_JSON_BUILD_UNSIGNED(cfg->power_limits[1]))));
		if (r < 0)
			goto fail;
		r = sd_json_variant_set_field(&obj, "power", pwr);
		if (r < 0)
			goto fail;
	}

	r = sd_json_variant_format(obj, SD_JSON_FORMAT_PRETTY | SD_JSON_FORMAT_NEWLINE, out_json);
	if (r < 0)
		tb21j8_err_from_errno(err, -r, "format JSON");
	else
		r = 0;

fail:
	sd_json_variant_unref(obj);
	sd_json_variant_unref(c0);
	sd_json_variant_unref(c1);
	sd_json_variant_unref(carr);
	sd_json_variant_unref(pol);
	sd_json_variant_unref(pwr);
	sd_json_variant_unref(tarr);
	if (r < 0 && err && !err->dbus_name)
		tb21j8_err_from_errno(err, -r, "format JSON");
	return r;
}

/* ---------- Trusted config file load / atomic save / clear ---------- */

static int verify_trusted_ancestors(const char *path, bool require_root, struct tb21j8_err *err)
{
	char buf[PATH_MAX];
	size_t len = strlen(path);

	if (len == 0 || path[0] != '/' || len >= sizeof(buf)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration path must be an absolute path");
		return -EINVAL;
	}
	memcpy(buf, path, len + 1);
	for (char *p = buf + 1; ; p++) {
		if (*p == '/' || *p == '\0') {
			char saved = *p;
			struct stat st;

			if (saved == '\0')
				break;
			*p = '\0';
			if (lstat(buf, &st) < 0) {
				tb21j8_err_from_errno(err, errno, buf);
				return -errno;
			}
			if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
				tb21j8_err_set(err, TB21J8_ERR_FAILED,
					       "configuration directory component is a symlink or non-directory: %s",
					       buf);
				return -EPERM;
			}
			if (require_root && (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
				tb21j8_err_set(err, TB21J8_ERR_FAILED,
					       "configuration directory is not root-owned/protected: %s",
					       buf);
				return -EPERM;
			}
			*p = saved;
		}
	}
	return 0;
}

int tb21j8_config_load_trusted(const char *path, bool require_root,
			       struct tb21j8_config *out, struct tb21j8_err *err)
{
	int fd = -1;
	struct stat st;
	char *buf = NULL;
	ssize_t nread;
	size_t total = 0;
	int r;

	if (require_root) {
		r = verify_trusted_ancestors(path, true, err);
		if (r < 0)
			return r;
	}
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		int e = errno;
		if (e == ELOOP)
			tb21j8_err_set(err, TB21J8_ERR_FAILED,
				       "configuration file must not be a symlink");
		else
			tb21j8_err_from_errno(err, e, path);
		return -e;
	}
	if (fstat(fd, &st) < 0) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, path);
		goto out;
	}
	if (!S_ISREG(st.st_mode)) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED,
			       "configuration path is not a regular file");
		r = -EINVAL;
		goto out;
	}
	if (require_root && st.st_uid != 0) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED,
			       "configuration file must be owned by root");
		r = -EPERM;
		goto out;
	}
	if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED,
			       "configuration file must not be group/world writable");
		r = -EPERM;
		goto out;
	}
	if (st.st_size > (off_t)TB21J8_MAX_CONFIG_BYTES) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration exceeds %u bytes", TB21J8_MAX_CONFIG_BYTES);
		r = -EFBIG;
		goto out;
	}
	buf = malloc(TB21J8_MAX_CONFIG_BYTES + 2);
	if (!buf) {
		r = -ENOMEM;
		tb21j8_err_from_errno(err, ENOMEM, path);
		goto out;
	}
	while (total <= TB21J8_MAX_CONFIG_BYTES) {
		nread = read(fd, buf + total, (TB21J8_MAX_CONFIG_BYTES + 1) - total);
		if (nread < 0) {
			if (errno == EINTR)
				continue;
			r = -errno;
			tb21j8_err_from_errno(err, -r, path);
			goto out;
		}
		if (nread == 0)
			break;
		total += (size_t)nread;
	}
	if (total > TB21J8_MAX_CONFIG_BYTES) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration exceeds %u bytes", TB21J8_MAX_CONFIG_BYTES);
		r = -EFBIG;
		goto out;
	}
	buf[total] = '\0';
	r = tb21j8_parse_config_json(buf, total, out, err);

out:
	free(buf);
	if (fd >= 0)
		close(fd);
	return r;
}

static int split_parent_base(const char *path, char *dir_out, size_t dir_size,
			     char *base_out, size_t base_size)
{
	const char *slash = strrchr(path, '/');

	if (!slash || slash[1] == '\0')
		return -EINVAL;
	size_t dlen = (slash == path) ? 1 : (size_t)(slash - path);
	size_t blen = strlen(slash + 1);
	if (dlen >= dir_size || blen >= base_size)
		return -ENAMETOOLONG;
	memcpy(dir_out, path, dlen);
	dir_out[dlen] = '\0';
	memcpy(base_out, slash + 1, blen + 1);
	return 0;
}

int tb21j8_config_save_atomic(const char *path, const struct tb21j8_config *cfg,
			      struct tb21j8_err *err)
{
	char dir_path[PATH_MAX], base_name[NAME_MAX + 1], tmp_name[NAME_MAX + 1];
	char *formatted = NULL;
	int dirfd = -1, fd = -1;
	struct stat st;
	int r;

	if (split_parent_base(path, dir_path, sizeof(dir_path), base_name, sizeof(base_name)) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "invalid configuration path");
		return -EINVAL;
	}
	if (mkdir(dir_path, 0750) < 0 && errno != EEXIST) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, dir_path);
		return r;
	}
	if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration path must not be a symlink");
		return -ELOOP;
	}
	r = tb21j8_format_config_json(cfg, &formatted, err);
	if (r < 0)
		return r;

	dirfd = open(dir_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dirfd < 0) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, dir_path);
		goto out;
	}

	snprintf(tmp_name, sizeof(tmp_name), ".%s.tmp.%ld.%llu",
		 base_name, (long)getpid(), (unsigned long long)time(NULL));
	fd = openat(dirfd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, tmp_name);
		goto out;
	}
	size_t len = strlen(formatted);
	size_t written = 0;
	while (written < len) {
		ssize_t w = write(fd, formatted + written, len - written);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			r = -errno;
			tb21j8_err_from_errno(err, -r, path);
			goto unlink_tmp;
		}
		written += (size_t)w;
	}
	if (fsync(fd) < 0) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, path);
		goto unlink_tmp;
	}
	if (close(fd) < 0) {
		fd = -1;
		r = -errno;
		tb21j8_err_from_errno(err, -r, path);
		goto unlink_tmp;
	}
	fd = -1;
	if (renameat(dirfd, tmp_name, dirfd, base_name) < 0) {
		r = -errno;
		tb21j8_err_from_errno(err, -r, path);
		goto unlink_tmp;
	}
	(void)fsync(dirfd);
	r = 0;
	goto out;

unlink_tmp:
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
	(void)unlinkat(dirfd, tmp_name, 0);
out:
	if (dirfd >= 0)
		close(dirfd);
	free(formatted);
	return r;
}

int tb21j8_config_clear(const char *path, struct tb21j8_err *err)
{
	struct stat st;

	if (lstat(path, &st) < 0) {
		if (errno == ENOENT)
			return 0;
		tb21j8_err_from_errno(err, errno, path);
		return -errno;
	}
	if (S_ISLNK(st.st_mode)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration path must not be a symlink");
		return -ELOOP;
	}
	if (!S_ISREG(st.st_mode)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "configuration path is not a regular file");
		return -EINVAL;
	}
	if (unlink(path) < 0 && errno != ENOENT) {
		tb21j8_err_from_errno(err, errno, path);
		return -errno;
	}
	return 0;
}

/* ---------- Cooperative machine lock ---------- */

int tb21j8_lock_acquire(const struct tb21j8_options *opts, int *out_fd,
			struct tb21j8_err *err)
{
	const char *path = (opts && opts->lock_path) ? opts->lock_path : TB21J8_DEFAULT_LOCK_PATH;
	struct stat st;
	int fd;

	fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		tb21j8_err_from_errno(err, errno, "machine lock");
		return -errno;
	}
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		tb21j8_err_from_errno(err, e, "machine lock");
		return -e;
	}
	if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0600) {
		close(fd);
		tb21j8_err_set(err, TB21J8_ERR_FAILED,
			       "machine lock must be an owner-only regular 0600 file");
		return -EPERM;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
		int e = errno;
		close(fd);
		if (e == EWOULDBLOCK || e == EAGAIN)
			tb21j8_err_set(err, TB21J8_ERR_BUSY,
				       "another controller operation holds the machine lock");
		else
			tb21j8_err_from_errno(err, e, "machine lock");
		return -e;
	}
	*out_fd = fd;
	return 0;
}

void tb21j8_lock_release(int fd)
{
	if (fd >= 0)
		close(fd);
}

/* ---------- Authenticated retained-dirfd sysfs transport ---------- */

static int read_small_attr_fd(int dirfd, dev_t expected_dev, const char *attr,
			      char *buf, size_t buf_size)
{
	int fd;
	struct stat st;
	ssize_t n;

	if (!attr || !*attr || strchr(attr, '/') != NULL ||
	    strcmp(attr, ".") == 0 || strcmp(attr, "..") == 0)
		return -EINVAL;
	fd = openat(dirfd, attr, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (!S_ISREG(st.st_mode) || st.st_dev != expected_dev) {
		close(fd);
		return -EPERM;
	}
	n = read(fd, buf, buf_size - 1);
	if (n < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	close(fd);
	buf[n] = '\0';
	return (int)n;
}

int tb21j8_sysfs_read(const struct tb21j8_sysfs *sysfs, const char *attr,
		      char *buf, size_t buf_size)
{
	if (!sysfs || sysfs->dirfd < 0 || !buf || buf_size < 2)
		return -EINVAL;
	return read_small_attr_fd(sysfs->dirfd, sysfs->st_dev, attr, buf, buf_size);
}

int tb21j8_sysfs_write(const struct tb21j8_sysfs *sysfs, const char *attr,
		       const char *value, size_t len)
{
	int fd;
	struct stat st;
	ssize_t n;

	if (!sysfs || sysfs->dirfd < 0 || !attr || !*attr || strchr(attr, '/') != NULL ||
	    strcmp(attr, ".") == 0 || strcmp(attr, "..") == 0 || !value)
		return -EINVAL;
	fd = openat(sysfs->dirfd, attr, O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (!S_ISREG(st.st_mode) || st.st_dev != sysfs->st_dev) {
		close(fd);
		return -EPERM;
	}
	n = write(fd, value, len);
	if (n < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (close(fd) < 0)
		return -errno;
	if ((size_t)n != len)
		return -EIO;
	return 0;
}

static int open_verified_hwmon_dir(const char *candidate_path, bool allow_fake,
				   struct tb21j8_sysfs *out)
{
	char resolved[PATH_MAX];
	int fd;
	struct stat st;
	char name_buf[64];

	if (!realpath(candidate_path, resolved))
		return -errno;
	if (!allow_fake && strncmp(resolved, "/sys/devices/", 13) != 0)
		return -EPERM;

	fd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (!allow_fake) {
		struct statfs sfs;
		if (fstatfs(fd, &sfs) < 0 || (unsigned long)sfs.f_type != SYSFS_MAGIC ||
		    st.st_uid != 0) {
			close(fd);
			return -EPERM;
		}
	}
	if (read_small_attr_fd(fd, st.st_dev, "name", name_buf, sizeof(name_buf)) < 0) {
		close(fd);
		return -ENOENT;
	}
	trim_trailing_ws(name_buf);
	if (strcmp(name_buf, "thinkbook_21j8") != 0) {
		close(fd);
		return -ENOENT;
	}
	out->dirfd = fd;
	out->st_dev = st.st_dev;
	return 0;
}

static int probe_unique_once(const struct tb21j8_options *opts,
			     struct tb21j8_sysfs *out, bool *is_duplicate,
			     struct tb21j8_err *err)
{
	const char *root = (opts && opts->hwmon_root) ? opts->hwmon_root : TB21J8_DEFAULT_HWMON_ROOT;
	DIR *dir;
	struct dirent *ent;
	struct tb21j8_sysfs found = { .dirfd = -1, .st_dev = 0 };
	int matches = 0;

	*is_duplicate = false;
	dir = opendir(root);
	if (!dir) {
		tb21j8_err_set(err, TB21J8_ERR_UNAVAILABLE,
			       "unable to open hwmon root %s: %s", root, strerror(errno));
		return -ENOENT;
	}
	while ((ent = readdir(dir)) != NULL) {
		char candidate[PATH_MAX];
		struct tb21j8_sysfs cand = { .dirfd = -1, .st_dev = 0 };

		if (strncmp(ent->d_name, "hwmon", 5) != 0)
			continue;
		if (snprintf(candidate, sizeof(candidate), "%s/%s", root, ent->d_name) >= (int)sizeof(candidate))
			continue;
		if (open_verified_hwmon_dir(candidate, opts && opts->allow_fake_sysfs, &cand) == 0) {
			matches++;
			if (matches == 1) {
				found = cand;
			} else {
				close(cand.dirfd);
				if (found.dirfd >= 0) {
					close(found.dirfd);
					found.dirfd = -1;
				}
				closedir(dir);
				*is_duplicate = true;
				tb21j8_err_set(err, TB21J8_ERR_UNAVAILABLE,
					       "multiple thinkbook_21j8 hwmon controllers found");
				return -EEXIST;
			}
		}
	}
	closedir(dir);
	if (matches == 0) {
		tb21j8_err_set(err, TB21J8_ERR_UNAVAILABLE,
			       "no thinkbook_21j8 hwmon controller found under %s", root);
		return -ENODEV;
	}
	*out = found;
	return 0;
}

static bool sysfs_is_ready(const struct tb21j8_sysfs *sysfs, int *last_err)
{
	char buf[64];
	int r;

	r = tb21j8_sysfs_read(sysfs, "fan_control_enabled", buf, sizeof(buf));
	if (r < 0) {
		*last_err = -r;
		return false;
	}
	r = tb21j8_sysfs_read(sysfs, "temp1_input", buf, sizeof(buf));
	if (r < 0 && r != -ENODATA) {
		*last_err = -r;
		return false;
	}
	*last_err = 0;
	return true;
}

static double monotonic_seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int tb21j8_sysfs_open_unique(const struct tb21j8_options *opts, double wait_seconds,
			     struct tb21j8_sysfs *out, struct tb21j8_err *err)
{
	double deadline;

	out->dirfd = -1;
	if (wait_seconds < 0.0 || wait_seconds > TB21J8_WAIT_SECONDS_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "wait_seconds must be within 0..%.0f", TB21J8_WAIT_SECONDS_MAX);
		return -EINVAL;
	}
	deadline = monotonic_seconds() + wait_seconds;

	for (;;) {
		bool duplicate = false;
		int r = probe_unique_once(opts, out, &duplicate, err);

		if (duplicate)
			return -EEXIST;
		if (r == 0) {
			if (wait_seconds == 0.0)
				return 0;
			int ready_err = 0;
			if (sysfs_is_ready(out, &ready_err))
				return 0;
			tb21j8_sysfs_close(out);
			if (ready_err != EBUSY && ready_err != EAGAIN) {
				tb21j8_err_from_errno(err, ready_err, "controller readiness");
				return -ready_err;
			}
			tb21j8_err_from_errno(err, ready_err, "controller busy during readiness wait");
		}
		if (monotonic_seconds() >= deadline)
			return r < 0 ? r : -EBUSY;
		struct timespec req = { .tv_sec = 0, .tv_nsec = 100000000L };
		nanosleep(&req, NULL);
	}
}

void tb21j8_sysfs_close(struct tb21j8_sysfs *sysfs)
{
	if (sysfs && sysfs->dirfd >= 0) {
		close(sysfs->dirfd);
		sysfs->dirfd = -1;
	}
}

/* ---------- Internal sysfs helpers ---------- */

static int read_attr_str(const struct tb21j8_sysfs *sysfs, const char *attr,
			 char *buf, size_t buf_size, struct tb21j8_err *err)
{
	int r = tb21j8_sysfs_read(sysfs, attr, buf, buf_size);

	if (r < 0) {
		tb21j8_err_from_errno(err, -r, attr);
		return r;
	}
	trim_trailing_ws(buf);
	return 0;
}

static int read_attr_u32(const struct tb21j8_sysfs *sysfs, const char *attr,
			 uint32_t *out, struct tb21j8_err *err)
{
	char buf[64];
	uint64_t val = 0;
	int r = read_attr_str(sysfs, attr, buf, sizeof(buf), err);

	if (r < 0)
		return r;
	if (parse_u64_strict(buf, &val) < 0 || val > UINT32_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED, "%s: unexpected integer '%s'", attr, buf);
		return -EINVAL;
	}
	*out = (uint32_t)val;
	return 0;
}

static int read_attr_u64(const struct tb21j8_sysfs *sysfs, const char *attr,
			 uint64_t *out, struct tb21j8_err *err)
{
	char buf[64];
	int r = read_attr_str(sysfs, attr, buf, sizeof(buf), err);

	if (r < 0)
		return r;
	if (parse_u64_strict(buf, out) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED, "%s: unexpected integer '%s'", attr, buf);
		return -EINVAL;
	}
	return 0;
}

static int read_attr_i32(const struct tb21j8_sysfs *sysfs, const char *attr,
			 int32_t *out, struct tb21j8_err *err)
{
	char buf[64];
	int64_t val = 0;
	int r = read_attr_str(sysfs, attr, buf, sizeof(buf), err);

	if (r < 0)
		return r;
	if (parse_i64_strict(buf, &val) < 0 || val < INT32_MIN || val > INT32_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED, "%s: unexpected integer '%s'", attr, buf);
		return -EINVAL;
	}
	*out = (int32_t)val;
	return 0;
}

static int read_attr_bool(const struct tb21j8_sysfs *sysfs, const char *attr,
			  bool *out, struct tb21j8_err *err)
{
	char buf[32];
	int r = read_attr_str(sysfs, attr, buf, sizeof(buf), err);

	if (r < 0)
		return r;
	*out = (strcmp(buf, "1") == 0);
	return 0;
}

static int write_attr_str(const struct tb21j8_sysfs *sysfs, const char *attr,
			  const char *value, struct tb21j8_err *err)
{
	int r = tb21j8_sysfs_write(sysfs, attr, value, strlen(value));

	if (r < 0) {
		tb21j8_err_from_errno(err, -r, attr);
		return r;
	}
	return 0;
}

static void read_platform_profile_files(const struct tb21j8_options *opts,
					struct tb21j8_properties *out)
{
	const char *acpi = (opts && opts->acpi_root) ? opts->acpi_root : TB21J8_DEFAULT_ACPI_ROOT;
	char path[PATH_MAX], buf[256];
	FILE *f;

	out->platform_profile[0] = '\0';
	out->choice_count = 0;

	if (snprintf(path, sizeof(path), "%s/platform_profile", acpi) < (int)sizeof(path)) {
		f = fopen(path, "re");
		if (f) {
			if (fgets(buf, sizeof(buf), f)) {
				trim_trailing_ws(buf);
				snprintf(out->platform_profile, sizeof(out->platform_profile),
					 "%.31s", buf);
			}
			fclose(f);
		}
	}
	if (snprintf(path, sizeof(path), "%s/platform_profile_choices", acpi) < (int)sizeof(path)) {
		f = fopen(path, "re");
		if (f) {
			if (fgets(buf, sizeof(buf), f)) {
				char *saveptr = NULL;
				for (char *tok = strtok_r(buf, " \t\r\n", &saveptr);
				     tok && out->choice_count < 8;
				     tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
					snprintf(out->platform_profile_choices[out->choice_count],
						 sizeof(out->platform_profile_choices[0]),
						 "%s", tok);
					out->choice_count++;
				}
			}
			fclose(f);
		}
	}
}

static void parse_curve_sysfs(const char *line, struct tb21j8_curve *out)
{
	char copy[512];
	char *saveptr = NULL;
	char *tok;
	uint64_t hdr[4] = { 1, 0, 0, 0 };
	size_t idx = 0;

	memset(out, 0, sizeof(*out));
	out->source = 1;
	snprintf(copy, sizeof(copy), "%s", line);

	for (tok = strtok_r(copy, " \t\r\n", &saveptr); tok; tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
		if (idx < 4) {
			if (parse_u64_strict(tok, &hdr[idx]) < 0)
				return;
			idx++;
		} else if (out->point_count < TB21J8_CURVE_MAX_POINTS) {
			char *colon = strchr(tok, ':');
			int64_t t = 0;
			uint64_t r = 0;
			if (!colon)
				continue;
			*colon = '\0';
			if (parse_i64_strict(tok, &t) == 0 && parse_u64_strict(colon + 1, &r) == 0) {
				out->points[out->point_count].temp_mc = (int32_t)t;
				out->points[out->point_count].rpm = (uint32_t)r;
				out->point_count++;
			}
		}
	}
	if (idx == 4) {
		out->source = (uint32_t)hdr[0];
		out->hysteresis_mc = (uint32_t)hdr[1];
		out->rise_ms = (uint32_t)hdr[2];
		out->fall_ms = (uint32_t)hdr[3];
		out->configured = (out->point_count > 0);
	}
}

static int read_temperatures_sysfs(const struct tb21j8_sysfs *sysfs,
				   struct tb21j8_temp_reading temps[TB21J8_TEMP_COUNT],
				   struct tb21j8_err *err)
{
	for (size_t i = 0; i < TB21J8_TEMP_COUNT; i++) {
		char attr[32], buf[64];
		int r;

		temps[i].channel = (uint32_t)(i + 1);
		temps[i].label = TB21J8_TEMP_LABELS[i];
		temps[i].temp_mc = 0;
		temps[i].valid = false;
		snprintf(attr, sizeof(attr), "temp%zu_input", i + 1);
		r = tb21j8_sysfs_read(sysfs, attr, buf, sizeof(buf));
		if (r == -ENODATA)
			continue;
		if (r < 0) {
			tb21j8_err_from_errno(err, -r, attr);
			return r;
		}
		trim_trailing_ws(buf);
		int64_t v = 0;
		if (parse_i64_strict(buf, &v) < 0) {
			tb21j8_err_set(err, TB21J8_ERR_FAILED, "%s: invalid integer '%s'", attr, buf);
			return -EINVAL;
		}
		temps[i].temp_mc = (int32_t)v;
		temps[i].valid = true;
	}
	return 0;
}

static int require_control_enabled(const struct tb21j8_sysfs *sysfs, struct tb21j8_err *err)
{
	bool enabled = false;
	int r = read_attr_bool(sysfs, "fan_control_enabled", &enabled, err);

	if (r < 0)
		return r;
	if (!enabled) {
		tb21j8_err_set(err, TB21J8_ERR_CONTROL_DISABLED,
			       "kernel module loaded with enable_control=0");
		return -EPERM;
	}
	return 0;
}

static void attempt_fan_reset_msg(const struct tb21j8_sysfs *sysfs,
				  char *out, size_t out_size)
{
	int r = tb21j8_sysfs_write(sysfs, "fan_control", "automatic\n", 10);

	if (r == 0)
		snprintf(out, out_size, "acknowledged automatic");
	else
		snprintf(out, out_size, "failed: %s", strerror(-r));
}

/* ---------- High-level read APIs ---------- */

void tb21j8_read_properties(const struct tb21j8_options *opts,
			    struct tb21j8_properties *out)
{
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	struct tb21j8_err ignored = { 0 };

	memset(out, 0, sizeof(*out));
	read_platform_profile_files(opts, out);
	if (tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, &ignored) < 0)
		return;

	if (read_attr_bool(&sysfs, "fan_control_enabled", &out->control_enabled, &ignored) == 0 &&
	    read_attr_bool(&sysfs, "power_control_qualified", &out->power_control_qualified, &ignored) == 0 &&
	    read_attr_str(&sysfs, "fan_control", out->fan_control_mode,
			  sizeof(out->fan_control_mode), &ignored) == 0 &&
	    read_attr_bool(&sysfs, "policy_dirty", &out->policy_dirty, &ignored) == 0 &&
	    read_attr_bool(&sysfs, "power_owned", &out->power_owned, &ignored) == 0 &&
	    read_attr_bool(&sysfs, "power_dirty", &out->power_dirty, &ignored) == 0) {
		if (out->power_owned) {
			uint32_t unused = 0;
			if (read_attr_u32(&sysfs, "power1_transport", &unused, &ignored) == -EUCLEAN) {
				(void)read_attr_bool(&sysfs, "power_owned", &out->power_owned, &ignored);
				(void)read_attr_bool(&sysfs, "power_dirty", &out->power_dirty, &ignored);
			}
		}
		out->available = true;
	}
	tb21j8_sysfs_close(&sysfs);
}

bool tb21j8_properties_equal(const struct tb21j8_properties *a,
			     const struct tb21j8_properties *b)
{
	if (a->available != b->available ||
	    a->control_enabled != b->control_enabled ||
	    a->power_control_qualified != b->power_control_qualified ||
	    a->policy_dirty != b->policy_dirty ||
	    a->power_owned != b->power_owned ||
	    a->power_dirty != b->power_dirty ||
	    a->choice_count != b->choice_count ||
	    strcmp(a->fan_control_mode, b->fan_control_mode) != 0 ||
	    strcmp(a->platform_profile, b->platform_profile) != 0)
		return false;
	for (size_t i = 0; i < a->choice_count; i++) {
		if (strcmp(a->platform_profile_choices[i], b->platform_profile_choices[i]) != 0)
			return false;
	}
	return true;
}

int tb21j8_get_telemetry(const struct tb21j8_options *opts,
			 struct tb21j8_telemetry *out, struct tb21j8_err *err)
{
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	int r;

	memset(out, 0, sizeof(*out));
	r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err);
	if (r < 0)
		return r;
	r = read_attr_u32(&sysfs, "fan1_input", &out->fan_rpm[0], err);
	if (r < 0)
		goto out;
	r = read_attr_u32(&sysfs, "fan2_input", &out->fan_rpm[1], err);
	if (r < 0)
		goto out;
	r = read_temperatures_sysfs(&sysfs, out->temps, err);
out:
	tb21j8_sysfs_close(&sysfs);
	return r;
}

int tb21j8_get_status(const struct tb21j8_options *opts,
		      struct tb21j8_status *out, struct tb21j8_err *err)
{
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	char curve_buf[512];
	int r;

	memset(out, 0, sizeof(*out));
	read_platform_profile_files(opts, &out->props);
	r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err);
	if (r < 0)
		return r;

	if ((r = read_attr_bool(&sysfs, "fan_control_enabled", &out->props.control_enabled, err)) < 0 ||
	    (r = read_attr_str(&sysfs, "fan_control", out->props.fan_control_mode,
			       sizeof(out->props.fan_control_mode), err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "fan1_input", &out->fan_rpm[0], err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "fan2_input", &out->fan_rpm[1], err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "fan1_target", &out->fan_targets[0], err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "fan2_target", &out->fan_targets[1], err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "fan1_applied", &out->fan_applied[0], err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "fan2_applied", &out->fan_applied[1], err)) < 0 ||
	    (r = read_attr_u64(&sysfs, "fan_session_remaining_ms", &out->session_remaining_ms, err)) < 0 ||
	    (r = read_attr_bool(&sysfs, "fan_safety_override", &out->safety_override, err)) < 0 ||
	    (r = read_attr_bool(&sysfs, "fan_possibly_manual", &out->possibly_manual, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "fan_curve_generation", &out->curve_generation, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "fan_last_error", &out->fan_last_error, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "fan_recovery_error", &out->fan_recovery_error, err)) < 0)
		goto out;

	if ((r = read_attr_str(&sysfs, "fan1_curve", curve_buf, sizeof(curve_buf), err)) < 0)
		goto out;
	parse_curve_sysfs(curve_buf, &out->curves[0]);
	if ((r = read_attr_str(&sysfs, "fan2_curve", curve_buf, sizeof(curve_buf), err)) < 0)
		goto out;
	parse_curve_sysfs(curve_buf, &out->curves[1]);

	if ((r = read_temperatures_sysfs(&sysfs, out->temps, err)) < 0)
		goto out;

	if ((r = read_attr_u32(&sysfs, "policy_fcmo", &out->policy_fcmo, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_sube", &out->policy_sube, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_function", &out->policy_function, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_mode", &out->policy_mode, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_flags", &out->policy_flags, err)) < 0 ||
	    (r = read_attr_bool(&sysfs, "policy_gaming", &out->policy_gaming, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_smyh", &out->policy_smyh, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_smmc", &out->policy_smmc, err)) < 0 ||
	    (r = read_attr_u32(&sysfs, "policy_saim", &out->policy_saim, err)) < 0 ||
	    (r = read_attr_bool(&sysfs, "policy_dirty", &out->policy_dirty, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "policy_operation_error", &out->policy_operation_error, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "policy_recovery_error", &out->policy_recovery_error, err)) < 0)
		goto out;

	if ((r = read_attr_bool(&sysfs, "power_control_qualified", &out->power_qualified, err)) < 0)
		goto out;
	r = read_attr_u32(&sysfs, "power1_transport", &out->power_limits[0], err);
	if (r == -EUCLEAN)
		r = read_attr_u32(&sysfs, "power1_transport", &out->power_limits[0], err);
	if (r < 0)
		goto out;
	r = read_attr_u32(&sysfs, "power2_transport", &out->power_limits[1], err);
	if (r == -EUCLEAN)
		r = read_attr_u32(&sysfs, "power2_transport", &out->power_limits[1], err);
	if (r < 0)
		goto out;
	if ((r = read_attr_bool(&sysfs, "power_owned", &out->power_owned, err)) < 0 ||
	    (r = read_attr_bool(&sysfs, "power_dirty", &out->power_dirty, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "power_operation_error", &out->power_operation_error, err)) < 0 ||
	    (r = read_attr_i32(&sysfs, "power_observation_error", &out->power_observation_error, err)) < 0)
		goto out;

	out->props.available = true;
	out->props.power_control_qualified = out->power_qualified;
	out->props.policy_dirty = out->policy_dirty;
	out->props.power_owned = out->power_owned;
	out->props.power_dirty = out->power_dirty;
	r = 0;

out:
	tb21j8_sysfs_close(&sysfs);
	return r;
}

int tb21j8_get_saved_config_json(const struct tb21j8_options *opts, char **out_json,
				 struct tb21j8_err *err)
{
	const char *path = (opts && opts->config_path) ? opts->config_path : TB21J8_DEFAULT_CONFIG_PATH;
	struct stat st;
	struct tb21j8_config cfg;
	int r;

	*out_json = NULL;
	if (lstat(path, &st) < 0 && errno == ENOENT) {
		*out_json = strdup("");
		return *out_json ? 0 : -ENOMEM;
	}
	r = tb21j8_config_load_trusted(path, opts ? opts->require_root_config : true, &cfg, err);
	if (r == -ENOENT) {
		*out_json = strdup("");
		return *out_json ? 0 : -ENOMEM;
	}
	if (r < 0)
		return r;
	return tb21j8_format_config_json(&cfg, out_json, err);
}

/* ---------- High-level write APIs ---------- */

int tb21j8_set_control_enabled(const struct tb21j8_options *opts, bool enabled,
			       struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	const char *val = enabled ? "1\n" : "0\n";

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	r = tb21j8_sysfs_write(&sysfs, "fan_control_enabled", val, strlen(val));
	if (r == -EACCES || r == -EROFS) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED,
			       "fan_control_enabled is read-only in the loaded kernel module; update and reload thinkbook_21j8");
	} else if (r < 0) {
		tb21j8_err_from_errno(err, -r, "fan_control_enabled");
	}
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_fan_automatic(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	r = write_attr_str(&sysfs, "fan_control", "automatic\n", err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_fan_targets(const struct tb21j8_options *opts,
			   uint32_t fan1_rpm, uint32_t fan2_rpm,
			   struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	char payload[64];

	if (fan1_rpm > TB21J8_FAN_RPM_MAX || fan2_rpm > TB21J8_FAN_RPM_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "fan target RPM must be within 0..%u", TB21J8_FAN_RPM_MAX);
		return -EINVAL;
	}
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;
	snprintf(payload, sizeof(payload), "%u %u\n", fan1_rpm, fan2_rpm);
	r = tb21j8_sysfs_write(&sysfs, "fan_targets", payload, strlen(payload));
	if (r < 0) {
		char rec[128];
		attempt_fan_reset_msg(&sysfs, rec, sizeof(rec));
		tb21j8_err_set(err, classify_errno(-r),
			       "fan_targets: %s; fan recovery: %s", strerror(-r), rec);
	}
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_fan_timed(const struct tb21j8_options *opts,
			 uint32_t fan1_rpm, uint32_t fan2_rpm,
			 uint32_t duration_seconds, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	char payload[64];

	if (fan1_rpm > TB21J8_FAN_RPM_MAX || fan2_rpm > TB21J8_FAN_RPM_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "fan target RPM must be within 0..%u", TB21J8_FAN_RPM_MAX);
		return -EINVAL;
	}
	if (duration_seconds < TB21J8_DURATION_MIN || duration_seconds > TB21J8_DURATION_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "duration_seconds must be within %u..%u",
			       TB21J8_DURATION_MIN, TB21J8_DURATION_MAX);
		return -EINVAL;
	}
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;

	snprintf(payload, sizeof(payload), "%u %u\n", fan1_rpm, fan2_rpm);
	r = tb21j8_sysfs_write(&sysfs, "fan_targets", payload, strlen(payload));
	if (r < 0) {
		char rec[128];
		attempt_fan_reset_msg(&sysfs, rec, sizeof(rec));
		tb21j8_err_set(err, classify_errno(-r),
			       "fan_targets: %s; fan recovery: %s", strerror(-r), rec);
		goto out;
	}
	snprintf(payload, sizeof(payload), "timed %u\n", duration_seconds);
	r = tb21j8_sysfs_write(&sysfs, "fan_control", payload, strlen(payload));
	if (r < 0) {
		char rec[128];
		attempt_fan_reset_msg(&sysfs, rec, sizeof(rec));
		tb21j8_err_set(err, classify_errno(-r),
			       "fan_control: %s; fan recovery: %s", strerror(-r), rec);
	}
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_fan_curves(const struct tb21j8_options *opts,
			  const struct tb21j8_curve *c1,
			  const struct tb21j8_curve *c2,
			  bool activate, struct tb21j8_err *err)
{
	char line1[256], line2[256], combined[600], mode_buf[32];
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };

	if ((r = tb21j8_format_curve_line(c1, line1, sizeof(line1), err)) < 0 ||
	    (r = tb21j8_format_curve_line(c2, line2, sizeof(line2), err)) < 0)
		return r;
	if (snprintf(combined, sizeof(combined), "%s | %s\n", line1, line2) >= (int)sizeof(combined)) {
		tb21j8_err_set(err, TB21J8_ERR_FAILED, "combined curve buffer overflow");
		return -ENOBUFS;
	}
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if (activate) {
		if ((r = require_control_enabled(&sysfs, err)) < 0)
			goto out;
		if ((r = read_attr_str(&sysfs, "fan_control", mode_buf, sizeof(mode_buf), err)) < 0)
			goto out;
		if (strcmp(mode_buf, "curve") == 0) {
			r = tb21j8_sysfs_write(&sysfs, "fan_control", "automatic\n", 10);
			if (r < 0) {
				tb21j8_err_set(err, classify_errno(-r),
					       "fan_control: %s; automatic reset failed; firmware state uncertain",
					       strerror(-r));
				goto out;
			}
		}
	}
	r = write_attr_str(&sysfs, "fan_curves", combined, err);
	if (r < 0)
		goto out;
	if (activate) {
		r = tb21j8_sysfs_write(&sysfs, "fan_control", "curve\n", 6);
		if (r < 0) {
			char rec[128];
			attempt_fan_reset_msg(&sysfs, rec, sizeof(rec));
			tb21j8_err_set(err, classify_errno(-r),
				       "fan_control: %s; fan recovery: %s", strerror(-r), rec);
		}
	}
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_fan_curve_mode(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;
	r = tb21j8_sysfs_write(&sysfs, "fan_control", "curve\n", 6);
	if (r < 0) {
		char rec[128];
		attempt_fan_reset_msg(&sysfs, rec, sizeof(rec));
		tb21j8_err_set(err, classify_errno(-r),
			       "fan_control: %s; fan recovery: %s", strerror(-r), rec);
	}
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_platform_profile(const struct tb21j8_options *opts,
				const char *profile, struct tb21j8_err *err)
{
	struct tb21j8_policy_req req;

	memset(&req, 0, sizeof(req));
	if (!tb21j8_profile_valid(profile)) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "unknown platform profile: %s", profile ? profile : "(null)");
		return -EINVAL;
	}
	req.has_base = true;
	snprintf(req.base, sizeof(req.base), "%s", profile);
	return tb21j8_set_policy(opts, &req, err);
}

int tb21j8_set_policy(const struct tb21j8_options *opts,
		      const struct tb21j8_policy_req *req, struct tb21j8_err *err)
{
	char payload[256];
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	bool dirty = false;

	if ((r = tb21j8_format_policy_req(req, payload, sizeof(payload), err)) < 0)
		return r;
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;
	if ((r = read_attr_bool(&sysfs, "policy_dirty", &dirty, err)) < 0)
		goto out;
	if (dirty) {
		tb21j8_err_set(err, TB21J8_ERR_DIRTY_STATE,
			       "policy ownership is dirty; call ReconcilePolicy first");
		r = -EUCLEAN;
		goto out;
	}
	r = write_attr_str(&sysfs, "policy_request", payload, err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_reconcile_policy(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	r = write_attr_str(&sysfs, "policy_reconcile", "adopt\n", err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_recover_policy(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	bool dirty = false;

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;
	if ((r = read_attr_bool(&sysfs, "policy_dirty", &dirty, err)) < 0)
		goto out;
	if (dirty) {
		tb21j8_err_set(err, TB21J8_ERR_DIRTY_STATE,
			       "policy ownership is dirty; call ReconcilePolicy before RecoverPolicy");
		r = -EUCLEAN;
		goto out;
	}
	r = write_attr_str(&sysfs, "policy_request", "recover=1\n", err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_set_power_limits(const struct tb21j8_options *opts,
			    uint32_t cpl1_watts, uint32_t cpl2_watts,
			    struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	bool qualified = false, dirty = false, possibly_manual = false;
	char payload[64];

	if (cpl1_watts < TB21J8_POWER_CPL1_MIN || cpl1_watts > TB21J8_POWER_CPL1_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "cpl1_watts must be within %u..%u",
			       TB21J8_POWER_CPL1_MIN, TB21J8_POWER_CPL1_MAX);
		return -EINVAL;
	}
	if (cpl2_watts < TB21J8_POWER_CPL2_MIN || cpl2_watts > TB21J8_POWER_CPL2_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "cpl2_watts must be within %u..%u",
			       TB21J8_POWER_CPL2_MIN, TB21J8_POWER_CPL2_MAX);
		return -EINVAL;
	}
	if (cpl2_watts < cpl1_watts) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "cpl2_watts must be greater than or equal to cpl1_watts");
		return -EINVAL;
	}
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	if ((r = require_control_enabled(&sysfs, err)) < 0)
		goto out;
	if ((r = read_attr_bool(&sysfs, "power_control_qualified", &qualified, err)) < 0)
		goto out;
	if (!qualified) {
		tb21j8_err_set(err, TB21J8_ERR_UNAVAILABLE,
			       "writable power range is not qualified");
		r = -ENODEV;
		goto out;
	}
	if ((r = read_attr_bool(&sysfs, "power_dirty", &dirty, err)) < 0)
		goto out;
	if (dirty) {
		tb21j8_err_set(err, TB21J8_ERR_DIRTY_STATE,
			       "power ownership is dirty; call ReconcilePower first");
		r = -EUCLEAN;
		goto out;
	}
	if ((r = read_attr_bool(&sysfs, "fan_possibly_manual", &possibly_manual, err)) < 0)
		goto out;
	if (possibly_manual) {
		tb21j8_err_set(err, TB21J8_ERR_BUSY,
			       "power limits cannot be written while manual fan control is active");
		r = -EBUSY;
		goto out;
	}
	snprintf(payload, sizeof(payload), "%u %u\n", cpl1_watts, cpl2_watts);
	r = write_attr_str(&sysfs, "power_request", payload, err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_reconcile_power(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	int lock_fd = -1, r;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	r = write_attr_str(&sysfs, "power_reconcile", "adopt\n", err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

/* ---------- Full staged configuration application ---------- */

int tb21j8_apply_config_on_sysfs(const struct tb21j8_sysfs *sysfs,
				 const struct tb21j8_config *cfg,
				 struct tb21j8_err *err)
{
	bool control_enabled = false, policy_dirty = false;
	bool power_qualified = false, power_dirty = false, possibly_manual = false;
	char cur_mode[32];
	char policy_payload[256], curve1[256], curve2[256], curves_payload[600], buf[64];
	bool needs_control = (cfg->mode != TB21J8_MODE_AUTOMATIC) || cfg->has_policy || cfg->has_power;
	bool will_reset_auto_first = false;
	int r;

	/* 1. Format and preflight all checks before issuing any firmware write. */
	if (cfg->has_policy &&
	    (r = tb21j8_format_policy_req(&cfg->policy, policy_payload, sizeof(policy_payload), err)) < 0)
		return r;
	if (cfg->mode == TB21J8_MODE_CURVE) {
		if ((r = tb21j8_format_curve_line(&cfg->curves[0], curve1, sizeof(curve1), err)) < 0 ||
		    (r = tb21j8_format_curve_line(&cfg->curves[1], curve2, sizeof(curve2), err)) < 0)
			return r;
		if (snprintf(curves_payload, sizeof(curves_payload), "%s | %s\n", curve1, curve2) >= (int)sizeof(curves_payload)) {
			tb21j8_err_set(err, TB21J8_ERR_FAILED, "combined curve buffer overflow");
			return -ENOBUFS;
		}
	}

	if ((r = read_attr_bool(sysfs, "fan_control_enabled", &control_enabled, err)) < 0)
		return r;
	if (needs_control && !control_enabled) {
		tb21j8_err_set(err, TB21J8_ERR_CONTROL_DISABLED,
			       "kernel module loaded with enable_control=0");
		return -EPERM;
	}
	if ((r = read_attr_str(sysfs, "fan_control", cur_mode, sizeof(cur_mode), err)) < 0)
		return r;
	if (cfg->has_policy) {
		if ((r = read_attr_bool(sysfs, "policy_dirty", &policy_dirty, err)) < 0)
			return r;
		if (policy_dirty) {
			tb21j8_err_set(err, TB21J8_ERR_DIRTY_STATE,
				       "policy ownership is dirty; explicit reconciliation required");
			return -EUCLEAN;
		}
	}
	if (cfg->has_power) {
		if ((r = read_attr_bool(sysfs, "power_control_qualified", &power_qualified, err)) < 0)
			return r;
		if (!power_qualified) {
			tb21j8_err_set(err, TB21J8_ERR_UNAVAILABLE,
				       "writable power range is not qualified");
			return -ENODEV;
		}
		if ((r = read_attr_bool(sysfs, "power_dirty", &power_dirty, err)) < 0)
			return r;
		if (power_dirty) {
			tb21j8_err_set(err, TB21J8_ERR_DIRTY_STATE,
				       "power ownership is dirty; explicit reconciliation required");
			return -EUCLEAN;
		}
		if ((r = read_attr_bool(sysfs, "fan_possibly_manual", &possibly_manual, err)) < 0)
			return r;
	}

	/* Reset fans to automatic first when entering automatic, replacing active curve,
	 * or clearing pre-existing manual fan state before writing power limits. */
	will_reset_auto_first =
		(cfg->mode == TB21J8_MODE_AUTOMATIC) ||
		(cfg->mode == TB21J8_MODE_CURVE &&
		 (strcmp(cur_mode, "curve") == 0 || (cfg->has_power && possibly_manual)));

	/* 2. Execute staged writes without implicit retry or rollback of policy/power. */
	if (will_reset_auto_first) {
		r = tb21j8_sysfs_write(sysfs, "fan_control", "automatic\n", 10);
		if (r < 0) {
			tb21j8_err_set(err, classify_errno(-r),
				       "fan_control: %s; automatic reset failed; firmware state uncertain",
				       strerror(-r));
			return r;
		}
	}

	if (cfg->has_policy) {
		r = write_attr_str(sysfs, "policy_request", policy_payload, err);
		if (r < 0)
			return r;
	}

	if (cfg->has_power) {
		snprintf(buf, sizeof(buf), "%u %u\n", cfg->power_limits[0], cfg->power_limits[1]);
		r = write_attr_str(sysfs, "power_request", buf, err);
		if (r < 0)
			return r;
	}

	if (cfg->mode == TB21J8_MODE_CURVE) {
		r = write_attr_str(sysfs, "fan_curves", curves_payload, err);
		if (r < 0)
			return r;
		r = tb21j8_sysfs_write(sysfs, "fan_control", "curve\n", 6);
		if (r < 0) {
			char rec[128];
			attempt_fan_reset_msg(sysfs, rec, sizeof(rec));
			tb21j8_err_set(err, classify_errno(-r),
				       "fan_control: %s; fan recovery: %s", strerror(-r), rec);
			return r;
		}
	} else if (cfg->mode == TB21J8_MODE_MANUAL) {
		snprintf(buf, sizeof(buf), "%u %u\n", cfg->targets[0], cfg->targets[1]);
		r = tb21j8_sysfs_write(sysfs, "fan_targets", buf, strlen(buf));
		if (r < 0) {
			char rec[128];
			attempt_fan_reset_msg(sysfs, rec, sizeof(rec));
			tb21j8_err_set(err, classify_errno(-r),
				       "fan_targets: %s; fan recovery: %s", strerror(-r), rec);
			return r;
		}
		if (cfg->has_duration) {
			snprintf(buf, sizeof(buf), "timed %u\n", cfg->duration_seconds);
			r = tb21j8_sysfs_write(sysfs, "fan_control", buf, strlen(buf));
			if (r < 0) {
				char rec[128];
				attempt_fan_reset_msg(sysfs, rec, sizeof(rec));
				tb21j8_err_set(err, classify_errno(-r),
					       "fan_control: %s; fan recovery: %s",
					       strerror(-r), rec);
				return r;
			}
		}
	}
	return 0;
}

int tb21j8_apply_config_json(const struct tb21j8_options *opts,
			     const char *json_text, size_t len,
			     struct tb21j8_err *err)
{
	struct tb21j8_config cfg;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	int lock_fd = -1, r;

	if ((r = tb21j8_parse_config_json(json_text, len, &cfg, err)) < 0)
		return r;
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, 0.0, &sysfs, err)) < 0)
		goto out;
	r = tb21j8_apply_config_on_sysfs(&sysfs, &cfg, err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_save_config_json(const struct tb21j8_options *opts,
			    const char *json_text, size_t len,
			    struct tb21j8_err *err)
{
	const char *path = (opts && opts->config_path) ? opts->config_path : TB21J8_DEFAULT_CONFIG_PATH;
	struct tb21j8_config cfg;
	int lock_fd = -1, r;

	if ((r = tb21j8_parse_config_json(json_text, len, &cfg, err)) < 0)
		return r;
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	r = tb21j8_config_save_atomic(path, &cfg, err);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_clear_config(const struct tb21j8_options *opts, struct tb21j8_err *err)
{
	const char *path = (opts && opts->config_path) ? opts->config_path : TB21J8_DEFAULT_CONFIG_PATH;
	int lock_fd = -1, r;

	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	r = tb21j8_config_clear(path, err);
	tb21j8_lock_release(lock_fd);
	return r;
}

int tb21j8_restore_once(const struct tb21j8_options *opts, double wait_seconds,
			struct tb21j8_err *err)
{
	const char *path = (opts && opts->config_path) ? opts->config_path : TB21J8_DEFAULT_CONFIG_PATH;
	struct tb21j8_config cfg;
	struct tb21j8_sysfs sysfs = { .dirfd = -1 };
	int lock_fd = -1, r;

	if (wait_seconds < 0.0 || wait_seconds > TB21J8_WAIT_SECONDS_MAX) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "wait_seconds must be within 0..%.0f", TB21J8_WAIT_SECONDS_MAX);
		return -EINVAL;
	}
	if ((r = tb21j8_config_load_trusted(path, opts ? opts->require_root_config : true, &cfg, err)) < 0)
		return r;
	if ((r = tb21j8_lock_acquire(opts, &lock_fd, err)) < 0)
		return r;
	if ((r = tb21j8_sysfs_open_unique(opts, wait_seconds, &sysfs, err)) < 0)
		goto out;
	r = tb21j8_apply_config_on_sysfs(&sysfs, &cfg, err);
out:
	tb21j8_sysfs_close(&sysfs);
	tb21j8_lock_release(lock_fd);
	return r;
}
