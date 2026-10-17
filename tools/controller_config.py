"""Versioned desired configuration; never replay captured firmware state.

No command runs by default. Application is explicit, staged, and not atomic
across policy and fan transports. Kernel supervision owns an activated session.
"""

import argparse
import contextlib
import fcntl
import json
import os
import re
import stat
import tempfile
from pathlib import Path

MAX_BYTES = 65536
PROFILES = {"low-power", "quiet", "balanced", "balanced-performance", "performance"}
FLAGS = {"vstp", "vapm", "vaqm", "viep", "vibs", "gaming"}
LOCK = Path("/run/lock/thinkbook-validation.lock")


def integer(value, minimum, maximum):
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f"expected integer {minimum}..{maximum}")
    return value


def object_keys(value, required, allowed):
    if not isinstance(value, dict) or not required <= value.keys() <= allowed:
        raise ValueError("missing or unexpected configuration keys")


def validate(config):
    object_keys(
        config,
        {"schema", "mode"},
        {"schema", "mode", "targets", "curves", "policy", "power", "duration_seconds"},
    )
    integer(config["schema"], 1, 1)
    mode = config["mode"]
    if not isinstance(mode, str) or mode not in {"automatic", "manual", "curve"}:
        raise ValueError("unknown mode")
    if "duration_seconds" in config:
        if mode != "manual":
            raise ValueError("duration only belongs to manual mode")
        integer(config["duration_seconds"], 1, 86400)
    policy = config.get("policy", {})
    object_keys(policy, set(), FLAGS | {"base", "intelligent", "sube"})
    for key, value in policy.items():
        if key == "base":
            if not isinstance(value, str) or value not in PROFILES:
                raise ValueError("unknown profile")
        else:
            integer(value, 0, 2 if key == "intelligent" else 1)
    if "base" in policy and "vaqm" in policy:
        raise ValueError("base owns quiet state")
    if policy.get("intelligent", 0) and (
        policy.get("base") == "quiet"
        or policy.get("vaqm") == 1
        or policy.get("vapm") == 1
    ):
        raise ValueError("intelligent mode conflicts with quiet/VAPM")
    if (
        policy.get("base") in {"balanced-performance", "performance"}
        and "sube" in policy
        and policy["sube"] != int(policy["base"] == "performance")
    ):
        raise ValueError("SUBE contradicts requested profile")
    if mode == "manual":
        targets = config.get("targets")
        if not isinstance(targets, list) or len(targets) != 2:
            raise ValueError("manual mode requires two targets")
        for target in targets:
            integer(target, 0, 4600)
    elif "targets" in config:
        raise ValueError("targets only belong to manual mode")
    if mode == "curve":
        curves = config.get("curves")
        if not isinstance(curves, list) or len(curves) != 2:
            raise ValueError("curve mode requires two curves")
        for curve in curves:
            fields = {"source", "hysteresis_mc", "rise_ms", "fall_ms", "points"}
            object_keys(curve, fields, fields)
            integer(curve["source"], 1, 7)
            integer(curve["hysteresis_mc"], 0, 20000)
            integer(curve["rise_ms"], 0, 60000)
            integer(curve["fall_ms"], 0, 60000)
            points = curve["points"]
            if not isinstance(points, list) or not 1 <= len(points) <= 16:
                raise ValueError("expected 1..16 curve points")
            previous_t, previous_rpm = -1, 0
            for point in points:
                if not isinstance(point, list) or len(point) != 2:
                    raise ValueError("point must be [millidegrees, RPM]")
                temperature = integer(point[0], 0, 150000)
                rpm = integer(point[1], 0, 4600)
                if temperature <= previous_t or rpm < previous_rpm:
                    raise ValueError(
                        "curve temperatures must rise and targets must not fall"
                    )
                previous_t, previous_rpm = temperature, rpm
    elif "curves" in config:
        raise ValueError("curves only belong to curve mode")
    if "power" in config:
        power = config["power"]
        object_keys(power, {"limits"}, {"limits"})
        if not isinstance(power["limits"], list) or len(power["limits"]) != 2:
            raise ValueError("power requires two transport limits")
        for value in power["limits"]:
            integer(value, 0, 4095)
    # Return a detached JSON-only tree: callers cannot change the validated plan.
    return json.loads(json.dumps(config, allow_nan=False))


def unique_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def load(path):
    with Path(path).open("rb") as stream:
        data = stream.read(MAX_BYTES + 1)
    if len(data) > MAX_BYTES:
        raise ValueError("configuration too large")
    try:
        return validate(json.loads(data, object_pairs_hook=unique_pairs))
    except RecursionError as error:
        raise ValueError("configuration nesting too deep") from error


def save(path, config):
    encoded = (json.dumps(validate(config), sort_keys=True, indent=2) + "\n").encode()
    if len(encoded) > MAX_BYTES:
        raise ValueError("configuration too large")
    path = Path(path)
    if path.is_symlink():
        raise ValueError("configuration destination must not be a symlink")
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            dir=path.parent, prefix=".thinkbook-", delete=False
        ) as stream:
            temporary = Path(stream.name)
            stream.write(encoded)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        temporary = None
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def curve_text(curve):
    fields = [curve[key] for key in ("source", "hysteresis_mc", "rise_ms", "fall_ms")]
    return (
        " ".join(map(str, fields))
        + " "
        + " ".join(f"{temperature}:{rpm}" for temperature, rpm in curve["points"])
    )


def plan(config):
    config = validate(config)
    steps = [("fan_control", "automatic")]
    policy = config.get("policy", {})
    if policy:
        steps.append(
            (
                "policy_request",
                " ".join(f"{key}={policy[key]}" for key in sorted(policy)),
            )
        )
    if "power" in config:
        steps.append(("power_request", " ".join(map(str, config["power"]["limits"]))))
    if config["mode"] == "manual":
        steps.append(("fan_targets", " ".join(map(str, config["targets"]))))
        if "duration_seconds" in config:
            steps.append(("fan_control", f"timed {config['duration_seconds']}"))
    elif config["mode"] == "curve":
        steps.append(("fan_curves", " | ".join(map(curve_text, config["curves"]))))
        steps.append(("fan_control", "curve"))
    return steps


class ApplicationError(RuntimeError):
    def __init__(self, stage, cause, recovery=None):
        self.stage, self.cause, self.recovery = stage, cause, recovery
        super().__init__(
            f"{stage}: {cause}; fan recovery: {recovery or 'not required'}"
        )


def apply(config, transport):
    config = validate(config)
    steps = plan(config)
    if transport.read("name").strip() != "thinkbook_21j8":
        raise ValueError("not the production controller")
    if (
        config["mode"] != "automatic" or config.get("policy") or "power" in config
    ) and transport.read("fan_control_enabled").strip() != "1":
        raise ValueError("development control is disabled")
    if config.get("policy") and transport.read("policy_dirty").strip() != "0":
        raise ValueError("policy ownership is dirty; explicit reconciliation required")
    if "power" in config:
        if transport.read("power_control_qualified").strip() != "1":
            raise ValueError("writable power range is not qualified")
        if transport.read("power_dirty").strip() != "0":
            raise ValueError(
                "power ownership is dirty; explicit reconciliation required"
            )
    for attribute, value in steps:
        try:
            transport.write(attribute, value + "\n")
        except OSError as error:
            # An activation may have partially applied. Never replay policy or
            # retry uncertain setters; only ask the kernel for global fan reset.
            recovery = None
            if attribute == "fan_control" and value == "automatic":
                recovery = "automatic reset failed; firmware state uncertain"
            if attribute == "fan_targets" or (
                attribute == "fan_control"
                and (value == "curve" or value.startswith("timed "))
            ):
                try:
                    transport.write("fan_control", "automatic\n")
                    recovery = "acknowledged automatic"
                except OSError as reset_error:
                    recovery = f"failed: {reset_error}"
            raise ApplicationError(attribute, error, recovery) from error


def open_sysfs_root(root):
    root = Path(root).resolve(strict=True)
    if (
        not root.is_relative_to("/sys/devices")
        or root.parent.name != "hwmon"
        or re.fullmatch(r"hwmon[0-9]+", root.name) is None
    ):
        raise ValueError("expected a production hwmon directory in /sys/devices")
    descriptor = os.open(
        root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW
    )
    try:
        info = os.fstat(descriptor)
        device = f"{os.major(info.st_dev)}:{os.minor(info.st_dev)}"
        with Path("/proc/self/mountinfo").open() as stream:
            genuine = any(
                line.split(" - ", 1)[0].split()[2] == device
                and line.split(" - ", 1)[1].split()[0] == "sysfs"
                for line in stream
            )
        if info.st_uid != 0 or not genuine:
            raise ValueError("hwmon must reside on the root-owned sysfs filesystem")
        return descriptor
    except BaseException:
        os.close(descriptor)
        raise


class Sysfs:
    def __init__(self, root):
        self.descriptor = open_sysfs_root(root)
        self.device = os.fstat(self.descriptor).st_dev

    def __enter__(self):
        return self

    def __exit__(self, *_):
        os.close(self.descriptor)

    @contextlib.contextmanager
    def attribute(self, name, flags):
        if "/" in name or name in {"", ".", ".."}:
            raise ValueError("invalid attribute name")
        descriptor = os.open(
            name, flags | os.O_CLOEXEC | os.O_NOFOLLOW, dir_fd=self.descriptor
        )
        try:
            info = os.fstat(descriptor)
            if not stat.S_ISREG(info.st_mode) or info.st_dev != self.device:
                raise ValueError("attribute is not on the retained sysfs filesystem")
            yield descriptor
        finally:
            os.close(descriptor)

    def read(self, attribute):
        with self.attribute(attribute, os.O_RDONLY) as descriptor:
            value = os.read(descriptor, 8193)
            if len(value) > 8192:
                raise ValueError("oversized sysfs attribute")
            return value.decode("ascii")

    def write(self, attribute, value):
        # Never create/truncate/follow a supplied path. Keep the directory identity
        # across stages and issue one write for the complete kernel transaction.
        encoded = value.encode("ascii")
        with self.attribute(attribute, os.O_WRONLY) as descriptor:
            if os.write(descriptor, encoded) != len(encoded):
                raise OSError("short sysfs write")


@contextlib.contextmanager
def machine_lock():
    descriptor = os.open(
        LOCK, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600
    )
    try:
        info = os.fstat(descriptor)
        if (
            not stat.S_ISREG(info.st_mode)
            or info.st_uid != 0
            or stat.S_IMODE(info.st_mode) != 0o600
        ):
            raise ValueError("machine lock must be a root-owned regular 0600 file")
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield
    finally:
        os.close(descriptor)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("validate", "save", "plan", "apply"))
    parser.add_argument("configuration", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--hwmon", type=Path)
    args = parser.parse_args()
    try:
        config = load(args.configuration)
        if args.command == "save":
            if args.output is None:
                parser.error("save requires --output")
            save(args.output, config)
        elif args.command == "plan":
            print(json.dumps(plan(config)))
        elif args.command == "apply":
            if args.hwmon is None or os.geteuid() != 0:
                parser.error("apply requires root and --hwmon")
            with machine_lock(), Sysfs(args.hwmon) as transport:
                apply(config, transport)
    except (OSError, ValueError, ApplicationError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
