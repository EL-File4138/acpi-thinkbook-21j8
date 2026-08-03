#!/usr/bin/env python3
"""ThinkBook 21J8 schema-4 validation harness — CLI entry point.

Supports `uv run tools/validation_harness.py <command>` and
`uv run -m tools.validation_harness <command>`.

Heavy logic in `validation_core.py`.
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

# support both `python tools/validation_harness.py` and `python -m tools.validation_harness`
try:
    from tools.validation_core import (
        STAGE_ORDER,
        _do_authorize_full,
        _do_dry_run,
        _do_init,
        _do_init_late_development,
        _do_init_stage08_waived,
        _do_install_resume_service,
        _do_plan,
        _do_remove_resume_service,
        _do_status,
        _execute_resume,
        _handle_checkpoint,
    )
except ImportError:
    # fallback: running as script
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
    from tools.validation_core import (  # type: ignore[no-redef]
        STAGE_ORDER,
        _do_authorize_full,
        _do_dry_run,
        _do_init,
        _do_init_late_development,
        _do_init_stage08_waived,
        _do_install_resume_service,
        _do_plan,
        _do_remove_resume_service,
        _do_status,
        _execute_resume,
        _handle_checkpoint,
    )


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="ThinkBook 21J8 validation — schema 4")
    sub = p.add_subparsers(dest="command", required=True)
    sub.add_parser("plan")
    pi = sub.add_parser("init")
    pi.add_argument("run_dir", type=Path)
    pil = sub.add_parser("init-late-development")
    pil.add_argument("run_dir", type=Path)
    piw = sub.add_parser("init-stage08-waived")
    piw.add_argument("run_dir", type=Path)
    ps = sub.add_parser("status")
    ps.add_argument("run_dir", type=Path)
    pd = sub.add_parser("dry-run")
    pd.add_argument("run_dir", type=Path, nargs="?")
    pd.add_argument("--through", choices=STAGE_ORDER)
    pa = sub.add_parser("authorize-full")
    pa.add_argument("run_dir", type=Path)
    pr = sub.add_parser("resume")
    pr.add_argument("run_dir", type=Path)
    pr.add_argument("--noninteractive", action="store_true")
    pc = sub.add_parser("checkpoint")
    pc.add_argument("run_dir", type=Path)
    pc.add_argument(
        "token", choices=("ac-disconnected", "ac-reconnected", "s5-powered-on")
    )
    pi2 = sub.add_parser("install-resume-service")
    pi2.add_argument("run_dir", type=Path)
    pr2 = sub.add_parser("remove-resume-service")
    pr2.add_argument("run_dir", type=Path, nargs="?")
    return p


def main() -> int:
    os.umask(0o077)
    args = build_parser().parse_args()
    try:
        if args.command == "plan":
            _do_plan()
        elif args.command == "init":
            _do_init(args.run_dir)
        elif args.command == "init-late-development":
            _do_init_late_development(args.run_dir)
        elif args.command == "init-stage08-waived":
            _do_init_stage08_waived(args.run_dir)
        elif args.command == "status":
            _do_status(args.run_dir)
        elif args.command == "dry-run":
            _do_dry_run(getattr(args, "run_dir", None), getattr(args, "through", None))
        elif args.command == "authorize-full":
            _do_authorize_full(args.run_dir)
        elif args.command == "resume":
            _execute_resume(args.run_dir, args.noninteractive)
        elif args.command == "checkpoint":
            _handle_checkpoint(args.run_dir, args.token)
        elif args.command == "install-resume-service":
            _do_install_resume_service(args.run_dir)
        elif args.command == "remove-resume-service":
            _do_remove_resume_service(getattr(args, "run_dir", None))
        else:
            raise RuntimeError(f"unknown: {args.command}")
    except (
        OSError,
        RuntimeError,
        ValueError,
        StopIteration,
        KeyboardInterrupt,
    ) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
