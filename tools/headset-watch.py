#!/usr/bin/env python3
"""Own the Quest monitors only while a Quest headset is attached over USB.

Attach: reapply the ADB reverse tunnel, start quest-displays.service, launch the Quest client.
Detach (absent for UNPLUG_GRACE seconds): stop quest-displays.service, which removes the
virtual monitors; the streaming service's stop hook restores the laptop display first.
"""
import json
import os
from pathlib import Path
import select
import subprocess
import time

CONFIG = Path.home() / ".config/quest-displays/config.json"
PACKAGE = "com.example.questlinuxvirtualdesktop"
MONITOR_COUNT = 2  # keep in sync with host/monitors.h
UNPLUG_GRACE = 3.0


def log(message):
    print(f"[headset-watch] {message}", flush=True)


def run(*args, timeout=60):
    try:
        result = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return result.returncode, (result.stdout + result.stderr).strip()
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 1, str(exc)


def quest_serials(listing):
    # One line per device: "SERIAL<TAB>device usb:2-1 product:eureka model:Quest_3 device:eureka transport_id:2"
    serials = set()
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[1] == "device" and any(f.startswith("model:Quest") for f in fields[2:]):
            serials.add(fields[0])
    return serials


class HeadsetWatch:
    """Reconcile the latest complete ADB listing, including during quiet periods."""

    def __init__(self, config, displays_running):
        self.port = config.get("port", 27183)
        self.launch = config.get("launch_app_on_connect", True) is True
        self.displays_running = displays_running
        self.serial = None
        self.missing_since = None
        self.retry_after = 0
        self.tunnel_ready = False
        self.launch_pending = False

    def observe(self, present):
        if not present:
            if self.missing_since is None:
                self.missing_since = time.monotonic()
                self.tunnel_ready = False
                self.retry_after = 0
            return
        if self.serial not in present:
            self.serial = min(present)
            self.launch_pending = self.launch
            self.tunnel_ready = False
            self.retry_after = 0
        self.missing_since = None

    def command(self, action, *args, timeout=60):
        code, output = run(*args, timeout=timeout)
        log(f"{self.serial} {action} exit {code} {output}")
        if code:
            self.retry_after = time.monotonic() + 5
        return code == 0

    def tick(self):
        now = time.monotonic()
        if now < self.retry_after:
            return
        if self.missing_since is not None:
            if now - self.missing_since < UNPLUG_GRACE:
                return
            if self.displays_running and not self.command(
                    "stop displays", "systemctl", "--user", "stop", "quest-displays.service"):
                return
            self.serial = None
            self.displays_running = False
            return
        if not self.serial:
            return
        if not self.tunnel_ready:
            port = f"tcp:{self.port}"
            if not self.command("reverse", "adb", "-s", self.serial, "reverse", port, port, timeout=5):
                return
            self.tunnel_ready = True
        if not self.displays_running:
            if not self.command("start displays", "systemctl", "--user", "start", "quest-displays.service"):
                return
            self.displays_running = True
        if self.launch_pending:
            self.launch_pending = not self.command(
                "launch client", "adb", "-s", self.serial, "shell", "am", "start", "-S", "-n",
                f"{PACKAGE}/.ImmersiveActivity", "--ei", "streams", str(MONITOR_COUNT), timeout=10)


def track(watch, tracker):
    fd, buffer = tracker.stdout.fileno(), b""
    # An ADB server restart invalidates reverse mappings, even when the same
    # headset is in its first listing. Wait for that listing before acting.
    watch.tunnel_ready = False
    received = False
    while True:
        if select.select([fd], [], [], 0.5)[0]:
            chunk = os.read(fd, 65536)
            if not chunk:
                return
            buffer += chunk
            # Each update is a 4-digit hex length followed by the full listing.
            while len(buffer) >= 4:
                if any(c not in b"0123456789abcdefABCDEF" for c in buffer[:4]):
                    log("Invalid ADB tracking record")
                    return
                size = int(buffer[:4], 16)
                if len(buffer) < 4 + size:
                    break
                watch.observe(quest_serials(buffer[4:4 + size].decode(errors="replace")))
                received = True
                buffer = buffer[4 + size:]
        if received or watch.missing_since is not None:
            watch.tick()


def main():
    try:
        config = json.loads(CONFIG.read_text())
    except (OSError, ValueError):
        config = {}
    code, _ = run("systemctl", "--user", "is-active", "--quiet", "quest-displays.service")
    watch = HeadsetWatch(config, code == 0)
    while True:
        with subprocess.Popen(["adb", "track-devices", "-l"], stdout=subprocess.PIPE) as tracker:
            try:
                track(watch, tracker)
            finally:
                tracker.kill()
        # A dead tracker alone is not evidence that USB disconnected.
        if watch.missing_since is not None:
            watch.tick()
        log("adb track-devices ended; restarting")
        time.sleep(2)


if __name__ == "__main__":
    main()
