"""Audio routing, gain and local-only diagnostics at the PCM boundary."""
from dataclasses import replace
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Nationwide"))
from simulate import FRAME_SAMPLES, PCM
from audio_io import AudioControls, AudioPorts, Preferences, SILENCE, SoundTest, amplitude, devices


class AudioTests(unittest.TestCase):
    def test_grant_and_release_play_distinct_finite_cues_once_without_delaying_voice(self):
        ports = AudioPorts(AudioControls(Preferences()))
        ports.streams = {"input": Mock(active=True), "output": Mock(active=True)}
        out = bytearray(PCM.size)

        def play(transmitting):
            ports.update(transmitting)
            ports.playback(out, FRAME_SAMPLES, None, None)
            return bytes(out)

        self.assertEqual(play(False), SILENCE)
        start = play(True)
        self.assertNotEqual(start, SILENCE)
        ports.capture(SILENCE, FRAME_SAMPLES, None, None)
        self.assertEqual(ports.microphone.get_nowait(), SILENCE)
        for _ in range(4):
            play(True)
        self.assertEqual(out, SILENCE)
        end = play(False)
        self.assertNotIn(end, (SILENCE, start))
        self.assertEqual(play(True), start)
        voice = PCM.pack(*([1200] * FRAME_SAMPLES))
        ports.speaker.put(voice)
        expected = PCM.pack(*(sample + 1200 for sample in PCM.unpack(end)))
        self.assertEqual(play(False), expected)
        for _ in range(3):
            play(False)
        self.assertEqual(out, SILENCE)
        self.assertTrue(ports.microphone.empty())

    def test_cues_follow_volume_and_quiet_settings_and_skip_diagnostics(self):
        controls = AudioControls(Preferences(volume=0))
        ports = AudioPorts(controls)
        ports.streams = {"input": Mock(active=True), "output": Mock(active=True)}
        out = bytearray(PCM.size)
        ports.update(True)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, SILENCE)
        controls.prefs = replace(controls.prefs, volume=100, ptt_sounds=False)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, SILENCE)
        ports.update(False)
        controls.prefs = replace(controls.prefs, ptt_sounds=True)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, SILENCE)
        controls.test = SoundTest("input")
        ports.update(True)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, SILENCE)

    def test_capture_gain_clips_and_mic_test_stays_out_of_the_transmit_queue(self):
        controls = AudioControls(Preferences(sensitivity=200))
        ports = AudioPorts(controls)
        ports.transmitting = True
        samples = PCM.pack(*([20000, -22000] * (FRAME_SAMPLES // 2)))
        ports.capture(samples, FRAME_SAMPLES, None, None)
        self.assertEqual(PCM.unpack(ports.microphone.get_nowait())[:2], (32767, -32768))
        controls.test = SoundTest("input")
        for _ in range(200):
            ports.capture(samples, FRAME_SAMPLES, None, None)
        self.assertTrue(ports.microphone.empty())
        self.assertTrue(controls.test.done.is_set())
        self.assertEqual(controls.test.peak, 100)
        self.assertEqual(controls.test.message, "麦克风有输入")

    def test_output_volume_applies_to_both_voice_and_local_tone(self):
        controls = AudioControls(Preferences(volume=25))
        ports = AudioPorts(controls)
        voice = PCM.pack(*([8000] * FRAME_SAMPLES))
        out = bytearray(PCM.size)
        ports.speaker.put(voice)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(PCM.unpack(out)[0], 2000)
        controls.test = SoundTest("output")
        expected = SoundTest("output").tone()
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, amplitude(expected, 25))
        controls.prefs = replace(controls.prefs, volume=0)
        ports.playback(out, FRAME_SAMPLES, None, None)
        self.assertEqual(out, SILENCE)
        self.assertTrue(ports.microphone.empty())

    def test_same_endpoint_falls_back_and_failed_live_switch_keeps_working_stream(self):
        endpoints = [
            dict(name="耳机", hostapi=0, max_output_channels=2),
            dict(name="耳机", hostapi=1, max_output_channels=2),
            dict(name="音箱", hostapi=0, max_output_channels=2),
        ]
        stream = Mock()
        unavailable = Mock()
        unavailable.start.side_effect = OSError("busy")
        factory = Mock(side_effect=[unavailable, stream, OSError("busy")])
        sd = SimpleNamespace(
            query_devices=lambda index=None, kind=None: endpoints if kind is None else endpoints[index],
            query_hostapis=lambda index=None: ([{"name": "Windows DirectSound"}, {"name": "MME"}]
                                              if index is None else {"name": "MME"}),
            RawOutputStream=factory,
        )
        controls = AudioControls(Preferences(output="耳机"))
        ports = AudioPorts(controls)
        with patch.dict(sys.modules, sounddevice=sd):
            self.assertEqual(devices("output"), {"耳机": [0, 1], "音箱": [2]})
            ports.select("output")
            unavailable.close.assert_called_once()
            self.assertIs(ports.streams["output"], stream)
            controls.prefs = replace(controls.prefs, output="音箱")
            ports.select("output")
            self.assertEqual(controls.errors.get_nowait()[:3], ("output", "音箱", "耳机"))
            stream.close.assert_not_called()
            controls.prefs = replace(controls.prefs, output="耳机")
            ports.select("output")
            self.assertEqual(factory.call_count, 3)
        ports.close()
        stream.close.assert_called_once()
