import importlib.util
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch


def load(name):
    path = Path(__file__).resolve().parents[1] / "tools" / (name + ".py")
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


display = load("laptop-display")
headset = load("headset-watch")


class DisplayRecovery(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = Path(directory.name) / "laptop-display.json"
        self.laptop = dict(name="eDP-1", connected=True, enabled=True, size={"width": 1920})
        self.quest = dict(name="Virtual-QUEST-1", connected=True, enabled=True, size={"width": 2560})
        self.kscreen = Mock(return_value=Mock(returncode=0))
        self.inventory = Mock()
        for name, value in (("STATE", self.state), ("kscreen", self.kscreen), ("outputs", self.inventory)):
            patched = patch.object(display, name, value)
            patched.start()
            self.addCleanup(patched.stop)

    def test_requires_connected_quest(self):
        for invalid in (dict(self.quest, connected=False), dict(self.quest, enabled=False),
                        dict(self.quest, name="Virtual-QUEST-3")):
            self.inventory.return_value = [self.laptop, invalid]
            self.assertNotEqual(display.off(), 0)
        self.kscreen.assert_not_called()
        self.assertFalse(self.state.exists())

    def test_disable_failure_preserves_recovery_list(self):
        display.save({"DP-1"})
        self.inventory.return_value = [self.laptop, self.quest, dict(self.quest, name="Virtual-Other")]
        self.kscreen.return_value.returncode = 1
        self.assertEqual(display.off(), 1)
        self.kscreen.assert_called_once_with("output.eDP-1.disable")
        self.assertEqual(json.loads(self.state.read_text()), ["DP-1", "eDP-1"])

    def test_restore_requires_confirmation_and_skips_unplugged_outputs(self):
        display.save({"DP-1", "eDP-1"})
        before = [dict(self.laptop, enabled=False), self.quest]
        self.inventory.side_effect = [before, before, before, [self.laptop, self.quest]]
        self.assertNotEqual(display.on(), 0)
        self.assertEqual(display.saved(), ["DP-1", "eDP-1"])
        self.assertEqual(display.on(), 0)
        self.kscreen.assert_called_with("output.eDP-1.enable", "output.eDP-1.position.0,0",
                                         "output.Virtual-QUEST-1.position.1920,0")
        self.assertEqual(display.saved(), ["DP-1"])
        self.inventory.side_effect = [[dict(self.laptop, name="DP-1")]] * 2
        self.assertEqual(display.on(), 0)
        self.assertFalse(self.state.exists())

    def test_rotated_output_uses_its_height(self):
        output = dict(self.laptop, currentModeId="1", scale=1.25,
                      modes=[{"id": "1", "size": {"width": 2560, "height": 1440}}])
        for rotation, width in ((1, 2048), (4, 2048), (2, 1152), (8, 1152)):
            self.assertEqual(display.logical_width(dict(output, rotation=rotation)), width)

    def test_inventory_failure_does_not_erase_recovery(self):
        display.save({"eDP-1"})
        self.inventory.return_value = []
        self.assertNotEqual(display.on(), 0)
        self.assertEqual(display.saved(), ["eDP-1"])
        self.kscreen.assert_not_called()


class HeadsetLifecycle(unittest.TestCase):
    def setUp(self):
        self.time = Mock(return_value=0)
        self.run = Mock(return_value=(0, ""))
        self.config = Mock(return_value=None)
        for target, name, value in ((headset.time, "monotonic", self.time), (headset, "run", self.run),
                                    (headset, "log", Mock()), (headset, "load_config", self.config)):
            patched = patch.object(target, name, value)
            patched.start()
            self.addCleanup(patched.stop)
        self.watch = headset.HeadsetWatch({"port": 1234}, False)

    def test_retry_without_another_usb_event(self):
        # reverse; reverse, reset-failed, start; reset-failed, start, launch
        self.run.side_effect = [(1, "offline"), (0, ""), (0, ""), (1, "busy"), (0, ""), (0, ""), (0, "")]
        self.watch.observe({"usb"})
        self.watch.tick()
        self.watch.tick()
        self.assertEqual(self.run.call_count, 1)
        self.time.return_value = 5
        self.watch.tick()
        self.assertFalse(self.watch.displays_running)
        self.time.return_value = 10
        self.watch.tick()
        self.watch.tick()
        self.assertEqual(self.run.call_count, 7)
        self.assertEqual(self.run.call_args.args[-3:], ("--ei", "streams", "2"))

    def attach(self):
        self.watch.observe({"usb"})
        self.watch.tick()
        self.run.reset_mock()

    def commands(self):
        return [call.args[2:] if call.args[0] == "systemctl" else call.args[3:] for call in self.run.call_args_list]

    def check(self, now, states):
        self.run.reset_mock()
        self.run.side_effect = lambda *args, **_: (0, states if "is-active" in args else "")
        self.time.return_value = now
        self.watch.tick()
        return [command for command in self.commands() if command[0] == "start"]

    def test_restarts_only_services_that_systemd_gave_up_on(self):
        self.attach()
        self.assertEqual(self.check(10, "failed\nfailed"), [])  # not due yet
        for now, states in ((20, "active\nactive"), (40, "activating\nfailed"), (60, "active\nactivating"),
                            (80, "inactive\nfailed"), (100, "active\ninactive"), (120, "Failed to connect to bus")):
            self.assertEqual(self.check(now, states), [], states)
        self.assertEqual(self.check(140, "active\nfailed"), [("start", "quest-streams.service")])
        self.assertEqual(self.commands()[1], ("reset-failed", *headset.SERVICES))
        self.assertEqual(self.check(160, "failed\nfailed"), [])  # backing off
        self.assertEqual(self.check(180, "failed\ninactive"), [("start", "quest-displays.service")])

    def test_recovery_backs_off_until_healthy(self):
        self.attach()
        restarts = [now for now in range(20, 2000, 20) if self.check(now, "active\nfailed")]
        gaps = [b - a for a, b in zip(restarts, restarts[1:])]
        self.assertEqual(gaps[:4], [40, 60, 120, 240])
        self.assertEqual(set(gaps[4:]), {300})
        self.check(2000, "active\nactive")
        self.assertEqual(self.watch.recovery_delay, headset.RECOVERY_DELAY)

    def test_port_change_refreshes_tunnel(self):
        self.attach()
        for config in (None, {"port": "bad"}, {"port": True}, {"port": 0}, {"port": 1234}):
            self.config.return_value = config
            self.check(self.time.return_value + 20, "active\nactive")
            self.assertTrue(self.watch.tunnel_ready, config)
        self.config.return_value = {"port": 4321}
        self.check(self.time.return_value + 20, "active\nactive")
        self.check(self.time.return_value + 1, "active\nactive")
        self.assertEqual(self.commands(), [("reverse", "tcp:27183", "tcp:4321")])

    def test_grace_reconnect_and_failed_stop(self):
        self.watch.observe({"usb"})
        self.watch.tick()
        self.run.reset_mock()
        self.watch.observe(set())
        self.time.return_value = 2
        self.watch.tick()
        self.watch.observe({"usb"})
        self.watch.tick()
        self.run.assert_called_once_with("adb", "-s", "usb", "reverse", "tcp:27183", "tcp:1234", timeout=5)
        self.watch.observe(set())
        self.time.return_value = 5
        self.run.side_effect = [(1, "busy"), (0, "")]
        self.watch.tick()
        self.assertTrue(self.watch.displays_running)
        self.time.return_value = 10
        self.watch.tick()
        self.assertFalse(self.watch.displays_running)
        self.assertIsNone(self.watch.serial)

    def test_tracker_restart_refreshes_tunnel_without_relaunch(self):
        listing = b"usb\tdevice usb:1 model:Quest_3\nother\toffline model:Quest_2\n"
        record = b"%04x" % len(listing) + listing
        with patch.object(headset.select, "select", return_value=([1], [], [])), \
             patch.object(headset.os, "read", side_effect=[record[:2], record[2:], b"", record, b""]):
            headset.track(self.watch, Mock())
            self.assertEqual(self.run.call_count, 4)
            self.run.reset_mock()
            headset.track(self.watch, Mock())
            self.assertEqual(self.run.call_count, 1)
            self.assertEqual(self.run.call_args.args[3], "reverse")
