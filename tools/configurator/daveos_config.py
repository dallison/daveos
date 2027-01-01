#!/usr/bin/env python3
"""DaveOS Build Configurator — Fido/actmon-style curses TUI (macOS & Linux) + CLI."""

from __future__ import annotations

import argparse
import curses
import sys
from pathlib import Path
from typing import Dict, List

sys.path.insert(0, str(Path(__file__).resolve().parent))
from schema import (  # noqa: E402
    CATEGORIES,
    CHOICE_KEYS,
    OPTION_BY_KEY,
    OPTIONS,
    PROFILES,
    all_profiles,
    default_config_path,
    delete_custom_profile,
    detect_profile,
    load_config,
    apply_profile_values,
    resolve_dependencies,
    resolve_safety,
    save_config,
    save_custom_profile,
)


def kernel_mode(values: Dict[str, bool]) -> str:
    return "Microkernel" if values["kernel_services"] else "Monolithic"


def run_cli(args: argparse.Namespace) -> int:
    cfg_path = Path(args.config) if args.config else default_config_path()
    profiles = all_profiles()

    if args.list_profiles:
        for name, (desc, preset) in profiles.items():
            enabled = sum(1 for v in preset.values() if v)
            tag = "" if name in PROFILES else " [custom]"
            print(f"{name:14s} ({enabled:2d}/{len(preset)} enabled){tag}  {desc}")
        return 0

    if args.delete_profile:
        try:
            deleted = delete_custom_profile(args.delete_profile)
        except ValueError as exc:
            print(str(exc), file=sys.stderr)
            return 2
        if deleted:
            print(f"Deleted custom profile '{args.delete_profile}'")
            return 0
        print(f"Custom profile '{args.delete_profile}' not found", file=sys.stderr)
        return 2

    profile, values = load_config(cfg_path)
    changed = False

    if args.profile:
        if args.profile not in profiles:
            print(f"Unknown profile '{args.profile}'. Available: {', '.join(profiles)}", file=sys.stderr)
            return 2
        values = apply_profile_values(profiles[args.profile][1], values)
        profile = args.profile
        changed = True

    if args.kernel_mode:
        values["kernel_services"] = args.kernel_mode == "microkernel"
        changed = True

    for key in args.enable or []:
        if key not in OPTION_BY_KEY:
            print(f"Unknown option '{key}'", file=sys.stderr)
            return 2
        if values.get("kernel_safety", False) and key in (
            "kmod_demo",
            "pkg_chromium",
            "pkg_wasm",
            "kernel_wifi",
        ):
            print(
                f"Safety overlay refuses {key}: it needs RWX mappings, "
                "a loadable .ko, or unsheltered DMA",
                file=sys.stderr,
            )
            return 2
        values[key] = True
        changed = True

    for key in args.disable or []:
        if key not in OPTION_BY_KEY:
            print(f"Unknown option '{key}'", file=sys.stderr)
            return 2
        values[key] = False
        changed = True

    if changed:
        added = resolve_dependencies(values)
        if added:
            print(f"Auto-enabled dependencies: {', '.join(added)}")
        dropped = resolve_safety(values)
        if dropped:
            print(f"Safety overlay disabled incompatible options: {', '.join(dropped)}")

    if args.save_profile:
        try:
            out = save_custom_profile(args.save_profile, values, args.description or "")
        except ValueError as exc:
            print(str(exc), file=sys.stderr)
            return 2
        profile = args.save_profile
        print(f"Saved custom profile '{args.save_profile}' -> {out}")
        if changed:
            save_config(values, profile, cfg_path)
            enabled = sum(1 for v in values.values() if v)
            print(f"Wrote {cfg_path} (profile={profile}, {enabled}/{len(values)} enabled)")
        return 0

    if changed:
        profile = detect_profile(values)
        save_config(values, profile, cfg_path)
        enabled = sum(1 for v in values.values() if v)
        print(f"Wrote {cfg_path} (profile={profile}, {enabled}/{len(values)} enabled)")

    if args.show or not changed:
        enabled = sum(1 for v in values.values() if v)
        print(f"Config: {cfg_path}  Profile: {profile}  ({enabled}/{len(values)} enabled)")
        for cat in CATEGORIES:
            print(f"\n[{cat}]")
            for opt in OPTIONS:
                if opt.category == cat:
                    mark = "x" if values.get(opt.key, False) else " "
                    label = opt.label
                    if opt.key == "kernel_services":
                        label += f": {kernel_mode(values)}"
                    print(f"  [{mark}] {opt.key:20s} {label}")
    return 0


def _draw_tui(stdscr: "curses._CursesWindow", cfg_path: Path) -> None:
    curses.curs_set(0)
    curses.start_color()
    curses.use_default_colors()
    curses.init_pair(1, curses.COLOR_BLACK, curses.COLOR_CYAN)     # title bar
    curses.init_pair(2, curses.COLOR_MAGENTA, -1)                  # key hints
    curses.init_pair(3, curses.COLOR_CYAN, -1)                     # panel borders / active cat
    curses.init_pair(4, curses.COLOR_GREEN, -1)                    # enabled [x]
    curses.init_pair(5, curses.COLOR_YELLOW, -1)                   # status / modified
    curses.init_pair(6, curses.COLOR_BLACK, curses.COLOR_WHITE)    # selected row

    _, values = load_config(cfg_path)
    profile = detect_profile(values)
    dirty = False
    status_msg = f"Loaded {cfg_path.name}"

    cat_idx = 0
    opt_idx = 0
    profile_names = list(PROFILES.keys())

    def cat_options(c_idx: int):
        cat = CATEGORIES[c_idx]
        # Put the mode first without changing the order in saved configs.
        return sorted((o for o in OPTIONS if o.category == cat),
                      key=lambda o: o.key != "kernel_services")

    while True:
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        if h < 14 or w < 60:
            stdscr.addstr(0, 0, "Terminal too small (need >= 60x14). Press q to quit.")
            stdscr.refresh()
            if stdscr.getch() in (ord("q"), ord("Q")):
                return
            continue

        enabled_total = sum(1 for v in values.values() if v)
        mod = " *" if dirty else ""
        title = f" DaveOS Build Configurator  |  {kernel_mode(values)}  |  Profile: {profile}{mod}  |  {enabled_total}/{len(values)} enabled "
        stdscr.attron(curses.color_pair(1) | curses.A_BOLD)
        stdscr.addnstr(0, 0, title.ljust(w), w)
        stdscr.attroff(curses.color_pair(1) | curses.A_BOLD)

        # Split layout: left categories (26 cols), right options
        left_w = min(28, max(22, w // 3))
        right_x = left_w + 1
        right_w = w - right_x - 1
        body_h = h - 6

        # Category panel
        stdscr.attron(curses.color_pair(3))
        stdscr.addnstr(2, 1, "[1] Categories", left_w - 2)
        stdscr.attroff(curses.color_pair(3))
        for i, cat in enumerate(CATEGORIES):
            y = 3 + i
            if y >= 2 + body_h:
                break
            opts = [o for o in OPTIONS if o.category == cat]
            on_cnt = sum(1 for o in opts if values.get(o.key, False))
            label = f" {cat[:left_w - 9]:<{left_w - 9}} {on_cnt:2d}/{len(opts):<2d}"
            if i == cat_idx:
                stdscr.attron(curses.color_pair(6) | curses.A_BOLD)
                stdscr.addnstr(y, 1, label, left_w - 2)
                stdscr.attroff(curses.color_pair(6) | curses.A_BOLD)
            else:
                stdscr.addnstr(y, 1, label, left_w - 2)

        # Options panel
        cur_opts = cat_options(cat_idx)
        opt_idx = max(0, min(opt_idx, len(cur_opts) - 1))
        stdscr.attron(curses.color_pair(3))
        stdscr.addnstr(2, right_x, f"[2] {CATEGORIES[cat_idx]}", right_w)
        stdscr.attroff(curses.color_pair(3))

        rows = body_h - 2
        first = max(0, opt_idx - rows + 1)
        for i, opt in enumerate(cur_opts[first:first + rows], first):
            y = 3 + i - first
            on = values.get(opt.key, False)
            mark = "[x]" if on else "[ ]"
            is_mode = opt.key == "kernel_services"
            line = (f" {opt.label}: < {kernel_mode(values)} >" if is_mode
                    else f" {mark} {opt.label} ({opt.key})")
            if i == opt_idx:
                stdscr.attron(curses.color_pair(6) | curses.A_BOLD)
                stdscr.addnstr(y, right_x, line.ljust(right_w), right_w)
                stdscr.attroff(curses.color_pair(6) | curses.A_BOLD)
            elif is_mode:
                stdscr.addnstr(y, right_x, line, right_w, curses.A_BOLD)
            else:
                if on:
                    stdscr.attron(curses.color_pair(4))
                    stdscr.addnstr(y, right_x + 1, mark, 3)
                    stdscr.attroff(curses.color_pair(4))
                else:
                    stdscr.addnstr(y, right_x + 1, mark, 3)
                stdscr.addnstr(y, right_x + 5, f"{opt.label} ({opt.key})", right_w - 5)

        # Description & status footer
        sel = cur_opts[opt_idx]
        desc_y = h - 4
        stdscr.hline(desc_y - 1, 0, curses.ACS_HLINE, w)
        deps_str = f"  [requires: {', '.join(sel.deps)}]" if sel.deps else ""
        desc = ("Space: Microkernel / Monolithic" if sel.key == "kernel_services"
                else f"{sel.label}: {sel.description}{deps_str}")
        stdscr.addnstr(desc_y, 1, desc, w - 2)
        if sel.key == "kernel_services":
            detail = ("Userspace drivers and IP stack (netd)." if values[sel.key]
                      else "Kernel drivers and IP stack.")
            stdscr.addnstr(desc_y + 1, 1, detail, w - 2)
        stdscr.attron(curses.color_pair(5))
        stdscr.addnstr(h - 2, 1, status_msg, w - 2)
        stdscr.attroff(curses.color_pair(5))

        hints = " ↑/↓:item  ←/→/Tab:cat  Space:toggle  a/n:all/none  p:profile  P:save-profile  D:del-profile  s:save  q:quit "
        stdscr.attron(curses.color_pair(2) | curses.A_BOLD)
        stdscr.addnstr(h - 1, 0, hints, w - 1)
        stdscr.attroff(curses.color_pair(2) | curses.A_BOLD)

        stdscr.refresh()
        ch = stdscr.getch()

        if ch in (ord("q"), ord("Q")):
            return
        elif ch in (curses.KEY_UP, ord("k")):
            opt_idx = (opt_idx - 1) % len(cur_opts)
        elif ch in (curses.KEY_DOWN, ord("j")):
            opt_idx = (opt_idx + 1) % len(cur_opts)
        elif ch in (curses.KEY_LEFT, ord("h")):
            cat_idx = (cat_idx - 1) % len(CATEGORIES)
            opt_idx = 0
        elif ch in (curses.KEY_RIGHT, ord("l"), 9):  # Tab
            cat_idx = (cat_idx + 1) % len(CATEGORIES)
            opt_idx = 0
        elif ch in (ord(" "), 10, 13, curses.KEY_ENTER):
            key = sel.key
            values[key] = not values.get(key, False)
            added = resolve_dependencies(values)
            dropped = resolve_safety(values)
            profile = detect_profile(values)
            dirty = True
            status_msg = (f"Kernel mode: {kernel_mode(values)}" if key == "kernel_services"
                          else f"Toggled {key} -> {'ON' if values[key] else 'OFF'}")
            if added:
                status_msg += f" (auto-enabled: {', '.join(added)})"
            if dropped:
                status_msg += f" (safety disabled: {', '.join(dropped)})"
        elif ch == ord("a"):
            for o in cur_opts:
                if o.key not in CHOICE_KEYS:
                    values[o.key] = True
            resolve_dependencies(values)
            resolve_safety(values)
            profile = detect_profile(values)
            dirty = True
            status_msg = f"Enabled all in {CATEGORIES[cat_idx]}"
        elif ch == ord("n"):
            for o in cur_opts:
                if o.key not in CHOICE_KEYS:
                    values[o.key] = False
            added = resolve_dependencies(values)
            profile = detect_profile(values)
            dirty = True
            status_msg = f"Disabled optional items in {CATEGORIES[cat_idx]}"
            if added:
                status_msg += f" (required: {', '.join(added)})"
        elif ch == ord("p"):
            profs = all_profiles()
            pnames = list(profs.keys())
            cur_p = pnames.index(profile) if profile in pnames else -1
            next_p = pnames[(cur_p + 1) % len(pnames)]
            values = apply_profile_values(profs[next_p][1], values)
            resolve_safety(values)
            profile = next_p
            dirty = True
            status_msg = f"Applied profile '{next_p}': {profs[next_p][0]}"
        elif ch == ord("P"):
            curses.echo()
            curses.curs_set(1)
            stdscr.move(h - 2, 1)
            stdscr.clrtoeol()
            stdscr.addnstr(h - 2, 1, "Save custom profile name: ", w - 2)
            stdscr.refresh()
            raw = stdscr.getstr(h - 2, 27, 40)
            curses.noecho()
            curses.curs_set(0)
            name = raw.decode("utf-8", errors="ignore").strip()
            if name:
                try:
                    save_custom_profile(name, values)
                    profile = name
                    status_msg = f"Saved custom profile '{name}'"
                except ValueError as exc:
                    status_msg = str(exc)
            else:
                status_msg = "Cancelled saving custom profile"
        elif ch == ord("D"):
            if profile in PROFILES or profile == "custom":
                status_msg = f"Cannot delete '{profile}' (select a custom profile first)"
            else:
                if delete_custom_profile(profile):
                    old = profile
                    profile = detect_profile(values)
                    status_msg = f"Deleted custom profile '{old}'"
        elif ch in (ord("s"), ord("S")):
            resolve_safety(values)
            save_config(values, profile, cfg_path)
            dirty = False
            status_msg = f"Saved {cfg_path} (profile={profile})"


def main() -> int:
    parser = argparse.ArgumentParser(description="DaveOS Build Configurator (TUI & CLI)")
    parser.add_argument("--config", help="Path to daveos_config.bzl")
    parser.add_argument("--kernel-mode", choices=("microkernel", "monolithic"),
                        help="Select userspace drivers and netd or the in-kernel stack")
    parser.add_argument("--profile", help="Apply a built-in or custom profile non-interactively")
    parser.add_argument("--save-profile", help="Save the current configuration as a named custom profile")
    parser.add_argument("--description", help="Optional description when used with --save-profile")
    parser.add_argument("--delete-profile", help="Delete a named custom profile")
    parser.add_argument("--enable", action="append", help="Enable a specific option key")
    parser.add_argument("--disable", action="append", help="Disable a specific option key")
    parser.add_argument("--show", action="store_true", help="Print current configuration and exit")
    parser.add_argument("--list-profiles", action="store_true", help="List built-in and custom profiles and exit")
    args = parser.parse_args()
    if args.kernel_mode and "kernel_services" in (args.enable or []) + (args.disable or []):
        parser.error("use either --kernel-mode or --enable/--disable kernel_services")

    if (
        args.list_profiles
        or args.kernel_mode
        or args.profile
        or args.save_profile
        or args.delete_profile
        or args.enable
        or args.disable
        or args.show
    ):
        return run_cli(args)

    cfg_path = Path(args.config) if args.config else default_config_path()
    curses.wrapper(_draw_tui, cfg_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
