import importlib.util
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

TOOLS = Path(__file__).resolve().parents[1] / 'tools'
sys.path.insert(0, str(TOOLS))


def module(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), TOOLS / (name + '.py'))
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


launcher = module('stream-launcher')
kwin = module('configure-kwin-gpu')
measure = module('measure')


class GpuConfigTests(unittest.TestCase):
    def test_optional_gpu_telemetry(self):
        with patch.object(measure.subprocess, 'run') as run:
            self.assertIsNone(measure.gpu_sample(None))
            run.assert_not_called()
            run.return_value = Mock(returncode=9, stdout="No driver\n", stderr="")
            self.assertEqual(measure.gpu_sample('nvidia-smi'), 'No driver')
            run.side_effect = measure.subprocess.TimeoutExpired('nvidia-smi', 5)
            self.assertIn('timed out', measure.gpu_sample('nvidia-smi'))

    def test_malformed_display_state(self):
        path = Mock()
        for content in ('[]', 'null', '{', '{"ready": true, "pid": "1"}', '{"ready": true}'):
            path.read_text.return_value = content
            self.assertFalse(launcher.display_ready(path))

    def test_launch_failure_is_not_a_readiness_timeout(self):
        with patch.dict(launcher.os.environ, {'XDG_RUNTIME_DIR': '/tmp'}), \
             patch.object(Path, 'read_text', return_value='{"bitrate_mbps": 60, "port": 27183}'), \
             patch.object(launcher, 'display_ready', return_value=True), \
             patch.object(launcher.os, 'execv', side_effect=FileNotFoundError('missing binary')), \
             patch.object(launcher.time, 'sleep', side_effect=AssertionError('unexpected retry')), \
             patch('sys.stderr') as stderr:
            self.assertEqual(launcher.main(), 1)
            self.assertIn('missing binary', str(stderr.write.call_args_list))

    def test_legacy_config_keeps_nvenc(self):
        self.assertEqual(launcher.encoder_arguments({})[:2], ['--encoder', 'nvenc'])

    def test_explicit_auto_policy(self):
        args = launcher.encoder_arguments({'encoder': 'auto', 'allow_nvenc_fallback': True})
        self.assertIn('--allow-nvenc-fallback', args)
        self.assertNotIn('--allow-nvenc-fallback', launcher.encoder_arguments({'encoder': 'auto'}))

    def test_invalid_config(self):
        for config in ({'allow_nvenc_fallback': 'false'}, {'encoder': 'x264'}, {'gop_frames': True},
                       {'capture_memory': 'cuda'}, {'vbv_ms': 0}):
            with self.assertRaises(ValueError): launcher.encoder_arguments(config)

    def test_kwin_order_resolves_pci_every_login(self):
        devices = [{'pci': '0000:02:00.0', 'vendor': '0x10de', 'card': '/dev/dri/card1'},
                   {'pci': '0000:00:02.0', 'vendor': '0x8086', 'card': '/dev/dri/card9'}]
        script = kwin.script(devices)
        self.assertLess(script.index('pci-0000:00:02.0'), script.index('pci-0000:02:00.0'))
        self.assertNotIn('/dev/dri/card9', script)
        self.assertNotIn('CUDA_VISIBLE_DEVICES', script)
        with self.assertRaises(ValueError): kwin.script(devices[:1])
