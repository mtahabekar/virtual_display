#!/usr/bin/env python3
"""Own the Quest monitors only while a Quest headset is attached over USB.

Attach: reapply the ADB reverse tunnel, start quest-displays.service, launch the Quest client.
Detach (absent for UNPLUG_GRACE seconds): stop quest-displays.service, which removes the
virtual monitors; the streaming service's stop hook restores the laptop display first.
While attached: follow port changes in the config, and restart a service that systemd gave up on.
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
CLIENT_PORT = 27183  # fixed in the Quest client; "port" in the config is the host side
SERVICES = ("quest-displays.service", "quest-streams.service")
HEALTH_INTERVAL = 15.0
RECOVERY_DELAY, MAX_RECOVERY_DELAY = 30.0, 300.0


def log(message):
    print(f"[headset-watch] {message}", flush=True)


def run(*args, timeout=60):
    try:
        result = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return result.returncode, (result.stdout + result.stderr).strip()
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 1, str(exc)


def load_config():
    """Return the config, or None while it is missing, invalid or half written."""
    try:
        config = json.loads(CONFIG.read_text())
    except (OSError, ValueError):
        return None
    return config if isinstance(config, dict) else None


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
        self.port = CLIENT_PORT
        self.launch = config.get("launch_app_on_connect", True) is True
        self.displays_running = displays_running
        self.serial = None
        self.missing_since = None
        self.retry_after = 0
        self.tunnel_ready = False
        self.launch_pending = False
        self.health_after = 0
        self.recover_after = 0
        self.recovery_delay = RECOVERY_DELAY
        self.configure(config)

    def configure(self, config):
        port = config.get("port", CLIENT_PORT)
        if type(port) is int and 1 <= port <= 65535 and port != self.port:
            self.port = port
            self.tunnel_ready = False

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
            if not self.command("reverse", "adb", "-s", self.serial, "reverse",
                                f"tcp:{CLIENT_PORT}", f"tcp:{self.port}", timeout=5):
                return
            self.tunnel_ready = True
        if not self.displays_running:
            if not self.start("quest-displays.service"):
                return
            self.displays_running = True
            self.health_after = now + HEALTH_INTERVAL
        if self.launch_pending:
            self.launch_pending = not self.command(
                "launch client", "adb", "-s", self.serial, "shell", "am", "start", "-S", "-n",
                f"{PACKAGE}/.ImmersiveActivity", "--ei", "streams", str(MONITOR_COUNT), timeout=10)
        self.check_health(now)

    def start(self, unit):
        # Earlier failures must not leave the unit blocked by its start limit.
        run("systemctl", "--user", "reset-failed", *SERVICES, timeout=10)
        return self.command(f"start {unit}", "systemctl", "--user", "start", unit)

    def check_health(self, now):
        if now < self.health_after:
            return
        self.health_after = now + HEALTH_INTERVAL
        config = load_config()
        if config is not None:
            self.configure(config)
        _, output = run("systemctl", "--user", "is-active", *SERVICES, timeout=5)
        states = output.splitlines()
        if len(states) != len(SERVICES):
            return
        displays, streams = states
        if displays == streams == "active":
            self.recovery_delay = RECOVERY_DELAY
            return
        # "failed" means systemd has exhausted its own retries. A unit that was
        # stopped on purpose is "inactive": leave it, and its dependants, alone.
        if displays == "failed":
            unit = "quest-displays.service"  # also pulls in streaming
        elif displays == "active" and streams == "failed":
            unit = "quest-streams.service"
        else:
            return
        if now < self.recover_after:
            return
        self.recover_after = now + self.recovery_delay
        self.recovery_delay = min(self.recovery_delay * 2, MAX_RECOVERY_DELAY)
        log(f"{unit} failed; restarting it")
        self.start(unit)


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
    code, _ = run("systemctl", "--user", "is-active", "--quiet", "quest-displays.service")
    watch = HeadsetWatch(load_config() or {}, code == 0)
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
