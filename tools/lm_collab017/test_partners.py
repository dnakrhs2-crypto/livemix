"""Offline roomc wiring, real PCM24 files and known input/contamination levels."""
import argparse
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import wave

import numpy as np

from audio import signal
from endpoint import analyse, parser
from partner_audio import inspect_file, PLUGIN_HZ
from partners import arm, loss_delta
from soak import load_cases, payload, specs, studio_options
from telemetry import lower_priority

RATE = 48000
N = RATE * 3


def write_clip(folder, name, x, nick):
    path = folder/(name + '.wav')
    pcm = np.rint(x*8388608).astype('<i4')
    with wave.open(str(path), 'wb') as f:
        f.setparams((x.shape[1], 3, RATE, 0, 'NONE', 'not compressed'))
        f.writeframes(pcm.reshape(-1).view('u1').reshape(-1, 4)[:, :3].tobytes())
    clip = {'path': str(path), 'channels': x.shape[1], 'frames': len(x), 'position': 0,
            'partner': bool(nick), 'nick': nick}
    if nick:
        clip['quality'] = {'frames': len(x), 'concealedFrames': 0, 'silentFrames': 0,
                           'playoutSilentFrames': 0, 'longestGapFrames': 0}
    return clip


def status(frame, clips, missed):
    return {'frame': frame, 'rate': RATE, 'session': {'people': [{'slot': 1, 'nick': 'R9-N1'}]},
            'raw': {'delivered': frame//120},
            'studio': {'files': clips, 'tracks': [{'nick': 'R9-N1', 'missingFrames': missed,
                                                   'latePackets': 0, 'readyToRecord': True,
                                                   'canArm': True, 'armed': True}]}}


class StudioProbeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.voice = signal(RATE, N, 1).astype(float)
        self.tone = np.sin(2*np.pi*PLUGIN_HZ*np.arange(N)/RATE)[:, None]

    def test_roomc_uses_the_two_native_endpoints_and_local_test_server(self):
        args = argparse.Namespace(cases='P2-roomc', case_file=None, seconds=20,
                                  studio_bind='192.168.0.135', studio_port=8897)
        cases, waves = load_cases(args)
        self.assertEqual(waves, [['P2-roomc']])
        self.assertEqual(specs(cases['P2-roomc']), [{'role': 'host', 'pc': 'local', 'voice': 0},
                                                    {'role': 'native1', 'pc': 'roomc', 'voice': 1}])
        for role in ('host', 'native'):
            command = studio_options(role, args.studio_bind, args.studio_port)
            endpoint = parser().parse_args([role, '--output', str(self.folder), *command])
            self.assertTrue(endpoint.studio)
            self.assertEqual(endpoint.server, 'http://192.168.0.135:8897/api/livemix/collab/')
            self.assertEqual(endpoint.bind, args.studio_bind if role == 'host' else None)
        files = payload()
        for name in ('partners.py', 'partner_audio.py', 'endpoint.py', 'recordings.py'):
            self.assertTrue(files['soak-kit/tools/lm_collab017/'+name].is_file())

    def test_roomc_host_arms_mic_and_guest_before_recording(self):
        actions = []
        class Host:
            def command(self, action, **fields):
                actions.append((action, fields))
                return {'commandOk': True}

            def status(self):
                return status(0, [], 240)

        arm(Host(), ['R9-N1'], mic=True)
        self.assertEqual(actions, [('studioOpen', {}), ('studioMic', {'on': True}),
                                   ('studioArm', {'nick': 'R9-N1', 'on': True})])

    def test_roomc_host_needs_processed_ring_and_clean_raw_take(self):
        files = [write_clip(self.folder, 'mic', signal(RATE, N, 0), ''),
                 write_clip(self.folder, 'guest', self.voice, 'R9-N1')]
        endpoint = SimpleNamespace(output=self.folder)
        args = SimpleNamespace(role='host', studio=True, seconds=3)
        start, end = status(0, [], 360), status(N, files, 360)
        capture = np.zeros((N, 8))
        capture[:, 4:6] = self.tone*.5
        with patch('endpoint.load_capture', return_value=({'exit': 0, 'rate': RATE}, capture)):
            self.assertTrue(analyse(endpoint, start, end, args)['ok'])
            self.assertFalse(analyse(endpoint, start, status(N, files, 480), args)['ok'])
            self.assertEqual(loss_delta(start, end, 'R9-N1')['missingFrames'], 0)
            capture[:, 4:6] = self.voice
            self.assertFalse(analyse(endpoint, start, end, args)['ok'])

    def test_tone_floor_and_foreign_voice(self):
        for label, signal_in, expected in (
            ('clean', self.voice, True),
            ('plugin', self.voice+self.tone*.002, False),
            ('wrong', signal(RATE, N, 2), False),
            ('mixed', self.voice+.1*signal(RATE, N, 2), False),
        ):
            with self.subTest(label):
                f = inspect_file(write_clip(self.folder, label, signal_in, 'R9-N1'), 1, 'P2')
                self.assertEqual(f['ok'], expected)
                if label == 'clean':
                    self.assertLess(f['toneDb'], -100)
                    self.assertGreater(f['correlation'], .999)
                if label == 'plugin':
                    self.assertAlmostEqual(f['toneDb'], -53.9794, places=2)
                    self.assertFalse(f['checks']['toneRejected'])

    def test_web_mono_pcm16_at_studio_pcm24_depth(self):
        web = np.rint(signal(RATE, N, 3)[:, :1]*32767)/32768
        f = inspect_file(write_clip(self.folder, 'web', web, 'R9-Web'), 3, 'WEB')
        self.assertTrue(f['ok'])
        self.assertEqual((f['channels'], f['bits']), (1, 24))


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    lower_priority()
    unittest.main()
