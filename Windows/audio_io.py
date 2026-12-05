"""Audio preferences, local diagnostics and the PortAudio streams used by PTT."""
from dataclasses import asdict, dataclass
import json
from math import log10, pi, sin
from queue import Empty, Full, Queue, SimpleQueue
from threading import Event
from time import monotonic

from account import atomic_write, profile_path
from simulate import FRAME_SAMPLES, PCM, SAMPLE_RATE

DEFAULT_DEVICE = "跟随系统默认"
SILENCE = bytes(PCM.size)


def _ptt_chirp(start_hz, end_hz, blocks):
    # Prepare whole output blocks once, with a short fade at both ends.
    count = blocks * FRAME_SAMPLES
    sweep = (end_hz - start_hz) / (count / SAMPLE_RATE)
    ramp = SAMPLE_RATE // 125
    samples = []
    for i in range(count):
        t = i / SAMPLE_RATE
        envelope = min(1, i / ramp, (count - 1 - i) / ramp)
        phase = 2 * pi * (start_hz * t + 0.5 * sweep * t * t)
        samples.append(round(3600 * envelope * sin(phase)))
    return tuple(PCM.pack(*samples[i:i + FRAME_SAMPLES]) for i in range(0, count, FRAME_SAMPLES))


_TX_START = _ptt_chirp(640, 1020, 4)
_TX_END = _ptt_chirp(800, 480, 3)


@dataclass(frozen=True)
class Preferences:
    theme: str = "light"
    output: str = ""
    input: str = ""
    volume: int = 100
    sensitivity: int = 100
    ptt_sounds: bool = True

    @classmethod
    def load(cls):
        try:
            data = json.loads(profile_path().with_name("preferences.json").read_text("utf-8"))
        except (OSError, ValueError):
            return cls()
        if not isinstance(data, dict):
            return cls()
        prefs = cls()
        values = {}
        for name, default in asdict(prefs).items():
            value = data.get(name, default)
            if type(value) is not type(default):
                continue
            if name == "theme" and value not in ("dark", "light"):
                continue
            if name in ("volume", "sensitivity"):
                value = max(0, min(100 if name == "volume" else 200, value))
            values[name] = value
        return cls(**values)

    def save(self):
        atomic_write(profile_path().with_name("preferences.json"),
                     json.dumps(asdict(self), ensure_ascii=False).encode("utf-8"))


def devices(kind):
    import sounddevice as sd
    apis = sd.query_hostapis()
    choices = {}
    entries = []
    for index, device in enumerate(sd.query_devices()):
        if device[f"max_{kind}_channels"] > 0:
            api = apis[device["hostapi"]]["name"]
            # Shared DirectSound devices accept the radio's 16 kHz mono format.
            order = {"Windows DirectSound": 0, "Windows WASAPI": 1, "MME": 2}.get(api, 3)
            entries.append((order, index, api, device["name"]))
    counts = {}
    for _, index, api, label in sorted(entries):
        if api == "MME" and len(label) >= 31:
            matches = [name for name in choices if name.startswith(label)]
            if len(matches) == 1:
                label = matches[0]
        key = (api, label)
        counts[key] = occurrence = counts.get(key, 0) + 1
        if occurrence > 1:
            label = f"{label} ({occurrence})"
        choices.setdefault(label, []).append(index)
    return choices


def amplitude(frame, percent):
    if percent == 100:
        return frame
    if percent == 0:
        return SILENCE
    return PCM.pack(*(max(-32768, min(32767, round(v * percent / 100))) for v in PCM.unpack(frame)))


def put_recent(queue, value):
    try:
        queue.put_nowait(value)
    except Full:
        try:
            queue.get_nowait()
        except Empty:
            pass
        queue.put_nowait(value)


class SoundTest:
    def __init__(self, kind):
        self.kind = kind
        self.done = Event()
        self.level = self.peak = self.frames = 0
        self.message = ""
        self.deadline = monotonic() + 10

    def measure(self, frame):
        peak = max(abs(v) for v in PCM.unpack(frame))
        self.level = max(0, round(100 + 100 / 60 * 20 * log10(max(1, peak) / 32768)))
        self.peak = max(self.peak, self.level)
        self.frames += 1
        if self.frames * FRAME_SAMPLES >= 4 * SAMPLE_RATE:
            self.finish("麦克风有输入" if self.peak else "没有检测到声音，请检查设备或灵敏度")

    def tone(self):
        start = self.frames * FRAME_SAMPLES
        length = SAMPLE_RATE
        self.frames += 1
        if start >= length:
            self.finish("扬声器测试结束")
            return SILENCE
        def sample(i):
            pos = i % (length // 2)
            envelope = max(0, min(1, pos / 200, (length * .42 - pos) / 300))
            return int(5400 * envelope * sin(2*pi*(440 if i < length//2 else 660)*pos/SAMPLE_RATE))
        return PCM.pack(*(sample(i) for i in range(start, start + FRAME_SAMPLES)))

    def finish(self, message):
        if not self.done.is_set():
            self.message = message
            self.done.set()


class AudioControls:
    def __init__(self, prefs):
        self.prefs = prefs
        self.test = None
        self.errors = SimpleQueue()

    def testing(self, kind):
        test = self.test
        return test if test and test.kind == kind and not test.done.is_set() else None


class AudioPorts:
    """One worker owns stream lifetime. Callbacks use the current gain and local test."""
    def __init__(self, controls):
        self.controls = controls
        self.microphone = Queue(maxsize=4)
        self.speaker = Queue(maxsize=12)
        self.streams = {}
        self.selected = {}
        self.attempted = {}
        self.transmitting = False
        self._cue = iter(())

    def capture(self, data, _frames, _time, _status):
        samples = amplitude(bytes(data), self.controls.prefs.sensitivity)
        if test := self.controls.testing("input"):
            test.measure(samples)
        elif self.transmitting:
            put_recent(self.microphone, samples)

    def playback(self, out, _frames, _time, _status):
        if not self.controls.prefs.ptt_sounds or self.controls.test is not None:
            self._cue = iter(())
        if test := self.controls.testing("output"):
            frame = test.tone()
        else:
            try:
                frame = self.speaker.get_nowait()
            except Empty:
                frame = SILENCE
            cue = next(self._cue, None)
            if cue is not None:
                if frame is SILENCE:
                    frame = cue
                else:
                    # Keep the incoming syllable when a reply overlaps the release cue.
                    frame = PCM.pack(*(max(-32768, min(32767, voice + tone))
                                       for voice, tone in zip(PCM.unpack(frame), PCM.unpack(cue))))
        out[:] = amplitude(frame, self.controls.prefs.volume)

    def select(self, kind):
        import sounddevice as sd
        name = getattr(self.controls.prefs, kind)
        if self.attempted.get(kind) == name:
            return
        self.attempted[kind] = name
        old = self.streams.get(kind)
        if old and self.selected[kind] == name:
            return
        try:
            indices = devices(kind).get(name) if name else [None]
            if not indices:
                raise ValueError("设备不可用，请重新选择")
            for index in indices:
                new = None
                try:
                    device = sd.query_devices(index, kind)
                    wasapi = sd.query_hostapis(device["hostapi"])["name"] == "Windows WASAPI"
                    factory = sd.RawInputStream if kind == "input" else sd.RawOutputStream
                    new = factory(device=index, samplerate=SAMPLE_RATE, blocksize=FRAME_SAMPLES,
                                  channels=1, dtype="int16",
                                  extra_settings=sd.WasapiSettings(auto_convert=True) if wasapi else None,
                                  callback=self.capture if kind == "input" else self.playback)
                    if kind == "output" or self.controls.testing("input") or self.transmitting:
                        new.start()
                    break
                except Exception:
                    if new is not None:
                        new.close()
                    if index == indices[-1]:
                        raise
        except Exception as exc:
            role = "麦克风" if kind == "input" else "播放设备"
            message = f"{role}打开失败：{exc}"
            if old is None:
                raise OSError(message) from exc
            self.controls.errors.put((kind, name, self.selected[kind], message))
            return
        if old:
            old.close()
        self.streams[kind] = new
        self.selected[kind] = name

    def update(self, transmitting):
        changed = self.transmitting != transmitting
        self.transmitting = transmitting
        microphone = self.streams["input"]
        want_input = transmitting or self.controls.testing("input")
        if want_input and not microphone.active:
            microphone.start()
        elif not want_input and microphone.active:
            microphone.abort()
        if not self.streams["output"].active:
            raise OSError("扬声器音频流已停止")
        if changed and self.controls.prefs.ptt_sounds and self.controls.test is None:
            self._cue = iter(_TX_START if transmitting else _TX_END)

    def close(self):
        for stream in self.streams.values():
            stream.close()


def local_test(controls, test):
    ports = AudioPorts(controls)
    try:
        ports.select(test.kind)
        if not test.done.wait(max(0, test.deadline - monotonic())):
            test.finish("音频设备没有响应，请检查设备")
        if test.kind == "output":
            ports.streams["output"].stop()
    except Exception as exc:
        test.finish(str(exc))
    finally:
        ports.close()
