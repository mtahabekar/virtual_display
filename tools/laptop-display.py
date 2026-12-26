#!/usr/bin/env python3
"""Switch physical outputs off while the headset streams, and restore exactly those outputs.

Usage: quest-laptop-display off|on|layout
"off"    never disables anything unless a Quest output is enabled, so the session always keeps a screen.
"on"     re-enables the saved outputs and lays every output out left to right.
"layout" only lays outputs out: physical displays from x=0, then QUEST-1, QUEST-2.
"""
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

STATE = Path(os.environ.get("XDG_RUNTIME_DIR", "/nonexistent")) / "quest-displays/laptop-display.json"


def kscreen(*args):
    env = {**os.environ, "QT_QPA_PLATFORM": "wayland"}
    mesa = "/usr/share/glvnd/egl_vendor.d/50_mesa.json"
    # The installed NVIDIA EGL driver crashes this Qt5 tool; keep Wayland, skip GPU init.
    if Path(mesa).exists():
        env.update(__EGL_VENDOR_LIBRARY_FILENAMES=mesa, LIBGL_ALWAYS_SOFTWARE="1", QT_QUICK_BACKEND="software")
    # Leave time for inventory, apply and verification within the stop hook.
    return subprocess.run(["kscreen-doctor", *args], capture_output=True, text=True, timeout=3, env=env)


def outputs():
    result = kscreen("-j")
    try:
        current = json.loads(result.stdout)["outputs"] if result.returncode == 0 else []
        if isinstance(current, list) and all(isinstance(o, dict) and o.get("name") for o in current):
            return current
        return []
    except (ValueError, KeyError, TypeError):
        return []


def is_quest(output):
    return output.get("name", "").removeprefix("Virtual-") in ("QUEST-1", "QUEST-2")


def logical_width(output):
    mode = next((m for m in output.get("modes", []) if str(m.get("id")) == str(output.get("currentModeId"))), {})
    # KScreen lists modes unrotated; 2 and 8 are its quarter turns.
    side = "height" if output.get("rotation") in (2, 8) else "width"
    width = mode.get("size", {}).get(side) or output.get("size", {}).get("width", 0)
    return round(width / (output.get("scale") or 1))


def saved():
    try:
        names = json.loads(STATE.read_text())
    except FileNotFoundError:
        return []
    if not isinstance(names, list) or not all(isinstance(name, str) and name for name in names):
        raise ValueError(f"Invalid saved output list in {STATE}")
    return names


def save(names):
    if not names:
        STATE.unlink(missing_ok=True)
        return
    # A crash must never truncate the previous recovery list.
    with tempfile.NamedTemporaryFile(dir=STATE.parent, mode="w", delete=False) as file:
        temporary = Path(file.name)
        json.dump(sorted(names), file)
    try:
        temporary.replace(STATE)
    finally:
        temporary.unlink(missing_ok=True)


def positions(current, extra_enabled=()):
    # Plasma treats an output that shares its origin with another as redundant and gives it
    # no desktop (a black background), so outputs must never overlap, not even transiently.
    shown = [o for o in current if o.get("enabled") or o.get("name") in extra_enabled]
    ordered = sorted((o for o in shown if not is_quest(o)), key=lambda o: o["name"]) + \
              sorted((o for o in shown if is_quest(o)), key=lambda o: o["name"])
    args, x = [], 0
    for output in ordered:
        args.append(f"output.{output['name']}.position.{x},0")
        x += logical_width(output)
    return args


def off():
    current = outputs()
    if not any(is_quest(o) and o.get("connected") and o.get("enabled") for o in current):
        print("[laptop-display] no enabled Quest output; leaving physical outputs on", file=sys.stderr)
        return 1
    physical = [o["name"] for o in current if not is_quest(o) and not o["name"].startswith("Virtual-")
                and o.get("connected") and o.get("enabled")]
    if not physical:
        return 0
    STATE.parent.mkdir(parents=True, exist_ok=True)
    save(set(saved()) | set(physical))
    result = kscreen(*[f"output.{name}.disable" for name in physical])
    print(f"[laptop-display] disabled {physical}: exit {result.returncode}", file=sys.stderr)
    return result.returncode


def on():
    names = saved()
    if not names:
        return 0
    current = outputs()
    if not current:
        print("[laptop-display] no output inventory, retaining recovery list", file=sys.stderr)
        return 1
    # An unplugged external monitor must not block restoring the laptop.
    connected = {o["name"] for o in current if o.get("connected")}
    targets = sorted(connected.intersection(names))
    if not targets:
        return 0
    result = kscreen(*[f"output.{name}.enable" for name in targets], *positions(current, targets))
    print(f"[laptop-display] enable {targets}: exit {result.returncode}", file=sys.stderr)
    if result.returncode:
        return result.returncode
    enabled = {o["name"] for o in outputs() if o.get("connected") and o.get("enabled")}
    save(set(names) - enabled)
    if not enabled.issuperset(targets):
        print("[laptop-display] restore not confirmed, retaining unresolved outputs", file=sys.stderr)
        return 1
    return 0


def layout():
    args = positions(outputs())
    result = kscreen(*args) if args else None
    print(f"[laptop-display] layout {args}: exit {result.returncode if result else 0}", file=sys.stderr)
    return result.returncode if result else 0


if __name__ == "__main__":
    commands = {"off": off, "on": on, "layout": layout}
    if len(sys.argv) != 2 or sys.argv[1] not in commands:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    try:
        STATE.parent.mkdir(parents=True, exist_ok=True)
        with STATE.with_suffix(".lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sys.exit(commands[sys.argv[1]]())
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"[laptop-display] {exc}", file=sys.stderr)
        sys.exit(1)
