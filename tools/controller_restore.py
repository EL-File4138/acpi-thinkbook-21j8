"""Opt-in desired-state restoration; never load modules or reconcile ownership."""

import argparse
import contextlib
import errno
import json
import os
import stat
import time
from pathlib import Path

import controller_config as config

DEFAULT_CONFIGURATION = Path("/etc/thinkbook-21j8/controller.json")
DEFAULT_WAIT_SECONDS = 15.0
MAX_WAIT_SECONDS = 60.0
POLL_INTERVAL_SECONDS = 0.1


def trusted_configuration(path):
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o022:
            raise ValueError(
                "restoration requires a root-owned non-writable configuration"
            )
        with os.fdopen(descriptor, "rb", closefd=False) as stream:
            data = stream.read(config.MAX_BYTES + 1)
        if len(data) > config.MAX_BYTES:
            raise ValueError("configuration too large")
        try:
            return config.validate(
                json.loads(data, object_pairs_hook=config.unique_pairs)
            )
        except RecursionError as error:
            raise ValueError("configuration nesting too deep") from error
    finally:
        os.close(descriptor)


def _is_ready(transport):
    try:
        transport.read("fan_control_enabled")
    except OSError as error:
        if error.errno in (errno.ENOENT, errno.EBUSY):
            return False
        raise
    try:
        transport.read("temp1_input")
    except OSError as error:
        if error.errno == errno.EBUSY:
            return False
    return True


@contextlib.contextmanager
def controller(
    root=Path("/sys/class/hwmon"),
    wait_seconds=0.0,
    poll_interval=POLL_INTERVAL_SECONDS,
):
    # Retain authenticated directory identities from discovery through application.
    # Never choose the first of multiple controllers or retry a disappearing device.
    if not (0 <= wait_seconds <= MAX_WAIT_SECONDS):
        raise ValueError(f"wait_seconds must be 0..{MAX_WAIT_SECONDS:g}")
    deadline = time.monotonic() + wait_seconds
    while True:
        with contextlib.ExitStack() as stack:
            matches = []
            for path in sorted(root.glob("hwmon*")):
                try:
                    transport = stack.enter_context(config.Sysfs(path))
                    if transport.read("name").strip() == "thinkbook_21j8":
                        matches.append(transport)
                except (OSError, ValueError):
                    continue
            if len(matches) > 1:
                raise ValueError("exactly one ready production controller is required")
            if len(matches) == 1 and _is_ready(matches[0]):
                yield matches[0]
                return
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError("exactly one ready production controller is required")
        time.sleep(min(poll_interval, remaining))


def restore(path=DEFAULT_CONFIGURATION, wait_seconds=DEFAULT_WAIT_SECONDS):
    desired = trusted_configuration(path)
    with config.machine_lock(), controller(wait_seconds=wait_seconds) as transport:
        config.apply(desired, transport)
    return desired["mode"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configuration", type=Path, default=DEFAULT_CONFIGURATION)
    parser.add_argument(
        "--wait-seconds",
        type=float,
        default=DEFAULT_WAIT_SECONDS,
        help="bounded seconds to wait for deferred hwmon readiness (0..60)",
    )
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("root execution required")
    try:
        mode = restore(args.configuration, wait_seconds=args.wait_seconds)
    except (OSError, ValueError, config.ApplicationError) as error:
        parser.exit(1, f"desired-state restoration failed: {error}\n")
    print(f"desired-state restoration completed: {mode}")


if __name__ == "__main__":
    main()
