#!/usr/bin/python3
"""Wait for virtual output readiness, then exec the C++ streaming process."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

# Versions whose source was checked: a zero maximum frame rate only skips the
# limiter. Elsewhere it could be used as a divisor and crash the compositor.
UNLIMITED_KWIN = {"5.27.11"}


def encoder_arguments(config):
    # Existing configs retain the known-working NVENC choice. New installs use
    # explicit auto + fallback policy from host/config/default.json.
    backend = config.get('encoder', 'nvenc')
    fallback = config.get('allow_nvenc_fallback', False)
    memory = config.get('capture_memory', 'auto')
    render = config.get('intel_render_node', '')
    gop, vbv = config.get('gop_frames', 60), config.get('vbv_ms', 50)
    if backend not in ('auto', 'intel-vaapi', 'intel-qsv', 'nvenc') or type(fallback) is not bool:
        raise ValueError('Invalid encoder or allow_nvenc_fallback')
    if memory not in ('auto', 'cpu', 'dmabuf') or type(render) is not str:
        raise ValueError('Invalid capture_memory or intel_render_node')
    if type(gop) is not int or not 1 <= gop <= 600 or type(vbv) is not int or not 10 <= vbv <= 1000:
        raise ValueError('Invalid gop_frames or vbv_ms')
    return ['--encoder', backend, '--capture-memory', memory, '--gop', str(gop), '--vbv-ms', str(vbv),
            *(['--intel-render-node', render] if render else []),
            *(['--allow-nvenc-fallback'] if fallback else [])]


def kwin_version():
    """Ask the running compositor; the installed package may be newer."""
    try:
        result = subprocess.run(["busctl", "--user", "--json=short", "call", "org.kde.KWin", "/KWin", "org.kde.KWin",
                                 "supportInformation"], capture_output=True, text=True, timeout=5)
        found = re.search(r"^KWin version: *(\S+)", json.loads(result.stdout)["data"][0], re.MULTILINE)
        return found.group(1) if found else None
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, IndexError, TypeError):
        return None


def frame_limit_arguments(config):
    limit = config.get('kwin_frame_limit', True)
    if type(limit) is not bool:
        raise ValueError('Invalid kwin_frame_limit')
    if limit:
        return []
    version = kwin_version()
    if version not in UNLIMITED_KWIN:
        print(f"[stream] Keeping the KWin frame limiter: version {version} has not been checked", file=sys.stderr)
        return []
    return ['--no-kwin-frame-limit']


def display_ready(path):
    try:
        state = json.loads(path.read_text())
        if not isinstance(state, dict) or state.get("ready") is not True:
            return False
        pid = state.get("pid")
        return (type(pid) is int and pid > 0 and
                Path(f"/proc/{pid}/exe").resolve(strict=True).name == "quest-displays")
    except (OSError, ValueError):
        return False


def main():
    config_path = Path.home() / ".config/quest-displays/config.json"
    try:
        config = json.loads(config_path.read_text())
        bitrate, port = config["bitrate_mbps"], config["port"]
        laptop_off = config.get("laptop_off_when_connected", True)
        if type(laptop_off) is not bool:
            raise ValueError("Invalid laptop_off_when_connected")
        encoder_args = encoder_arguments(config) + frame_limit_arguments(config)
        if type(bitrate) is not int or not 1 <= bitrate <= 150 or type(port) is not int or not 1 <= port <= 65535:
            raise ValueError("Invalid bitrate_mbps or port")
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print(f"[stream] Invalid config {config_path}: {exc}", file=sys.stderr)
        return 2
    runtime = Path(os.environ["XDG_RUNTIME_DIR"]) / "quest-displays"
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        if display_ready(runtime / "state.json"):
            binary = Path(__file__).resolve().parent / "quest-streams"
            try:
                os.execv(str(binary), [str(binary), "--no-record", "--listen", str(port), "--bitrate", str(bitrate),
                                      "--output", str(runtime / "streams"), *encoder_args,
                                      *(["--laptop-off-when-connected"] if laptop_off else [])])
            except OSError as exc:
                print(f"[stream] Cannot execute {binary}: {exc}", file=sys.stderr)
                return 1
        time.sleep(0.1)
    print("[stream] Timed out waiting for display host readiness", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
