#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DAEMON="${SCRIPT_DIR}/thinkbook-21j8d"
CLI="${SCRIPT_DIR}/thinkbookctl"

TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/tb21j8-dbus-e2e.XXXXXX")"
DAEMON_PID=""
BUS_PID=""

cleanup() {
	if [ -n "${DAEMON_PID}" ]; then
		kill "${DAEMON_PID}" 2>/dev/null || true
		wait "${DAEMON_PID}" 2>/dev/null || true
	fi
	if [ -n "${BUS_PID}" ]; then
		kill "${BUS_PID}" 2>/dev/null || true
		wait "${BUS_PID}" 2>/dev/null || true
	fi
	rm -rf "${TMPDIR}"
}
trap cleanup EXIT

HWMON_ROOT="${TMPDIR}/hwmon"
HWMON0="${HWMON_ROOT}/hwmon0"
ACPI_ROOT="${TMPDIR}/acpi"
CONFIG_PATH="${TMPDIR}/controller.json"
LOCK_PATH="${TMPDIR}/controller.lock"

mkdir -p "${HWMON0}" "${ACPI_ROOT}"

printf 'thinkbook_21j8\n' >"${HWMON0}/name"
printf '1\n' >"${HWMON0}/fan_control_enabled"
printf 'automatic\n' >"${HWMON0}/fan_control"
printf '2100\n' >"${HWMON0}/fan1_input"
printf '2200\n' >"${HWMON0}/fan2_input"
printf '0\n' >"${HWMON0}/fan1_target"
printf '0\n' >"${HWMON0}/fan2_target"
printf '0 0\n' >"${HWMON0}/fan_targets"
printf -- '-1\n' >"${HWMON0}/fan1_applied"
printf -- '-1\n' >"${HWMON0}/fan2_applied"
printf '0\n' >"${HWMON0}/fan_session_remaining_ms"
printf '0\n' >"${HWMON0}/fan_safety_override"
printf '0\n' >"${HWMON0}/fan_possibly_manual"
printf '0\n' >"${HWMON0}/fan_curve_generation"
printf '1 0 0 0\n' >"${HWMON0}/fan1_curve"
printf '2 0 0 0\n' >"${HWMON0}/fan2_curve"
printf '' >"${HWMON0}/fan_curves"
printf '0\n' >"${HWMON0}/fan_last_error"
printf '0\n' >"${HWMON0}/fan_recovery_error"
for i in 1 2 3 4 5 6 7; do
	printf '%d\n' "$((40000 + i * 1000))" >"${HWMON0}/temp${i}_input"
done
printf '1\n' >"${HWMON0}/policy_fcmo"
printf '0\n' >"${HWMON0}/policy_sube"
printf '1\n' >"${HWMON0}/policy_function"
printf '15\n' >"${HWMON0}/policy_mode"
printf '1040\n' >"${HWMON0}/policy_flags"
printf '0\n' >"${HWMON0}/policy_gaming"
printf '0\n' >"${HWMON0}/policy_smyh"
printf '0\n' >"${HWMON0}/policy_smmc"
printf '0\n' >"${HWMON0}/policy_saim"
printf '0\n' >"${HWMON0}/policy_dirty"
printf '0\n' >"${HWMON0}/policy_operation_error"
printf '0\n' >"${HWMON0}/policy_recovery_error"
printf '' >"${HWMON0}/policy_request"
printf '' >"${HWMON0}/policy_reconcile"
printf '1\n' >"${HWMON0}/power_control_qualified"
printf '95\n' >"${HWMON0}/power1_transport"
printf '115\n' >"${HWMON0}/power2_transport"
printf '0\n' >"${HWMON0}/power_owned"
printf '0\n' >"${HWMON0}/power_dirty"
printf '0\n' >"${HWMON0}/power_operation_error"
printf '0\n' >"${HWMON0}/power_observation_error"
printf '' >"${HWMON0}/power_request"
printf '' >"${HWMON0}/power_reconcile"

printf 'performance\n' >"${ACPI_ROOT}/platform_profile"
printf 'low-power quiet balanced balanced-performance performance\n' >"${ACPI_ROOT}/platform_profile_choices"

# Start isolated private session bus
BUS_ADDR_FILE="${TMPDIR}/bus.addr"
BUS_PID_FILE="${TMPDIR}/bus.pid"
dbus-daemon --session --fork --nopidfile \
	--print-address=3 --print-pid=4 \
	3>"${BUS_ADDR_FILE}" 4>"${BUS_PID_FILE}"
export DBUS_SESSION_BUS_ADDRESS
DBUS_SESSION_BUS_ADDRESS="$(cat "${BUS_ADDR_FILE}")"
BUS_PID="$(cat "${BUS_PID_FILE}")"

# Start daemon
"${DAEMON}" --session --no-polkit --allow-fake-sysfs \
	--hwmon-root "${HWMON_ROOT}" \
	--acpi-root "${ACPI_ROOT}" \
	--config "${CONFIG_PATH}" \
	--lock "${LOCK_PATH}" \
	--poll-ms 200 \
	>"${TMPDIR}/daemon.log" 2>&1 &
DAEMON_PID="$!"

# Wait for bus name
for _ in $(seq 1 50); do
	if busctl --user list --no-legend | grep -q "io.github.el_file4138.ThinkBook21J8"; then
		break
	fi
	sleep 0.05
done

# 1. Introspection + read-only properties + status/telemetry
busctl --user introspect io.github.el_file4138.ThinkBook21J8 \
	/io/github/el_file4138/ThinkBook21J8 \
	io.github.el_file4138.ThinkBook21J8.Controller1 >/dev/null

STATUS_JSON="$("${CLI}" --session status --json)"
grep -q '"control_enabled" : true' <<<"${STATUS_JSON}"
grep -q '"platform_profile" : "performance"' <<<"${STATUS_JSON}"

TEL_OUT="$("${CLI}" --session telemetry)"
grep -q 'Fans: 2100 RPM, 2200 RPM' <<<"${TEL_OUT}"

# 1b. Runtime control_enabled toggle
"${CLI}" --session control off
[ "$(cat "${HWMON0}/fan_control_enabled")" = "0" ]
"${CLI}" --session control on
[ "$(cat "${HWMON0}/fan_control_enabled")" = "1" ]

# 2. Fan manual + timed + auto
"${CLI}" --session fan set 3200 3400
[ "$(cat "${HWMON0}/fan_targets")" = "3200 3400" ]

"${CLI}" --session fan timed 3000 3100 45
[ "$(cat "${HWMON0}/fan_targets")" = "3000 3100" ]
[ "$(cat "${HWMON0}/fan_control")" = "timed 45" ]

"${CLI}" --session fan auto
[ "$(cat "${HWMON0}/fan_control")" = "automatic" ]

# 3. Profile & policy
"${CLI}" --session profile balanced
[ "$(cat "${HWMON0}/policy_request")" = "base=balanced" ]

"${CLI}" --session policy base=performance gaming=1
[ "$(cat "${HWMON0}/policy_request")" = "base=performance gaming=1" ]

"${CLI}" --session policy reconcile
[ "$(cat "${HWMON0}/policy_reconcile")" = "adopt" ]

"${CLI}" --session policy recover
[ "$(cat "${HWMON0}/policy_request")" = "recover=1" ]

# 4. Power limits + invalid rejection
"${CLI}" --session power 70 90
[ "$(cat "${HWMON0}/power_request")" = "70 90" ]

if "${CLI}" --session power 90 80 >/dev/null 2>&1; then
	echo "expected CPL1 > CPL2 failure" >&2
	exit 1
fi

"${CLI}" --session power reconcile
[ "$(cat "${HWMON0}/power_reconcile")" = "adopt" ]

# 5. SetFanCurves via busctl (tests full a{sv}a{sv}b decoding)
busctl --user call \
	io.github.el_file4138.ThinkBook21J8 \
	/io/github/el_file4138/ThinkBook21J8 \
	io.github.el_file4138.ThinkBook21J8.Controller1 \
	SetFanCurves 'a{sv}a{sv}b' \
	5 source u 1 hysteresis_mc u 3000 rise_ms u 1000 fall_ms u 2000 points 'a(iu)' 2 45000 1800 80000 4200 \
	5 source u 2 hysteresis_mc u 3000 rise_ms u 1000 fall_ms u 2000 points 'a(iu)' 2 45000 1800 80000 4200 \
	true
[ "$(cat "${HWMON0}/fan_curves")" = "1 3000 1000 2000 45000:1800 80000:4200 | 2 3000 1000 2000 45000:1800 80000:4200" ]
[ "$(cat "${HWMON0}/fan_control")" = "curve" ]

# 6. Config save, show, validate, restore (both D-Bus and local restore), clear
cat >"${TMPDIR}/sample.json" <<'EOF'
{
  "schema": 1,
  "mode": "curve",
  "curves": [
    {"source": 1, "hysteresis_mc": 3000, "rise_ms": 1000, "fall_ms": 2000, "points": [[50000, 2000], [80000, 4200]]},
    {"source": 2, "hysteresis_mc": 3000, "rise_ms": 1000, "fall_ms": 2000, "points": [[50000, 2000], [80000, 4200]]}
  ],
  "policy": {"base": "balanced"},
  "power": {"limits": [65, 85]}
}
EOF
"${CLI}" config validate "${TMPDIR}/sample.json" | grep -q '^valid$'
"${CLI}" --session config save "${TMPDIR}/sample.json"
"${CLI}" --session config show | grep -q '"balanced"'
"${CLI}" --session config restore
[ "$(cat "${HWMON0}/power_request")" = "65 85" ]

# Local boot/resume restore path (used by systemd service without D-Bus)
printf '' >"${HWMON0}/power_request"
"${CLI}" restore --allow-fake-sysfs --config "${CONFIG_PATH}" --hwmon-root "${HWMON_ROOT}" --lock "${LOCK_PATH}" --wait-seconds 1
[ "$(cat "${HWMON0}/power_request")" = "65 85" ]

"${CLI}" --session config clear
[ -z "$("${CLI}" --session config show)" ]

echo "test_dbus_e2e: ok"
