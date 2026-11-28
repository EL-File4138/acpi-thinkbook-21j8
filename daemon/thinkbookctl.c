// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include "controller_core.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-json.h>
#include <unistd.h>

static int read_entire_file(const char *path, char **out_buf, size_t *out_len)
{
	int fd;
	struct stat st;
	char *buf;
	size_t total = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (!S_ISREG(st.st_mode)) {
		close(fd);
		return -EINVAL;
	}
	if (st.st_size > (off_t)TB21J8_MAX_CONFIG_BYTES) {
		close(fd);
		return -EFBIG;
	}
	buf = malloc(TB21J8_MAX_CONFIG_BYTES + 2);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	while (total <= TB21J8_MAX_CONFIG_BYTES) {
		ssize_t n = read(fd, buf + total, (TB21J8_MAX_CONFIG_BYTES + 1) - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			free(buf);
			close(fd);
			return -e;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	close(fd);
	if (total > TB21J8_MAX_CONFIG_BYTES) {
		free(buf);
		return -EFBIG;
	}
	buf[total] = '\0';
	*out_buf = buf;
	*out_len = total;
	return 0;
}

static int parse_u32_arg(const char *s, uint32_t *out)
{
	char *end = NULL;
	unsigned long v;

	if (!s || !*s || *s == '-')
		return -EINVAL;
	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno != 0 || *end != '\0' || v > UINT32_MAX)
		return -EINVAL;
	*out = (uint32_t)v;
	return 0;
}

/* ---------- Convert sd_bus_message value recursively into sd_json_variant ---------- */

static int bus_msg_to_json(sd_bus_message *m, sd_json_variant **ret);

static int bus_basic_to_json(sd_bus_message *m, char type, sd_json_variant **ret)
{
	int r;

	switch (type) {
	case 'b': {
		int b = 0;
		if ((r = sd_bus_message_read_basic(m, 'b', &b)) < 0)
			return r;
		return sd_json_variant_new_boolean(ret, b != 0);
	}
	case 'y': {
		uint8_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'y', &v)) < 0)
			return r;
		return sd_json_variant_new_unsigned(ret, v);
	}
	case 'n': {
		int16_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'n', &v)) < 0)
			return r;
		return sd_json_variant_new_integer(ret, v);
	}
	case 'q': {
		uint16_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'q', &v)) < 0)
			return r;
		return sd_json_variant_new_unsigned(ret, v);
	}
	case 'i': {
		int32_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'i', &v)) < 0)
			return r;
		return sd_json_variant_new_integer(ret, v);
	}
	case 'u': {
		uint32_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'u', &v)) < 0)
			return r;
		return sd_json_variant_new_unsigned(ret, v);
	}
	case 'x': {
		int64_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 'x', &v)) < 0)
			return r;
		return sd_json_variant_new_integer(ret, v);
	}
	case 't': {
		uint64_t v = 0;
		if ((r = sd_bus_message_read_basic(m, 't', &v)) < 0)
			return r;
		return sd_json_variant_new_unsigned(ret, v);
	}
	case 'd': {
		double v = 0;
		if ((r = sd_bus_message_read_basic(m, 'd', &v)) < 0)
			return r;
		return sd_json_variant_new_real(ret, v);
	}
	case 's':
	case 'o':
	case 'g': {
		const char *s = NULL;
		if ((r = sd_bus_message_read_basic(m, type, &s)) < 0)
			return r;
		return sd_json_variant_new_string(ret, s ? s : "");
	}
	default:
		return -ENOTSUP;
	}
}

static int bus_msg_to_json(sd_bus_message *m, sd_json_variant **ret)
{
	char type = 0;
	const char *contents = NULL;
	int r;

	r = sd_bus_message_peek_type(m, &type, &contents);
	if (r <= 0)
		return r;

	if (type == 'v') {
		if ((r = sd_bus_message_enter_container(m, 'v', contents)) < 0)
			return r;
		r = bus_msg_to_json(m, ret);
		if (r < 0)
			return r;
		return sd_bus_message_exit_container(m);
	}

	if (type == 'a' && contents && contents[0] == '{' && contents[1] == 's') {
		sd_json_variant *obj = NULL;
		if ((r = sd_json_variant_new_object(&obj, NULL, 0)) < 0)
			return r;
		if ((r = sd_bus_message_enter_container(m, 'a', contents)) < 0) {
			sd_json_variant_unref(obj);
			return r;
		}
		char entry_sig[64];
		size_t clen = strlen(contents);
		if (clen < 3 || clen - 2 >= sizeof(entry_sig)) {
			sd_json_variant_unref(obj);
			return -EINVAL;
		}
		memcpy(entry_sig, contents + 1, clen - 2);
		entry_sig[clen - 2] = '\0';

		while ((r = sd_bus_message_enter_container(m, 'e', entry_sig)) > 0) {
			const char *k = NULL;
			sd_json_variant *val = NULL;
			if ((r = sd_bus_message_read_basic(m, 's', &k)) < 0 ||
			    (r = bus_msg_to_json(m, &val)) < 0 ||
			    (r = sd_bus_message_exit_container(m)) < 0) {
				sd_json_variant_unref(val);
				sd_json_variant_unref(obj);
				return r;
			}
			r = sd_json_variant_set_field(&obj, k, val);
			sd_json_variant_unref(val);
			if (r < 0) {
				sd_json_variant_unref(obj);
				return r;
			}
		}
		if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) {
			sd_json_variant_unref(obj);
			return r;
		}
		*ret = obj;
		return 0;
	}

	if (type == 'a' || type == 'r') {
		sd_json_variant *arr = NULL;
		if ((r = sd_json_variant_new_array(&arr, NULL, 0)) < 0)
			return r;
		if ((r = sd_bus_message_enter_container(m, type, contents)) < 0) {
			sd_json_variant_unref(arr);
			return r;
		}
		for (;;) {
			char et = 0;
			const char *ec = NULL;
			sd_json_variant *elem = NULL;
			r = sd_bus_message_peek_type(m, &et, &ec);
			if (r < 0) {
				sd_json_variant_unref(arr);
				return r;
			}
			if (r == 0)
				break;
			r = bus_msg_to_json(m, &elem);
			if (r < 0) {
				sd_json_variant_unref(arr);
				return r;
			}
			r = sd_json_variant_append_array(&arr, elem);
			sd_json_variant_unref(elem);
			if (r < 0) {
				sd_json_variant_unref(arr);
				return r;
			}
		}
		if ((r = sd_bus_message_exit_container(m)) < 0) {
			sd_json_variant_unref(arr);
			return r;
		}
		*ret = arr;
		return 0;
	}

	return bus_basic_to_json(m, type, ret);
}

/* ---------- Human-readable printers ---------- */

static void print_telemetry_human(sd_json_variant *v)
{
	sd_json_variant *fans = sd_json_variant_by_key(v, "fan_rpm");
	sd_json_variant *temps = sd_json_variant_by_key(v, "temperatures");

	if (fans && sd_json_variant_elements(fans) >= 2) {
		printf("Fans: %llu RPM, %llu RPM\n",
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(fans, 0)),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(fans, 1)));
	}
	if (temps) {
		size_t n = sd_json_variant_elements(temps);
		for (size_t i = 0; i < n; i++) {
			sd_json_variant *t = sd_json_variant_by_index(temps, i);
			uint64_t ch = sd_json_variant_unsigned(sd_json_variant_by_key(t, "channel"));
			const char *label = sd_json_variant_string(sd_json_variant_by_key(t, "label"));
			bool valid = sd_json_variant_boolean(sd_json_variant_by_key(t, "valid"));
			int64_t mc = sd_json_variant_integer(sd_json_variant_by_key(t, "millidegrees"));
			if (valid)
				printf("  temp%llu (%s): %.1f C\n",
				       (unsigned long long)ch, label ? label : "", (double)mc / 1000.0);
			else
				printf("  temp%llu (%s): unavailable\n",
				       (unsigned long long)ch, label ? label : "");
		}
	}
}

static void print_status_human(sd_json_variant *v)
{
	sd_json_variant *fan = sd_json_variant_by_key(v, "fan");
	sd_json_variant *pol = sd_json_variant_by_key(v, "policy");
	sd_json_variant *pwr = sd_json_variant_by_key(v, "power");
	sd_json_variant *temps = sd_json_variant_by_key(v, "temperatures");

	printf("Controller available: %s (control_enabled=%s)\n",
	       sd_json_variant_boolean(sd_json_variant_by_key(v, "available")) ? "yes" : "no",
	       sd_json_variant_boolean(sd_json_variant_by_key(v, "control_enabled")) ? "yes" : "no");

	if (fan) {
		sd_json_variant *rpm = sd_json_variant_by_key(fan, "rpm");
		sd_json_variant *tgt = sd_json_variant_by_key(fan, "targets");
		sd_json_variant *app = sd_json_variant_by_key(fan, "applied");
		printf("Fan mode: %s (rpm=[%llu, %llu], targets=[%llu, %llu], applied=[%lld, %lld])\n",
		       sd_json_variant_string(sd_json_variant_by_key(fan, "mode")),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(rpm, 0)),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(rpm, 1)),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(tgt, 0)),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(tgt, 1)),
		       (long long)sd_json_variant_integer(sd_json_variant_by_index(app, 0)),
		       (long long)sd_json_variant_integer(sd_json_variant_by_index(app, 1)));
		uint64_t rem = sd_json_variant_unsigned(sd_json_variant_by_key(fan, "session_remaining_ms"));
		if (rem > 0)
			printf("  timed remaining: %llu ms\n", (unsigned long long)rem);
		printf("  safety_override=%s possibly_manual=%s curve_generation=%llu\n",
		       sd_json_variant_boolean(sd_json_variant_by_key(fan, "safety_override")) ? "true" : "false",
		       sd_json_variant_boolean(sd_json_variant_by_key(fan, "possibly_manual")) ? "true" : "false",
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_key(fan, "curve_generation")));
	}
	if (pol) {
		sd_json_variant *choices = sd_json_variant_by_key(pol, "platform_profile_choices");
		printf("Platform profile: %s (choices:",
		       sd_json_variant_string(sd_json_variant_by_key(pol, "platform_profile")));
		for (size_t i = 0; i < sd_json_variant_elements(choices); i++)
			printf(" %s", sd_json_variant_string(sd_json_variant_by_index(choices, i)));
		printf(")\n");
		printf("  policy: fcmo=%llu sube=%llu function=%llu mode=%llu gaming=%s dirty=%s\n",
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_key(pol, "fcmo")),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_key(pol, "sube")),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_key(pol, "function")),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_key(pol, "mode")),
		       sd_json_variant_boolean(sd_json_variant_by_key(pol, "gaming")) ? "true" : "false",
		       sd_json_variant_boolean(sd_json_variant_by_key(pol, "dirty")) ? "true" : "false");
	}
	if (pwr) {
		sd_json_variant *lim = sd_json_variant_by_key(pwr, "limits_watts");
		printf("Power limits: CPL1=%llu W, CPL2=%llu W (qualified=%s owned=%s dirty=%s)\n",
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(lim, 0)),
		       (unsigned long long)sd_json_variant_unsigned(sd_json_variant_by_index(lim, 1)),
		       sd_json_variant_boolean(sd_json_variant_by_key(pwr, "qualified")) ? "true" : "false",
		       sd_json_variant_boolean(sd_json_variant_by_key(pwr, "owned")) ? "true" : "false",
		       sd_json_variant_boolean(sd_json_variant_by_key(pwr, "dirty")) ? "true" : "false");
	}
	if (temps) {
		printf("Temperatures:\n");
		size_t n = sd_json_variant_elements(temps);
		for (size_t i = 0; i < n; i++) {
			sd_json_variant *t = sd_json_variant_by_index(temps, i);
			uint64_t ch = sd_json_variant_unsigned(sd_json_variant_by_key(t, "channel"));
			const char *label = sd_json_variant_string(sd_json_variant_by_key(t, "label"));
			bool valid = sd_json_variant_boolean(sd_json_variant_by_key(t, "valid"));
			int64_t mc = sd_json_variant_integer(sd_json_variant_by_key(t, "millidegrees"));
			if (valid)
				printf("  temp%llu (%s): %.1f C\n",
				       (unsigned long long)ch, label ? label : "", (double)mc / 1000.0);
			else
				printf("  temp%llu (%s): unavailable\n",
				       (unsigned long long)ch, label ? label : "");
		}
	}
}

/* ---------- Bus helpers ---------- */

static int open_bus(bool session, sd_bus **ret)
{
	int r = session ? sd_bus_open_user(ret) : sd_bus_open_system(ret);

	if (r < 0)
		fprintf(stderr, "error: failed to connect to %s D-Bus: %s\n",
			session ? "session" : "system", strerror(-r));
	return r;
}

static void print_bus_error(const sd_bus_error *e, int r)
{
	if (e && e->name)
		fprintf(stderr, "error: %s: %s\n", e->name, e->message ? e->message : "");
	else
		fprintf(stderr, "error: %s\n", strerror(-r));
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: thinkbookctl [--session] <command> [args...]\n\n"
		"D-Bus commands:\n"
		"  status [--json]\n"
		"  telemetry [--json]\n"
		"  control <on|off>\n"
		"  fan auto\n"
		"  fan set <fan1_rpm> <fan2_rpm>\n"
		"  fan timed <fan1_rpm> <fan2_rpm> <duration_seconds>\n"
		"  fan curve\n"
		"  profile <low-power|quiet|balanced|balanced-performance|performance>\n"
		"  policy <key=value ...>\n"
		"  policy reconcile | recover\n"
		"  power <cpl1_watts> <cpl2_watts>\n"
		"  power reconcile\n"
		"  config show\n"
		"  config apply <file>\n"
		"  config save <file>\n"
		"  config clear\n"
		"  config restore\n\n"
		"Local commands (no D-Bus required):\n"
		"  config validate <file>\n"
		"  restore [--config PATH] [--wait-seconds N] [--hwmon-root PATH] [--lock PATH] [--allow-fake-sysfs]\n");
}

/* ---------- Command handlers ---------- */

static int cmd_restore_local(int argc, char **argv)
{
	struct tb21j8_options opts;
	struct tb21j8_err err = { 0 };
	double wait_seconds = 0.0;
	int r;

	tb21j8_options_default(&opts);
	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
			opts.config_path = argv[++i];
		} else if (strcmp(argv[i], "--hwmon-root") == 0 && i + 1 < argc) {
			opts.hwmon_root = argv[++i];
		} else if (strcmp(argv[i], "--lock") == 0 && i + 1 < argc) {
			opts.lock_path = argv[++i];
		} else if (strcmp(argv[i], "--wait-seconds") == 0 && i + 1 < argc) {
			char *end = NULL;
			errno = 0;
			wait_seconds = strtod(argv[++i], &end);
			if (errno != 0 || !end || *end != '\0') {
				fprintf(stderr, "error: invalid --wait-seconds\n");
				return 2;
			}
		} else if (strcmp(argv[i], "--allow-fake-sysfs") == 0) {
			opts.allow_fake_sysfs = true;
			opts.require_root_config = false;
		} else {
			fprintf(stderr, "error: unknown restore argument: %s\n", argv[i]);
			return 2;
		}
	}

	r = tb21j8_restore_once(&opts, wait_seconds, &err);
	if (r < 0) {
		fprintf(stderr, "error: %s\n", err.msg[0] ? err.msg : strerror(-r));
		return 1;
	}
	return 0;
}

static int cmd_dict_method(bool session, const char *method, bool as_json,
			   void (*human_fn)(sd_json_variant *))
{
	sd_bus *bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	sd_json_variant *json = NULL;
	int r;

	if ((r = open_bus(session, &bus)) < 0)
		return 1;
	r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
			       TB21J8_INTERFACE_NAME, method, &err, &reply, "");
	if (r < 0) {
		print_bus_error(&err, r);
		goto out;
	}
	r = bus_msg_to_json(reply, &json);
	if (r < 0) {
		fprintf(stderr, "error: failed to decode reply: %s\n", strerror(-r));
		goto out;
	}
	if (as_json) {
		sd_json_variant_dump(json, SD_JSON_FORMAT_PRETTY, stdout, NULL);
	} else {
		human_fn(json);
	}
out:
	sd_json_variant_unref(json);
	sd_bus_message_unref(reply);
	sd_bus_error_free(&err);
	sd_bus_unref(bus);
	return r < 0 ? 1 : 0;
}

static int cmd_policy_set(bool session, int argc, char **argv)
{
	sd_bus *bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *msg = NULL, *reply = NULL;
	int r;

	if (argc < 1) {
		fprintf(stderr, "error: expected at least one key=value token\n");
		return 2;
	}
	if ((r = open_bus(session, &bus)) < 0)
		return 1;
	r = sd_bus_message_new_method_call(bus, &msg, TB21J8_BUS_NAME,
					   TB21J8_OBJECT_PATH, TB21J8_INTERFACE_NAME,
					   "SetPolicy");
	if (r < 0)
		goto out;
	r = sd_bus_message_open_container(msg, 'a', "{sv}");
	if (r < 0)
		goto out;
	for (int i = 0; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		if (!eq || eq == argv[i] || eq[1] == '\0') {
			fprintf(stderr, "error: expected key=value, got '%s'\n", argv[i]);
			r = -EINVAL;
			goto out;
		}
		size_t klen = (size_t)(eq - argv[i]);
		char key[32];
		if (klen >= sizeof(key)) {
			fprintf(stderr, "error: unknown policy key '%s'\n", argv[i]);
			r = -EINVAL;
			goto out;
		}
		memcpy(key, argv[i], klen);
		key[klen] = '\0';
		const char *val = eq + 1;

		if (strcmp(key, "base") == 0) {
			r = sd_bus_message_append(msg, "{sv}", key, "s", val);
		} else {
			uint32_t u = 0;
			if (parse_u32_arg(val, &u) < 0) {
				fprintf(stderr, "error: %s requires an unsigned integer\n", key);
				r = -EINVAL;
				goto out;
			}
			r = sd_bus_message_append(msg, "{sv}", key, "u", u);
		}
		if (r < 0)
			goto out;
	}
	if ((r = sd_bus_message_close_container(msg)) < 0)
		goto out;

	r = sd_bus_call(bus, msg, 0, &err, &reply);
	if (r < 0)
		print_bus_error(&err, r);
out:
	sd_bus_message_unref(reply);
	sd_bus_message_unref(msg);
	sd_bus_error_free(&err);
	sd_bus_unref(bus);
	return r < 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
	bool session = false;
	int argi = 1;

	while (argi < argc) {
		if (strcmp(argv[argi], "--session") == 0) {
			session = true;
			argi++;
		} else if (strcmp(argv[argi], "--system") == 0) {
			session = false;
			argi++;
		} else if (strcmp(argv[argi], "-h") == 0 || strcmp(argv[argi], "--help") == 0) {
			usage();
			return 0;
		} else {
			break;
		}
	}

	if (argi >= argc) {
		usage();
		return 2;
	}

	const char *cmd = argv[argi++];
	int rem = argc - argi;
	char **args = argv + argi;

	if (strcmp(cmd, "restore") == 0)
		return cmd_restore_local(rem, args);

	if (strcmp(cmd, "status") == 0) {
		bool as_json = (rem >= 1 && strcmp(args[0], "--json") == 0);
		return cmd_dict_method(session, "GetStatus", as_json, print_status_human);
	}
	if (strcmp(cmd, "telemetry") == 0) {
		bool as_json = (rem >= 1 && strcmp(args[0], "--json") == 0);
		return cmd_dict_method(session, "GetTelemetry", as_json, print_telemetry_human);
	}

	if (strcmp(cmd, "config") == 0) {
		if (rem < 1) {
			usage();
			return 2;
		}
		if (strcmp(args[0], "validate") == 0) {
			char *buf = NULL;
			size_t len = 0;
			struct tb21j8_config cfg;
			struct tb21j8_err cerr = { 0 };
			if (rem != 2) {
				fprintf(stderr, "error: config validate requires <file>\n");
				return 2;
			}
			int r = read_entire_file(args[1], &buf, &len);
			if (r < 0) {
				fprintf(stderr, "error: %s: %s\n", args[1], strerror(-r));
				return 1;
			}
			r = tb21j8_parse_config_json(buf, len, &cfg, &cerr);
			free(buf);
			if (r < 0) {
				fprintf(stderr, "error: %s\n", cerr.msg);
				return 1;
			}
			printf("valid\n");
			return 0;
		}
		sd_bus *bus = NULL;
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		int r = 0;

		if (open_bus(session, &bus) < 0)
			return 1;
		if (strcmp(args[0], "show") == 0) {
			const char *json = NULL;
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "GetSavedConfiguration",
					       &err, &reply, "");
			if (r >= 0 && sd_bus_message_read(reply, "s", &json) >= 0 && json && *json)
				fputs(json, stdout);
		} else if (strcmp(args[0], "apply") == 0 || strcmp(args[0], "save") == 0) {
			char *buf = NULL;
			size_t len = 0;
			if (rem != 2) {
				fprintf(stderr, "error: config %s requires <file>\n", args[0]);
				sd_bus_unref(bus);
				return 2;
			}
			r = read_entire_file(args[1], &buf, &len);
			if (r < 0) {
				fprintf(stderr, "error: %s: %s\n", args[1], strerror(-r));
				sd_bus_unref(bus);
				return 1;
			}
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME,
					       strcmp(args[0], "apply") == 0 ? "ApplyConfiguration" : "SaveConfiguration",
					       &err, &reply, "s", buf);
			free(buf);
		} else if (strcmp(args[0], "clear") == 0) {
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "ClearConfiguration",
					       &err, &reply, "");
		} else if (strcmp(args[0], "restore") == 0) {
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "RestoreConfiguration",
					       &err, &reply, "");
		} else {
			fprintf(stderr, "error: unknown config subcommand '%s'\n", args[0]);
			sd_bus_unref(bus);
			return 2;
		}
		if (r < 0)
			print_bus_error(&err, r);
		sd_bus_message_unref(reply);
		sd_bus_error_free(&err);
		sd_bus_unref(bus);
		return r < 0 ? 1 : 0;
	}

	sd_bus *bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = -EINVAL;

	if (strcmp(cmd, "control") == 0) {
		int enabled = -1;
		if (rem != 1) {
			fprintf(stderr, "error: control requires <on|off>\n");
			return 2;
		}
		if (strcmp(args[0], "on") == 0 || strcmp(args[0], "1") == 0 ||
		    strcmp(args[0], "true") == 0)
			enabled = 1;
		else if (strcmp(args[0], "off") == 0 || strcmp(args[0], "0") == 0 ||
			 strcmp(args[0], "false") == 0)
			enabled = 0;
		else {
			fprintf(stderr, "error: expected on/off (or 1/0)\n");
			return 2;
		}
		if (open_bus(session, &bus) < 0)
			return 1;
		r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
				       TB21J8_INTERFACE_NAME, "SetControlEnabled",
				       &err, &reply, "b", enabled);
	} else if (strcmp(cmd, "policy") == 0) {
		if (rem == 1 && strcmp(args[0], "reconcile") == 0) {
			if (open_bus(session, &bus) < 0)
				return 1;
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "ReconcilePolicy",
					       &err, &reply, "");
		} else if (rem == 1 && strcmp(args[0], "recover") == 0) {
			if (open_bus(session, &bus) < 0)
				return 1;
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "RecoverPolicy",
					       &err, &reply, "");
		} else {
			return cmd_policy_set(session, rem, args);
		}
	} else if (strcmp(cmd, "fan") == 0) {
		if (rem < 1) {
			usage();
			return 2;
		}
		if (open_bus(session, &bus) < 0)
			return 1;
		if (strcmp(args[0], "auto") == 0 && rem == 1) {
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "SetFanAutomatic",
					       &err, &reply, "");
		} else if (strcmp(args[0], "curve") == 0 && rem == 1) {
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "SetFanCurveMode",
					       &err, &reply, "");
		} else if (strcmp(args[0], "set") == 0 && rem == 3) {
			uint32_t f1 = 0, f2 = 0;
			if (parse_u32_arg(args[1], &f1) < 0 || parse_u32_arg(args[2], &f2) < 0) {
				fprintf(stderr, "error: invalid RPM arguments\n");
				sd_bus_unref(bus);
				return 2;
			}
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "SetFanTargets",
					       &err, &reply, "uu", f1, f2);
		} else if (strcmp(args[0], "timed") == 0 && rem == 4) {
			uint32_t f1 = 0, f2 = 0, dur = 0;
			if (parse_u32_arg(args[1], &f1) < 0 ||
			    parse_u32_arg(args[2], &f2) < 0 ||
			    parse_u32_arg(args[3], &dur) < 0) {
				fprintf(stderr, "error: invalid timed fan arguments\n");
				sd_bus_unref(bus);
				return 2;
			}
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "SetFanTimed",
					       &err, &reply, "uuu", f1, f2, dur);
		} else {
			fprintf(stderr, "error: invalid fan subcommand\n");
			sd_bus_unref(bus);
			return 2;
		}
	} else if (strcmp(cmd, "profile") == 0 && rem == 1) {
		if (open_bus(session, &bus) < 0)
			return 1;
		r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
				       TB21J8_INTERFACE_NAME, "SetPlatformProfile",
				       &err, &reply, "s", args[0]);
	} else if (strcmp(cmd, "power") == 0) {
		if (open_bus(session, &bus) < 0)
			return 1;
		if (rem == 1 && strcmp(args[0], "reconcile") == 0) {
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "ReconcilePower",
					       &err, &reply, "");
		} else if (rem == 2) {
			uint32_t c1 = 0, c2 = 0;
			if (parse_u32_arg(args[0], &c1) < 0 || parse_u32_arg(args[1], &c2) < 0) {
				fprintf(stderr, "error: invalid power limit arguments\n");
				sd_bus_unref(bus);
				return 2;
			}
			r = sd_bus_call_method(bus, TB21J8_BUS_NAME, TB21J8_OBJECT_PATH,
					       TB21J8_INTERFACE_NAME, "SetPowerLimits",
					       &err, &reply, "uu", c1, c2);
		} else {
			fprintf(stderr, "error: invalid power arguments\n");
			sd_bus_unref(bus);
			return 2;
		}
	} else {
		usage();
		return 2;
	}

	if (r < 0)
		print_bus_error(&err, r);
	sd_bus_message_unref(reply);
	sd_bus_error_free(&err);
	sd_bus_unref(bus);
	return r < 0 ? 1 : 0;
}
