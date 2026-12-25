# SPDX-License-Identifier: MIT
"""Zero-dependency interactive terminal menu (`nullarc-ctl menu` / `tui`).

Pure Python 3 stdlib — no `curses`, no third-party packages. Every menu entry
is a thin orchestration layer over the exact same ``nullarc-ctl`` functions
(``preflight``, ``doctor``, ``setup``, ``oc-patch``, ``unpatch``, ``repatch``,
``diag``); it never duplicates install or patch logic.

Every mutating action ALWAYS runs its ``--dry-run`` preview first and requires
the operator to type the exact word ``APPLY`` before ``--apply`` executes.
"""

from __future__ import annotations

import os
import pathlib
import tempfile
from typing import Any, Callable, Sequence

from . import __version__
from . import common
from . import inspect_ops
from . import lifecycle_ops
from . import onboarding_ops

MENU_ITEMS: tuple[tuple[str, str], ...] = (
    ("1", "Check Compatibility (preflight)"),
    ("2", "System Health Check (doctor)"),
    ("3", "Guided Install / Upgrade (setup)"),
    ("4", "Patch OpenCore EFI (oc-patch)"),
    ("5", "Prepare for macOS Update (unpatch --park)"),
    ("6", "Restore After macOS Update (repatch)"),
    ("7", "Export Privacy-Scrubbed Bug Report (diag)"),
    ("8", "Quit"),
)


def _format_generic(report: dict[str, Any]) -> str:
    mode = "DRY-RUN (no mutations)" if report.get("dry_run") else "APPLIED"
    lines = [f"nullarc-ctl {report.get('command')} [{mode}]"]
    for key in ("backup_dir", "manifest_path", "release_dir", "applied", "has_btleadv"):
        if key in report:
            lines.append(f"  {key}: {report[key]}")
    items = report.get("snapshot_items")
    if isinstance(items, list):
        present = sum(1 for i in items if isinstance(i, dict) and i.get("present"))
        lines.append(f"  snapshot_items: {present}/{len(items)} present")
    parked = report.get("parked_kill_switches")
    if isinstance(parked, list) and parked:
        lines.append(f"  parked_kill_switches: {', '.join(parked)}")
    steps = report.get("steps")
    if isinstance(steps, list):
        for st in steps:
            if isinstance(st, dict):
                lines.append(f"  step {st.get('step')}: {st.get('status')}")
    for reminder in report.get("reminders", []) or []:
        lines.append(f"  - {reminder}")
    return "\n".join(lines)


def run_menu(
    runner: common.CommandRunner,
    *,
    input_fn: Callable[[str], str] | None = None,
    output_fn: Callable[[str], None] | None = None,
    color: bool | None = None,
    probes: dict[str, Any] | None = None,
    release_dir: str | None = None,
    efi_root: str | None = None,
    diag_dir: str | None = None,
    force_preflight: bool = False,
    rebuild_auxkc: bool = True,
) -> int:
    """Run the interactive numbered menu loop and return an exit code."""
    if input_fn is None:
        input_fn = lambda _prompt="": input()  # noqa: E731
    if output_fn is None:
        output_fn = print
    use_color = common.use_color() if color is None else bool(color)

    def ask(prompt: str) -> str:
        output_fn(prompt)
        try:
            return input_fn(prompt)
        except EOFError:
            return "8"

    def confirm_apply(action_label: str) -> bool:
        output_fn(
            f"Type APPLY to proceed with {action_label} (anything else cancels):"
        )
        try:
            answer = input_fn("")
        except EOFError:
            answer = ""
        if answer.strip() == "APPLY":
            return True
        output_fn("Cancelled — no changes were made.")
        return False

    def prompt_release_dir() -> str | None:
        if release_dir:
            ans = ask(f"Release directory [{release_dir}]: ").strip()
            return ans or release_dir
        ans = ask("Release directory (blank to auto-detect): ").strip()
        return ans or None

    def prompt_efi(required: bool) -> str | None:
        label = "EFI mount path (e.g. /Volumes/EFI): " if required else (
            "EFI mount path (optional, e.g. /Volumes/EFI; blank to skip): "
        )
        ans = ask(label).strip()
        if ans:
            return ans
        if required:
            output_fn("EFI mount path is required for this action.")
            return None
        return efi_root

    output_fn(f"NullArc Onboarding Menu (nullarc-ctl {__version__})")
    output_fn("=" * 62)

    while True:
        output_fn("")
        for key, label in MENU_ITEMS:
            output_fn(f"  {key}) {label}")
        choice = ask("Select [1-8]: ").strip()

        if choice == "8":
            output_fn("Bye.")
            return 0
        if choice not in {k for k, _ in MENU_ITEMS}:
            output_fn("Invalid selection. Enter 1-8.")
            continue

        try:
            if choice == "1":
                rep = onboarding_ops.run_preflight(
                    runner,
                    release_dir=release_dir,
                    efi_root=efi_root,
                    probes=probes,
                )
                output_fn(onboarding_ops.format_preflight_text(rep, color=use_color))

            elif choice == "2":
                rep = inspect_ops.run_doctor(runner)
                output_fn(inspect_ops.format_doctor_text(rep, color=use_color))

            elif choice == "3":
                chosen_rel = prompt_release_dir()
                chosen_efi = prompt_efi(required=False)
                try:
                    plan = onboarding_ops.run_setup(
                        runner,
                        release_dir=chosen_rel,
                        efi_root=chosen_efi,
                        dry_run=True,
                        probes=probes,
                        force_preflight=force_preflight,
                        rebuild_auxkc=rebuild_auxkc,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(onboarding_ops.format_setup_text(plan, color=use_color))
                if not confirm_apply("setup"):
                    continue
                try:
                    applied = onboarding_ops.run_setup(
                        runner,
                        release_dir=chosen_rel,
                        efi_root=chosen_efi,
                        dry_run=False,
                        probes=probes,
                        force_preflight=force_preflight,
                        rebuild_auxkc=rebuild_auxkc,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(onboarding_ops.format_setup_text(applied, color=use_color))

            elif choice == "4":
                chosen_efi = prompt_efi(required=True)
                if not chosen_efi:
                    continue
                chosen_rel = prompt_release_dir()
                try:
                    plan = onboarding_ops.run_oc_patch(
                        runner,
                        efi_root=chosen_efi,
                        release_dir=chosen_rel,
                        dry_run=True,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(onboarding_ops.format_oc_patch_text(plan, color=use_color))
                if not confirm_apply("oc-patch"):
                    continue
                try:
                    applied = onboarding_ops.run_oc_patch(
                        runner,
                        efi_root=chosen_efi,
                        release_dir=chosen_rel,
                        dry_run=False,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(onboarding_ops.format_oc_patch_text(applied, color=use_color))

            elif choice == "5":
                default_bak = runner.path("/private/var/db/nullarc-ctl/pre-ota")
                ans = ask(f"Backup directory [{default_bak}]: ").strip()
                bak = ans or default_bak
                try:
                    plan = lifecycle_ops.run_unpatch(
                        runner, backup_dir=bak, park_kill_switches=True, dry_run=True
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(_format_generic(plan))
                if not confirm_apply("unpatch --park"):
                    continue
                try:
                    applied = lifecycle_ops.run_unpatch(
                        runner, backup_dir=bak, park_kill_switches=True, dry_run=False
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(_format_generic(applied))

            elif choice == "6":
                chosen_rel = prompt_release_dir()
                if not chosen_rel:
                    output_fn("Release directory is required for repatch.")
                    continue
                try:
                    plan = lifecycle_ops.run_repatch(
                        runner,
                        release_dir=chosen_rel,
                        rebuild_auxkc=rebuild_auxkc,
                        dry_run=True,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(_format_generic(plan))
                if not confirm_apply("repatch"):
                    continue
                try:
                    applied = lifecycle_ops.run_repatch(
                        runner,
                        release_dir=chosen_rel,
                        rebuild_auxkc=rebuild_auxkc,
                        dry_run=False,
                    )
                except (common.OpsError, OSError, ValueError) as exc:
                    output_fn(f"ERROR: {exc}")
                    continue
                output_fn(_format_generic(applied))

            elif choice == "7":
                out_dir = diag_dir or tempfile.gettempdir()
                os.makedirs(out_dir, exist_ok=True)
                stamp = (
                    common.utc_now_iso()
                    .replace("-", "")
                    .replace(":", "")
                    .replace("+0000", "Z")
                )
                out_path = os.path.join(out_dir, f"nullarc-diag-{stamp}.md")
                rep = inspect_ops.run_diag(runner, out_path=out_path, fmt="markdown")
                output_fn(
                    f"Saved privacy-scrubbed diagnostic report to {out_path} ({rep['bytes']} bytes)"
                )

        except (common.OpsError, OSError, ValueError) as exc:
            output_fn(f"ERROR: {exc}")
            continue
        except KeyboardInterrupt:
            output_fn("")
            output_fn("Interrupted — returning to menu.")
            continue


def scripted_input_fn(lines: Sequence[str]) -> Callable[[str], str]:
    """Return an ``input_fn`` that feeds pre-scripted answers (offline testing)."""
    iterator = iter(lines)

    def _read(_prompt: str = "") -> str:
        try:
            return next(iterator)
        except StopIteration as exc:
            raise EOFError from exc

    return _read
