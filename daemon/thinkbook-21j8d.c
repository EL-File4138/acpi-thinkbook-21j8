// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include "controller_core.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <systemd/sd-event.h>
#include <unistd.h>

struct daemon_ctx {
	sd_bus *bus;
	sd_event *event;
	sd_event_source *poll_timer;
	struct tb21j8_options opts;
	struct tb21j8_properties props;
	bool polkit_enabled;
	uint64_t poll_interval_usec;
};

typedef int (*authorized_fn)(struct daemon_ctx *d, sd_bus_message *call,
			     struct tb21j8_err *err);

struct pending_auth {
	struct daemon_ctx *d;
	sd_bus_message *call;
	sd_bus_slot *slot;
	authorized_fn fn;
	const char *action_id;
};

/* ---------- Property refresh & PropertiesChanged emission ---------- */

static void refresh_properties(struct daemon_ctx *d, bool emit)
{
	struct tb21j8_properties next;
	const char *changed[10];
	size_t n = 0;

	tb21j8_read_properties(&d->opts, &next);
	if (!emit) {
		d->props = next;
		return;
	}
	if (next.available != d->props.available)
		changed[n++] = "Available";
	if (next.control_enabled != d->props.control_enabled)
		changed[n++] = "ControlEnabled";
	if (next.power_control_qualified != d->props.power_control_qualified)
		changed[n++] = "PowerControlQualified";
	if (strcmp(next.fan_control_mode, d->props.fan_control_mode) != 0)
		changed[n++] = "FanControlMode";
	if (strcmp(next.platform_profile, d->props.platform_profile) != 0)
		changed[n++] = "PlatformProfile";
	bool choices_diff = (next.choice_count != d->props.choice_count);
	for (size_t i = 0; !choices_diff && i < next.choice_count; i++) {
		if (strcmp(next.platform_profile_choices[i],
			   d->props.platform_profile_choices[i]) != 0)
			choices_diff = true;
	}
	if (choices_diff)
		changed[n++] = "PlatformProfileChoices";
	if (next.policy_dirty != d->props.policy_dirty)
		changed[n++] = "PolicyDirty";
	if (next.power_owned != d->props.power_owned)
		changed[n++] = "PowerOwned";
	if (next.power_dirty != d->props.power_dirty)
		changed[n++] = "PowerDirty";

	d->props = next;
	if (n > 0) {
		changed[n] = NULL;
		sd_bus_emit_properties_changed_strv(d->bus, TB21J8_OBJECT_PATH,
						    TB21J8_INTERFACE_NAME,
						    (char **)changed);
	}
}

static int on_poll_timer(sd_event_source *s, uint64_t usec, void *userdata)
{
	struct daemon_ctx *d = userdata;
	(void)usec;

	refresh_properties(d, true);
	sd_event_source_set_time_relative(s, d->poll_interval_usec);
	return 0;
}

/* ---------- D-Bus message serialization helpers ---------- */

static int append_dict_u32(sd_bus_message *m, const char *key, uint32_t v)
{
	return sd_bus_message_append(m, "{sv}", key, "u", v);
}

static int append_dict_i32(sd_bus_message *m, const char *key, int32_t v)
{
	return sd_bus_message_append(m, "{sv}", key, "i", v);
}

static int append_dict_u64(sd_bus_message *m, const char *key, uint64_t v)
{
	return sd_bus_message_append(m, "{sv}", key, "t", v);
}

static int append_dict_bool(sd_bus_message *m, const char *key, bool v)
{
	return sd_bus_message_append(m, "{sv}", key, "b", (int)v);
}

static int append_dict_str(sd_bus_message *m, const char *key, const char *v)
{
	return sd_bus_message_append(m, "{sv}", key, "s", v ? v : "");
}

static int append_temperatures_entry(sd_bus_message *m,
				     const struct tb21j8_temp_reading temps[TB21J8_TEMP_COUNT])
{
	int r;

	r = sd_bus_message_open_container(m, 'e', "sv");
	if (r < 0)
		return r;
	r = sd_bus_message_append_basic(m, 's', "temperatures");
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'v', "aa{sv}");
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'a', "a{sv}");
	if (r < 0)
		return r;
	for (size_t i = 0; i < TB21J8_TEMP_COUNT; i++) {
		r = sd_bus_message_open_container(m, 'a', "{sv}");
		if (r < 0)
			return r;
		if ((r = append_dict_u32(m, "channel", temps[i].channel)) < 0 ||
		    (r = append_dict_str(m, "label", temps[i].label)) < 0 ||
		    (r = append_dict_i32(m, "millidegrees", temps[i].temp_mc)) < 0 ||
		    (r = append_dict_bool(m, "valid", temps[i].valid)) < 0)
			return r;
		r = sd_bus_message_close_container(m);
		if (r < 0)
			return r;
	}
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int append_curve_dict(sd_bus_message *m, const struct tb21j8_curve *c)
{
	int r;

	r = sd_bus_message_open_container(m, 'a', "{sv}");
	if (r < 0)
		return r;
	if ((r = append_dict_bool(m, "configured", c->configured)) < 0 ||
	    (r = append_dict_u32(m, "source", c->source)) < 0 ||
	    (r = append_dict_u32(m, "hysteresis_mc", c->hysteresis_mc)) < 0 ||
	    (r = append_dict_u32(m, "rise_ms", c->rise_ms)) < 0 ||
	    (r = append_dict_u32(m, "fall_ms", c->fall_ms)) < 0)
		return r;

	r = sd_bus_message_open_container(m, 'e', "sv");
	if (r < 0)
		return r;
	r = sd_bus_message_append_basic(m, 's', "points");
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'v', "a(iu)");
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'a', "(iu)");
	if (r < 0)
		return r;
	for (size_t i = 0; i < c->point_count; i++) {
		r = sd_bus_message_append(m, "(iu)", c->points[i].temp_mc, c->points[i].rpm);
		if (r < 0)
			return r;
	}
	if ((r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int append_u32_pair_entry(sd_bus_message *m, const char *key, uint32_t a, uint32_t b)
{
	int r;

	if ((r = sd_bus_message_open_container(m, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(m, 's', key)) < 0 ||
	    (r = sd_bus_message_open_container(m, 'v', "au")) < 0 ||
	    (r = sd_bus_message_open_container(m, 'a', "u")) < 0 ||
	    (r = sd_bus_message_append_basic(m, 'u', &a)) < 0 ||
	    (r = sd_bus_message_append_basic(m, 'u', &b)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0)
		return r;
	return 0;
}

static int append_i32_pair_entry(sd_bus_message *m, const char *key, int32_t a, int32_t b)
{
	int r;

	if ((r = sd_bus_message_open_container(m, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(m, 's', key)) < 0 ||
	    (r = sd_bus_message_open_container(m, 'v', "ai")) < 0 ||
	    (r = sd_bus_message_open_container(m, 'a', "i")) < 0 ||
	    (r = sd_bus_message_append_basic(m, 'i', &a)) < 0 ||
	    (r = sd_bus_message_append_basic(m, 'i', &b)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0 ||
	    (r = sd_bus_message_close_container(m)) < 0)
		return r;
	return 0;
}

/* ---------- D-Bus message deserialization helpers ---------- */

static int read_variant_u32(sd_bus_message *m, uint32_t *out)
{
	const char *contents = NULL;
	char type = 0;
	int r;

	r = sd_bus_message_peek_type(m, &type, &contents);
	if (r < 0 || type != 'v' || !contents)
		return -EINVAL;
	if (strcmp(contents, "u") == 0) {
		r = sd_bus_message_read(m, "v", "u", out);
		return r < 0 ? r : 0;
	}
	if (strcmp(contents, "i") == 0) {
		int32_t v = 0;
		r = sd_bus_message_read(m, "v", "i", &v);
		if (r < 0)
			return r;
		if (v < 0)
			return -ERANGE;
		*out = (uint32_t)v;
		return 0;
	}
	if (strcmp(contents, "q") == 0) {
		uint16_t v = 0;
		r = sd_bus_message_read(m, "v", "q", &v);
		if (r < 0)
			return r;
		*out = v;
		return 0;
	}
	if (strcmp(contents, "y") == 0) {
		uint8_t v = 0;
		r = sd_bus_message_read(m, "v", "y", &v);
		if (r < 0)
			return r;
		*out = v;
		return 0;
	}
	if (strcmp(contents, "t") == 0) {
		uint64_t v = 0;
		r = sd_bus_message_read(m, "v", "t", &v);
		if (r < 0)
			return r;
		if (v > UINT32_MAX)
			return -ERANGE;
		*out = (uint32_t)v;
		return 0;
	}
	if (strcmp(contents, "x") == 0) {
		int64_t v = 0;
		r = sd_bus_message_read(m, "v", "x", &v);
		if (r < 0)
			return r;
		if (v < 0 || v > UINT32_MAX)
			return -ERANGE;
		*out = (uint32_t)v;
		return 0;
	}
	return -EINVAL;
}

static int read_variant_bool_or_01(sd_bus_message *m, uint32_t *out)
{
	const char *contents = NULL;
	char type = 0;
	int r;

	r = sd_bus_message_peek_type(m, &type, &contents);
	if (r < 0 || type != 'v' || !contents)
		return -EINVAL;
	if (strcmp(contents, "b") == 0) {
		int b = 0;
		r = sd_bus_message_read(m, "v", "b", &b);
		if (r < 0)
			return r;
		*out = b ? 1U : 0U;
		return 0;
	}
	return read_variant_u32(m, out);
}

static int read_curve_from_msg(sd_bus_message *m, const char *label,
			       struct tb21j8_curve *out, struct tb21j8_err *err)
{
	bool seen_src = false, seen_hyst = false, seen_rise = false;
	bool seen_fall = false, seen_pts = false;
	int r;

	memset(out, 0, sizeof(*out));
	r = sd_bus_message_enter_container(m, 'a', "{sv}");
	if (r < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "%s: invalid curve dict", label);
		return -EINVAL;
	}
	while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
		const char *key = NULL;
		r = sd_bus_message_read_basic(m, 's', &key);
		if (r < 0)
			return -EINVAL;

		if (strcmp(key, "source") == 0) {
			if (read_variant_u32(m, &out->source) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.source: expected uint32", label);
				return -EINVAL;
			}
			seen_src = true;
		} else if (strcmp(key, "hysteresis_mc") == 0) {
			if (read_variant_u32(m, &out->hysteresis_mc) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.hysteresis_mc: expected uint32", label);
				return -EINVAL;
			}
			seen_hyst = true;
		} else if (strcmp(key, "rise_ms") == 0) {
			if (read_variant_u32(m, &out->rise_ms) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.rise_ms: expected uint32", label);
				return -EINVAL;
			}
			seen_rise = true;
		} else if (strcmp(key, "fall_ms") == 0) {
			if (read_variant_u32(m, &out->fall_ms) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.fall_ms: expected uint32", label);
				return -EINVAL;
			}
			seen_fall = true;
		} else if (strcmp(key, "points") == 0) {
			const char *contents = NULL;
			char vtype = 0;

			if (sd_bus_message_peek_type(m, &vtype, &contents) < 0 ||
			    vtype != 'v' || !contents ||
			    (strcmp(contents, "a(iu)") != 0 && strcmp(contents, "a(uu)") != 0 &&
			     strcmp(contents, "a(ii)") != 0)) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "%s.points: expected a(iu)", label);
				return -EINVAL;
			}
			r = sd_bus_message_enter_container(m, 'v', contents);
			if (r < 0)
				return -EINVAL;
			r = sd_bus_message_enter_container(m, 'a', contents + 1);
			if (r < 0)
				return -EINVAL;
			out->point_count = 0;
			while ((r = sd_bus_message_enter_container(m, 'r',
								   strcmp(contents, "a(iu)") == 0 ? "iu" :
								   strcmp(contents, "a(uu)") == 0 ? "uu" : "ii")) > 0) {
				int32_t t_mc = 0;
				uint32_t rpm = 0;

				if (strcmp(contents, "a(iu)") == 0) {
					r = sd_bus_message_read(m, "iu", &t_mc, &rpm);
				} else if (strcmp(contents, "a(uu)") == 0) {
					uint32_t tu = 0;
					r = sd_bus_message_read(m, "uu", &tu, &rpm);
					if (tu > INT32_MAX) {
						tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
							       "%s.points: temp overflow", label);
						return -EINVAL;
					}
					t_mc = (int32_t)tu;
				} else {
					int32_t ri = 0;
					r = sd_bus_message_read(m, "ii", &t_mc, &ri);
					if (ri < 0) {
						tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
							       "%s.points: negative RPM", label);
						return -EINVAL;
					}
					rpm = (uint32_t)ri;
				}
				if (r < 0)
					return -EINVAL;
				if (out->point_count >= TB21J8_CURVE_MAX_POINTS) {
					tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
						       "%s.points: too many points (max %u)",
						       label, TB21J8_CURVE_MAX_POINTS);
					return -EINVAL;
				}
				out->points[out->point_count].temp_mc = t_mc;
				out->points[out->point_count].rpm = rpm;
				out->point_count++;
				r = sd_bus_message_exit_container(m);
				if (r < 0)
					return -EINVAL;
			}
			if (r < 0 ||
			    sd_bus_message_exit_container(m) < 0 ||
			    sd_bus_message_exit_container(m) < 0)
				return -EINVAL;
			seen_pts = true;
		} else {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "%s: unexpected key '%s'", label, key);
			return -EINVAL;
		}
		r = sd_bus_message_exit_container(m);
		if (r < 0)
			return -EINVAL;
	}
	if (r < 0 || sd_bus_message_exit_container(m) < 0)
		return -EINVAL;
	if (!seen_src || !seen_hyst || !seen_rise || !seen_fall || !seen_pts) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
			       "%s: missing required curve field", label);
		return -EINVAL;
	}
	out->configured = true;
	return tb21j8_validate_curve(out, label, err);
}

static int read_policy_from_msg(sd_bus_message *m, struct tb21j8_policy_req *out,
				struct tb21j8_err *err)
{
	int r;

	memset(out, 0, sizeof(*out));
	r = sd_bus_message_enter_container(m, 'a', "{sv}");
	if (r < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "invalid policy dictionary");
		return -EINVAL;
	}
	while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
		const char *key = NULL;
		r = sd_bus_message_read_basic(m, 's', &key);
		if (r < 0)
			return -EINVAL;

		if (strcmp(key, "base") == 0) {
			const char *s = NULL;
			if (sd_bus_message_read(m, "v", "s", &s) < 0 || !s) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
					       "policy.base: expected string");
				return -EINVAL;
			}
			snprintf(out->base, sizeof(out->base), "%s", s);
			out->has_base = true;
		} else if (strcmp(key, "vstp") == 0) {
			if (read_variant_bool_or_01(m, &out->vstp) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.vstp: expected bool/u32");
				return -EINVAL;
			}
			out->has_vstp = true;
		} else if (strcmp(key, "vapm") == 0) {
			if (read_variant_bool_or_01(m, &out->vapm) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.vapm: expected bool/u32");
				return -EINVAL;
			}
			out->has_vapm = true;
		} else if (strcmp(key, "vaqm") == 0) {
			if (read_variant_bool_or_01(m, &out->vaqm) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.vaqm: expected bool/u32");
				return -EINVAL;
			}
			out->has_vaqm = true;
		} else if (strcmp(key, "viep") == 0) {
			if (read_variant_bool_or_01(m, &out->viep) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.viep: expected bool/u32");
				return -EINVAL;
			}
			out->has_viep = true;
		} else if (strcmp(key, "vibs") == 0) {
			if (read_variant_bool_or_01(m, &out->vibs) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.vibs: expected bool/u32");
				return -EINVAL;
			}
			out->has_vibs = true;
		} else if (strcmp(key, "gaming") == 0) {
			if (read_variant_bool_or_01(m, &out->gaming) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.gaming: expected bool/u32");
				return -EINVAL;
			}
			out->has_gaming = true;
		} else if (strcmp(key, "sube") == 0) {
			if (read_variant_bool_or_01(m, &out->sube) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.sube: expected bool/u32");
				return -EINVAL;
			}
			out->has_sube = true;
		} else if (strcmp(key, "intelligent") == 0) {
			if (read_variant_u32(m, &out->intelligent) < 0) {
				tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "policy.intelligent: expected uint32 0..2");
				return -EINVAL;
			}
			out->has_intelligent = true;
		} else {
			tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT,
				       "unknown policy key: %s", key);
			return -EINVAL;
		}
		r = sd_bus_message_exit_container(m);
		if (r < 0)
			return -EINVAL;
	}
	if (r < 0 || sd_bus_message_exit_container(m) < 0)
		return -EINVAL;
	return tb21j8_validate_policy_req(out, err);
}

/* ---------- Async Polkit authorization ---------- */

static void finish_authorized(struct daemon_ctx *d, sd_bus_message *call, authorized_fn fn)
{
	struct tb21j8_err err = { 0 };
	int r;

	sd_bus_message_rewind(call, true);
	r = fn(d, call, &err);
	refresh_properties(d, true);
	if (r < 0) {
		const char *name = err.dbus_name ? err.dbus_name : TB21J8_ERR_FAILED;
		const char *msg = err.msg[0] ? err.msg : strerror(-r);
		sd_bus_reply_method_errorf(call, name, "%s", msg);
	} else {
		sd_bus_reply_method_return(call, "");
	}
}

static int on_polkit_reply(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
	struct pending_auth *pa = userdata;
	int is_auth = 0, is_challenge = 0;
	int r;
	(void)ret_error;

	if (sd_bus_message_is_method_error(reply, NULL)) {
		const sd_bus_error *e = sd_bus_message_get_error(reply);
		sd_bus_reply_method_errorf(pa->call, TB21J8_ERR_UNAUTHORIZED,
					   "polkit check failed for %s: %s",
					   pa->action_id,
					   (e && e->message) ? e->message : "unknown error");
		goto cleanup;
	}

	r = sd_bus_message_enter_container(reply, 'r', "bba{ss}");
	if (r < 0 || sd_bus_message_read(reply, "bb", &is_auth, &is_challenge) < 0) {
		sd_bus_reply_method_errorf(pa->call, TB21J8_ERR_UNAUTHORIZED,
					   "malformed polkit reply for %s", pa->action_id);
		goto cleanup;
	}
	if (!is_auth) {
		sd_bus_reply_method_errorf(pa->call, TB21J8_ERR_UNAUTHORIZED,
					   "not authorized for %s", pa->action_id);
		goto cleanup;
	}

	finish_authorized(pa->d, pa->call, pa->fn);

cleanup:
	sd_bus_slot_unref(pa->slot);
	sd_bus_message_unref(pa->call);
	free(pa);
	return 1;
}

static int dispatch_privileged(struct daemon_ctx *d, sd_bus_message *m,
			       const char *action_id, authorized_fn fn)
{
	sd_bus_creds *creds = NULL;
	uid_t euid = (uid_t)-1;
	const char *sender;
	struct pending_auth *pa;
	sd_bus_message *req = NULL;
	int r;

	if (!d->polkit_enabled) {
		finish_authorized(d, m, fn);
		return 1;
	}

	/* Root callers always satisfy polkit without requiring polkitd at early boot. */
	if (sd_bus_query_sender_creds(m, SD_BUS_CREDS_EUID, &creds) >= 0) {
		if (sd_bus_creds_get_euid(creds, &euid) >= 0 && euid == 0) {
			sd_bus_creds_unref(creds);
			finish_authorized(d, m, fn);
			return 1;
		}
		sd_bus_creds_unref(creds);
	}

	sender = sd_bus_message_get_sender(m);
	if (!sender) {
		return sd_bus_reply_method_errorf(m, TB21J8_ERR_UNAUTHORIZED,
						  "missing D-Bus sender for %s", action_id);
	}

	r = sd_bus_message_new_method_call(d->bus, &req,
					   "org.freedesktop.PolicyKit1",
					   "/org/freedesktop/PolicyKit1/Authority",
					   "org.freedesktop.PolicyKit1.Authority",
					   "CheckAuthorization");
	if (r < 0)
		return r;

	r = sd_bus_message_append(req, "(sa{sv})sa{ss}us",
				  "system-bus-name", 1, "name", "s", sender,
				  action_id,
				  0,
				  (uint32_t)1, /* AllowUserInteraction */
				  "");
	if (r < 0) {
		sd_bus_message_unref(req);
		return r;
	}

	pa = calloc(1, sizeof(*pa));
	if (!pa) {
		sd_bus_message_unref(req);
		return -ENOMEM;
	}
	pa->d = d;
	pa->call = sd_bus_message_ref(m);
	pa->fn = fn;
	pa->action_id = action_id;

	r = sd_bus_call_async(d->bus, &pa->slot, req, on_polkit_reply, pa, 0);
	sd_bus_message_unref(req);
	if (r < 0) {
		sd_bus_message_unref(pa->call);
		free(pa);
		return sd_bus_reply_method_errorf(m, TB21J8_ERR_UNAUTHORIZED,
						  "failed to contact polkit: %s", strerror(-r));
	}
	return 1;
}

/* ---------- Property getters ---------- */

static int prop_available(sd_bus *bus, const char *path, const char *iface,
			  const char *prop, sd_bus_message *reply, void *userdata,
			  sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.available);
}

static int prop_control_enabled(sd_bus *bus, const char *path, const char *iface,
				const char *prop, sd_bus_message *reply, void *userdata,
				sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.control_enabled);
}

static int prop_power_qualified(sd_bus *bus, const char *path, const char *iface,
				const char *prop, sd_bus_message *reply, void *userdata,
				sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.power_control_qualified);
}

static int prop_fan_mode(sd_bus *bus, const char *path, const char *iface,
			 const char *prop, sd_bus_message *reply, void *userdata,
			 sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "s", d->props.fan_control_mode);
}

static int prop_platform_profile(sd_bus *bus, const char *path, const char *iface,
				 const char *prop, sd_bus_message *reply, void *userdata,
				 sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "s", d->props.platform_profile);
}

static int prop_platform_choices(sd_bus *bus, const char *path, const char *iface,
				 const char *prop, sd_bus_message *reply, void *userdata,
				 sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	int r;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;

	refresh_properties(d, false);
	r = sd_bus_message_open_container(reply, 'a', "s");
	if (r < 0)
		return r;
	for (size_t i = 0; i < d->props.choice_count; i++) {
		r = sd_bus_message_append_basic(reply, 's', d->props.platform_profile_choices[i]);
		if (r < 0)
			return r;
	}
	return sd_bus_message_close_container(reply);
}

static int prop_policy_dirty(sd_bus *bus, const char *path, const char *iface,
			     const char *prop, sd_bus_message *reply, void *userdata,
			     sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.policy_dirty);
}

static int prop_power_owned(sd_bus *bus, const char *path, const char *iface,
			    const char *prop, sd_bus_message *reply, void *userdata,
			    sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.power_owned);
}

static int prop_power_dirty(sd_bus *bus, const char *path, const char *iface,
			    const char *prop, sd_bus_message *reply, void *userdata,
			    sd_bus_error *err)
{
	struct daemon_ctx *d = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)err;
	refresh_properties(d, false);
	return sd_bus_message_append(reply, "b", (int)d->props.power_dirty);
}

/* ---------- Read-only methods ---------- */

static int method_get_telemetry(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct daemon_ctx *d = userdata;
	struct tb21j8_telemetry tel;
	struct tb21j8_err err = { 0 };
	sd_bus_message *reply = NULL;
	int r;

	r = tb21j8_get_telemetry(&d->opts, &tel, &err);
	if (r < 0)
		return sd_bus_error_set(ret_error, err.dbus_name, err.msg);

	r = sd_bus_message_new_method_return(m, &reply);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(reply, 'a', "{sv}");
	if (r < 0)
		goto fail;
	if ((r = append_u32_pair_entry(reply, "fan_rpm", tel.fan_rpm[0], tel.fan_rpm[1])) < 0 ||
	    (r = append_temperatures_entry(reply, tel.temps)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;
	r = sd_bus_send(d->bus, reply, NULL);
fail:
	sd_bus_message_unref(reply);
	return r < 0 ? r : 1;
}

static int method_get_status(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct daemon_ctx *d = userdata;
	struct tb21j8_status st;
	struct tb21j8_err err = { 0 };
	sd_bus_message *reply = NULL;
	int r;

	r = tb21j8_get_status(&d->opts, &st, &err);
	if (r < 0)
		return sd_bus_error_set(ret_error, err.dbus_name, err.msg);

	r = sd_bus_message_new_method_return(m, &reply);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(reply, 'a', "{sv}");
	if (r < 0)
		goto fail;

	if ((r = append_dict_bool(reply, "available", st.props.available)) < 0 ||
	    (r = append_dict_bool(reply, "control_enabled", st.props.control_enabled)) < 0)
		goto fail;

	/* fan */
	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "fan")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "a{sv}")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0 ||
	    (r = append_dict_str(reply, "mode", st.props.fan_control_mode)) < 0 ||
	    (r = append_u32_pair_entry(reply, "rpm", st.fan_rpm[0], st.fan_rpm[1])) < 0 ||
	    (r = append_u32_pair_entry(reply, "targets", st.fan_targets[0], st.fan_targets[1])) < 0 ||
	    (r = append_i32_pair_entry(reply, "applied", st.fan_applied[0], st.fan_applied[1])) < 0 ||
	    (r = append_dict_u64(reply, "session_remaining_ms", st.session_remaining_ms)) < 0 ||
	    (r = append_dict_bool(reply, "safety_override", st.safety_override)) < 0 ||
	    (r = append_dict_bool(reply, "possibly_manual", st.possibly_manual)) < 0 ||
	    (r = append_dict_u32(reply, "curve_generation", st.curve_generation)) < 0 ||
	    (r = append_dict_i32(reply, "last_error", st.fan_last_error)) < 0 ||
	    (r = append_dict_i32(reply, "recovery_error", st.fan_recovery_error)) < 0)
		goto fail;

	/* fan.curves */
	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "curves")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "aa{sv}")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "a{sv}")) < 0 ||
	    (r = append_curve_dict(reply, &st.curves[0])) < 0 ||
	    (r = append_curve_dict(reply, &st.curves[1])) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	/* close fan */
	if ((r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	/* temperatures */
	if ((r = append_temperatures_entry(reply, st.temps)) < 0)
		goto fail;

	/* policy */
	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "policy")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "a{sv}")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0 ||
	    (r = append_dict_str(reply, "platform_profile", st.props.platform_profile)) < 0)
		goto fail;

	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "platform_profile_choices")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "as")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "s")) < 0)
		goto fail;
	for (size_t i = 0; i < st.props.choice_count; i++) {
		r = sd_bus_message_append_basic(reply, 's', st.props.platform_profile_choices[i]);
		if (r < 0)
			goto fail;
	}
	if ((r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	if ((r = append_dict_u32(reply, "fcmo", st.policy_fcmo)) < 0 ||
	    (r = append_dict_u32(reply, "sube", st.policy_sube)) < 0 ||
	    (r = append_dict_u32(reply, "function", st.policy_function)) < 0 ||
	    (r = append_dict_u32(reply, "mode", st.policy_mode)) < 0 ||
	    (r = append_dict_u32(reply, "flags_raw", st.policy_flags)) < 0 ||
	    (r = append_dict_bool(reply, "gaming", st.policy_gaming)) < 0 ||
	    (r = append_dict_u32(reply, "smyh", st.policy_smyh)) < 0 ||
	    (r = append_dict_u32(reply, "smmc", st.policy_smmc)) < 0 ||
	    (r = append_dict_u32(reply, "saim", st.policy_saim)) < 0 ||
	    (r = append_dict_bool(reply, "dirty", st.policy_dirty)) < 0 ||
	    (r = append_dict_i32(reply, "operation_error", st.policy_operation_error)) < 0 ||
	    (r = append_dict_i32(reply, "recovery_error", st.policy_recovery_error)) < 0)
		goto fail;

	/* policy.flags */
	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "flags")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "a{sb}")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "{sb}")) < 0)
		goto fail;
	for (size_t i = 0; i < TB21J8_POLICY_FLAG_BIT_COUNT; i++) {
		int bit_set = ((st.policy_flags >> TB21J8_POLICY_FLAG_BITS[i].bit) & 1U) != 0;
		r = sd_bus_message_append(reply, "{sb}", TB21J8_POLICY_FLAG_BITS[i].name, bit_set);
		if (r < 0)
			goto fail;
	}
	if ((r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	/* close policy */
	if ((r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	/* power */
	if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
	    (r = sd_bus_message_append_basic(reply, 's', "power")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'v', "a{sv}")) < 0 ||
	    (r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0 ||
	    (r = append_dict_bool(reply, "qualified", st.power_qualified)) < 0 ||
	    (r = append_u32_pair_entry(reply, "limits_watts", st.power_limits[0], st.power_limits[1])) < 0 ||
	    (r = append_dict_bool(reply, "owned", st.power_owned)) < 0 ||
	    (r = append_dict_bool(reply, "dirty", st.power_dirty)) < 0 ||
	    (r = append_dict_i32(reply, "operation_error", st.power_operation_error)) < 0 ||
	    (r = append_dict_i32(reply, "observation_error", st.power_observation_error)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0 ||
	    (r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	/* close top-level a{sv} */
	if ((r = sd_bus_message_close_container(reply)) < 0)
		goto fail;

	r = sd_bus_send(d->bus, reply, NULL);
fail:
	sd_bus_message_unref(reply);
	return r < 0 ? r : 1;
}

static int method_get_saved_config(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct daemon_ctx *d = userdata;
	struct tb21j8_err err = { 0 };
	char *json = NULL;
	int r;

	r = tb21j8_get_saved_config_json(&d->opts, &json, &err);
	if (r < 0)
		return sd_bus_error_set(ret_error, err.dbus_name, err.msg);
	r = sd_bus_reply_method_return(m, "s", json ? json : "");
	free(json);
	return r;
}

/* ---------- Privileged method implementations ---------- */

static int exec_set_fan_automatic(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_set_fan_automatic(&d->opts, err);
}

static int exec_set_fan_targets(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	uint32_t f1 = 0, f2 = 0;

	if (sd_bus_message_read(m, "uu", &f1, &f2) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected (uu)");
		return -EINVAL;
	}
	return tb21j8_set_fan_targets(&d->opts, f1, f2, err);
}

static int exec_set_fan_timed(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	uint32_t f1 = 0, f2 = 0, dur = 0;

	if (sd_bus_message_read(m, "uuu", &f1, &f2, &dur) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected (uuu)");
		return -EINVAL;
	}
	return tb21j8_set_fan_timed(&d->opts, f1, f2, dur, err);
}

static int exec_set_fan_curves(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	struct tb21j8_curve c1, c2;
	int activate = 0;
	int r;

	if ((r = read_curve_from_msg(m, "fan1_curve", &c1, err)) < 0 ||
	    (r = read_curve_from_msg(m, "fan2_curve", &c2, err)) < 0)
		return r;
	if (sd_bus_message_read_basic(m, 'b', &activate) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected activate boolean");
		return -EINVAL;
	}
	return tb21j8_set_fan_curves(&d->opts, &c1, &c2, activate != 0, err);
}

static int exec_set_fan_curve_mode(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_set_fan_curve_mode(&d->opts, err);
}

static int exec_set_platform_profile(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	const char *profile = NULL;

	if (sd_bus_message_read(m, "s", &profile) < 0 || !profile) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected profile string");
		return -EINVAL;
	}
	return tb21j8_set_platform_profile(&d->opts, profile, err);
}

static int exec_set_policy(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	struct tb21j8_policy_req req;
	int r;

	r = read_policy_from_msg(m, &req, err);
	if (r < 0)
		return r;
	return tb21j8_set_policy(&d->opts, &req, err);
}

static int exec_reconcile_policy(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_reconcile_policy(&d->opts, err);
}

static int exec_recover_policy(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_recover_policy(&d->opts, err);
}

static int exec_set_power_limits(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	uint32_t cpl1 = 0, cpl2 = 0;

	if (sd_bus_message_read(m, "uu", &cpl1, &cpl2) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected (uu)");
		return -EINVAL;
	}
	return tb21j8_set_power_limits(&d->opts, cpl1, cpl2, err);
}

static int exec_reconcile_power(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_reconcile_power(&d->opts, err);
}

static int exec_apply_config(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	const char *json = NULL;

	if (sd_bus_message_read(m, "s", &json) < 0 || !json) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected JSON string");
		return -EINVAL;
	}
	return tb21j8_apply_config_json(&d->opts, json, strlen(json), err);
}

static int exec_save_config(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	const char *json = NULL;

	if (sd_bus_message_read(m, "s", &json) < 0 || !json) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected JSON string");
		return -EINVAL;
	}
	return tb21j8_save_config_json(&d->opts, json, strlen(json), err);
}

static int exec_clear_config(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_clear_config(&d->opts, err);
}

static int exec_set_control_enabled(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	int enabled = 0;

	if (sd_bus_message_read(m, "b", &enabled) < 0) {
		tb21j8_err_set(err, TB21J8_ERR_INVALID_ARGUMENT, "expected boolean");
		return -EINVAL;
	}
	return tb21j8_set_control_enabled(&d->opts, enabled != 0, err);
}

static int exec_restore_config(struct daemon_ctx *d, sd_bus_message *m, struct tb21j8_err *err)
{
	(void)m;
	return tb21j8_restore_once(&d->opts, 0.0, err);
}

/* ---------- Privileged method dispatchers ---------- */

#define DEFINE_PRIV_METHOD(name, action, exec_fn)                                    \
	static int method_##name(sd_bus_message *m, void *userdata, sd_bus_error *e) \
	{                                                                            \
		(void)e;                                                             \
		return dispatch_privileged(userdata, m, action, exec_fn);            \
	}

DEFINE_PRIV_METHOD(set_control_enabled, TB21J8_ACTION_TOGGLE_CONTROL, exec_set_control_enabled)
DEFINE_PRIV_METHOD(set_fan_automatic,   TB21J8_ACTION_CONTROL_FANS,  exec_set_fan_automatic)
DEFINE_PRIV_METHOD(set_fan_targets,     TB21J8_ACTION_CONTROL_FANS,  exec_set_fan_targets)
DEFINE_PRIV_METHOD(set_fan_timed,       TB21J8_ACTION_CONTROL_FANS,  exec_set_fan_timed)
DEFINE_PRIV_METHOD(set_fan_curves,      TB21J8_ACTION_CONTROL_FANS,  exec_set_fan_curves)
DEFINE_PRIV_METHOD(set_fan_curve_mode,  TB21J8_ACTION_CONTROL_FANS,  exec_set_fan_curve_mode)
DEFINE_PRIV_METHOD(set_platform_profile,TB21J8_ACTION_CONTROL_POLICY,exec_set_platform_profile)
DEFINE_PRIV_METHOD(set_policy,          TB21J8_ACTION_CONTROL_POLICY,exec_set_policy)
DEFINE_PRIV_METHOD(reconcile_policy,    TB21J8_ACTION_RECONCILE,     exec_reconcile_policy)
DEFINE_PRIV_METHOD(recover_policy,      TB21J8_ACTION_RECONCILE,     exec_recover_policy)
DEFINE_PRIV_METHOD(set_power_limits,    TB21J8_ACTION_CONTROL_POWER, exec_set_power_limits)
DEFINE_PRIV_METHOD(reconcile_power,     TB21J8_ACTION_RECONCILE,     exec_reconcile_power)
DEFINE_PRIV_METHOD(apply_config,        TB21J8_ACTION_MANAGE_CONFIG, exec_apply_config)
DEFINE_PRIV_METHOD(save_config,         TB21J8_ACTION_MANAGE_CONFIG, exec_save_config)
DEFINE_PRIV_METHOD(clear_config,        TB21J8_ACTION_MANAGE_CONFIG, exec_clear_config)
DEFINE_PRIV_METHOD(restore_config,      TB21J8_ACTION_MANAGE_CONFIG, exec_restore_config)

static const sd_bus_vtable controller_vtable[] = {
	SD_BUS_VTABLE_START(0),

	SD_BUS_PROPERTY("Available",              "b",  prop_available,        0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("ControlEnabled",         "b",  prop_control_enabled,  0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PowerControlQualified",  "b",  prop_power_qualified,  0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("FanControlMode",         "s",  prop_fan_mode,         0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PlatformProfile",        "s",  prop_platform_profile, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PlatformProfileChoices", "as", prop_platform_choices, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PolicyDirty",            "b",  prop_policy_dirty,     0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PowerOwned",             "b",  prop_power_owned,      0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("PowerDirty",             "b",  prop_power_dirty,      0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),

	SD_BUS_METHOD_WITH_NAMES("GetStatus", "", "", "a{sv}", SD_BUS_PARAM(status),
				 method_get_status, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("GetTelemetry", "", "", "a{sv}", SD_BUS_PARAM(telemetry),
				 method_get_telemetry, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("GetSavedConfiguration", "", "", "s", SD_BUS_PARAM(config_json),
				 method_get_saved_config, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_METHOD_WITH_NAMES("SetControlEnabled", "b", SD_BUS_PARAM(enabled), "", "",
				 method_set_control_enabled, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_METHOD_WITH_NAMES("SetFanAutomatic", "", "", "", "",
				 method_set_fan_automatic, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SetFanTargets", "uu",
				 SD_BUS_PARAM(fan1_rpm) SD_BUS_PARAM(fan2_rpm), "", "",
				 method_set_fan_targets, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SetFanTimed", "uuu",
				 SD_BUS_PARAM(fan1_rpm) SD_BUS_PARAM(fan2_rpm) SD_BUS_PARAM(duration_seconds), "", "",
				 method_set_fan_timed, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SetFanCurves", "a{sv}a{sv}b",
				 SD_BUS_PARAM(fan1_curve) SD_BUS_PARAM(fan2_curve) SD_BUS_PARAM(activate), "", "",
				 method_set_fan_curves, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SetFanCurveMode", "", "", "", "",
				 method_set_fan_curve_mode, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_METHOD_WITH_NAMES("SetPlatformProfile", "s", SD_BUS_PARAM(profile), "", "",
				 method_set_platform_profile, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SetPolicy", "a{sv}", SD_BUS_PARAM(request), "", "",
				 method_set_policy, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("ReconcilePolicy", "", "", "", "",
				 method_reconcile_policy, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("RecoverPolicy", "", "", "", "",
				 method_recover_policy, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_METHOD_WITH_NAMES("SetPowerLimits", "uu",
				 SD_BUS_PARAM(cpl1_watts) SD_BUS_PARAM(cpl2_watts), "", "",
				 method_set_power_limits, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("ReconcilePower", "", "", "", "",
				 method_reconcile_power, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_METHOD_WITH_NAMES("ApplyConfiguration", "s", SD_BUS_PARAM(config_json), "", "",
				 method_apply_config, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("SaveConfiguration", "s", SD_BUS_PARAM(config_json), "", "",
				 method_save_config, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("ClearConfiguration", "", "", "", "",
				 method_clear_config, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD_WITH_NAMES("RestoreConfiguration", "", "", "", "",
				 method_restore_config, SD_BUS_VTABLE_UNPRIVILEGED),

	SD_BUS_VTABLE_END,
};

static int on_signal(sd_event_source *s, const struct signalfd_siginfo *si, void *userdata)
{
	struct daemon_ctx *d = userdata;
	(void)s; (void)si;
	sd_event_exit(d->event, 0);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --system                   Connect to system bus (default)\n"
		"  --session                  Connect to session bus (for testing)\n"
		"  --hwmon-root PATH          Override /sys/class/hwmon\n"
		"  --acpi-root PATH           Override /sys/firmware/acpi\n"
		"  --config PATH              Override /etc/thinkbook-21j8/controller.json\n"
		"  --lock PATH                Override /run/lock/thinkbook-validation.lock\n"
		"  --poll-ms MS               Property poll interval in ms (default 1000)\n"
		"  --no-polkit                Disable Polkit checks (testing only)\n"
		"  --allow-fake-sysfs         Allow non-sysfs hwmon root (testing only)\n",
		prog);
}

int main(int argc, char **argv)
{
	struct daemon_ctx d;
	bool use_session = false;
	sigset_t ss;
	sd_bus_slot *vtable_slot = NULL;
	int r, opt;

	static const struct option long_opts[] = {
		{ "system",           no_argument,       NULL, 'S' },
		{ "session",          no_argument,       NULL, 's' },
		{ "hwmon-root",       required_argument, NULL, 'H' },
		{ "acpi-root",        required_argument, NULL, 'A' },
		{ "config",           required_argument, NULL, 'c' },
		{ "lock",             required_argument, NULL, 'l' },
		{ "poll-ms",          required_argument, NULL, 'p' },
		{ "no-polkit",        no_argument,       NULL, 'N' },
		{ "allow-fake-sysfs", no_argument,       NULL, 'F' },
		{ "help",             no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};

	memset(&d, 0, sizeof(d));
	tb21j8_options_default(&d.opts);
	d.polkit_enabled = true;
	d.poll_interval_usec = 1000000ULL;

	while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'S':
			use_session = false;
			break;
		case 's':
			use_session = true;
			break;
		case 'H':
			d.opts.hwmon_root = optarg;
			break;
		case 'A':
			d.opts.acpi_root = optarg;
			break;
		case 'c':
			d.opts.config_path = optarg;
			break;
		case 'l':
			d.opts.lock_path = optarg;
			break;
		case 'p': {
			unsigned long ms = strtoul(optarg, NULL, 10);
			if (ms < 100 || ms > 60000) {
				fprintf(stderr, "invalid --poll-ms (100..60000)\n");
				return 2;
			}
			d.poll_interval_usec = (uint64_t)ms * 1000ULL;
			break;
		}
		case 'N':
			d.polkit_enabled = false;
			break;
		case 'F':
			d.opts.allow_fake_sysfs = true;
			d.opts.require_root_config = false;
			break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}

	if (d.opts.allow_fake_sysfs && geteuid() == 0 && !use_session) {
		fprintf(stderr, "refusing --allow-fake-sysfs on system bus as root\n");
		return 2;
	}

	r = sd_event_default(&d.event);
	if (r < 0) {
		fprintf(stderr, "sd_event_default failed: %s\n", strerror(-r));
		goto out;
	}

	sigemptyset(&ss);
	sigaddset(&ss, SIGINT);
	sigaddset(&ss, SIGTERM);
	if (sigprocmask(SIG_BLOCK, &ss, NULL) < 0) {
		r = -errno;
		goto out;
	}
	if ((r = sd_event_add_signal(d.event, NULL, SIGINT, on_signal, &d)) < 0 ||
	    (r = sd_event_add_signal(d.event, NULL, SIGTERM, on_signal, &d)) < 0)
		goto out;

	r = use_session ? sd_bus_open_user(&d.bus) : sd_bus_open_system(&d.bus);
	if (r < 0) {
		fprintf(stderr, "failed to connect to %s bus: %s\n",
			use_session ? "session" : "system", strerror(-r));
		goto out;
	}

	refresh_properties(&d, false);

	r = sd_bus_add_object_vtable(d.bus, &vtable_slot, TB21J8_OBJECT_PATH,
				     TB21J8_INTERFACE_NAME, controller_vtable, &d);
	if (r < 0) {
		fprintf(stderr, "sd_bus_add_object_vtable failed: %s\n", strerror(-r));
		goto out;
	}

	r = sd_bus_request_name(d.bus, TB21J8_BUS_NAME, 0);
	if (r < 0) {
		fprintf(stderr, "sd_bus_request_name(%s) failed: %s\n",
			TB21J8_BUS_NAME, strerror(-r));
		goto out;
	}

	r = sd_bus_attach_event(d.bus, d.event, SD_EVENT_PRIORITY_NORMAL);
	if (r < 0) {
		fprintf(stderr, "sd_bus_attach_event failed: %s\n", strerror(-r));
		goto out;
	}

	r = sd_event_add_time_relative(d.event, &d.poll_timer, CLOCK_MONOTONIC,
				       d.poll_interval_usec, 50000ULL,
				       on_poll_timer, &d);
	if (r < 0)
		goto out;

	sd_notify(0, "READY=1");
	r = sd_event_loop(d.event);

out:
	sd_notify(0, "STOPPING=1");
	sd_event_source_unref(d.poll_timer);
	sd_bus_slot_unref(vtable_slot);
	sd_bus_flush_close_unref(d.bus);
	sd_event_unref(d.event);
	return r < 0 ? 1 : 0;
}
