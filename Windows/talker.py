"""Windows desktop push-to-talk client."""

from contextlib import ExitStack
import ctypes
from dataclasses import dataclass
from pathlib import Path
from queue import Empty, Full, Queue, SimpleQueue
import sys
from threading import Event, Thread
from time import monotonic
import tkinter as tk
from tkinter import ttk

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Nationwide"))

from relay.core import DEVICE_ID, VOICE_BYTES
from simulate import FRAME_SAMPLES, PCM, SAMPLE_RATE, decode_frame, encode_frame

VK_SPACE = 0x20


@dataclass(frozen=True)
class RemoteSettings:
    host: str
    mqtt_port: int
    udp_port: int
    device: str
    password: str

    def connect(self):
        from remote import Remote

        return Remote(self.host, self.mqtt_port, self.udp_port, self.device, self.password)


def drain(queue):
    while True:
        try:
            item = queue.get_nowait()
        except Empty:
            return
        yield item


def enqueue_audio(queue, frame):
    try:
        queue.put_nowait(frame)
    except Full:
        next(drain(queue), None)
        queue.put_nowait(frame)


class Session(Thread):
    def __init__(self, settings):
        super().__init__(daemon=True)
        self.settings = settings
        self.commands = SimpleQueue()
        self.statuses = SimpleQueue()
        self.stop = Event()

    def run(self):
        try:
            self.run_audio()
        except Exception as error:
            self.statuses.put(f"连接结束 · {error}")

    def run_audio(self):
        import sounddevice as sd

        microphone = Queue(maxsize=4)
        speaker = Queue(maxsize=12)
        silence = bytes(PCM.size)

        def capture(indata, frames, time_info, status):
            enqueue_audio(microphone, bytes(indata))

        def playback(outdata, frames, time_info, status):
            outdata[:] = next(drain(speaker), silence)

        audio = dict(samplerate=SAMPLE_RATE, blocksize=FRAME_SAMPLES, channels=1, dtype="int16")
        with ExitStack() as cleanup:
            link = self.settings.connect()
            cleanup.callback(link.close)
            output = cleanup.enter_context(sd.RawOutputStream(**audio, callback=playback))
            source = sd.RawInputStream(**audio, callback=capture)
            cleanup.callback(source.close)
            cleanup.callback(link.release)
            predictor = index = sequence = 0
            previous_status = ""

            def send_captured():
                nonlocal predictor, index, sequence
                for samples in drain(microphone):
                    packet, predictor, index = encode_frame(PCM.unpack(samples), sequence, predictor, index)
                    link.send(packet)
                    sequence = (sequence + 1) & 0xFF

            while not self.stop.is_set():
                for pressed in drain(self.commands):
                    if pressed:
                        link.press()
                    else:
                        if source.active:
                            source.abort()
                        if link.transmitting:
                            send_captured()
                        link.release()
                received = link.tick(monotonic())
                if link.transmitting and not source.active:
                    for _ in drain(microphone):
                        pass
                    for _ in drain(speaker):
                        pass
                    predictor = index = 0
                    source.start()
                elif not link.transmitting and source.active:
                    source.abort()
                    for _ in drain(microphone):
                        pass
                if link.transmitting:
                    send_captured()
                else:
                    for packet in received:
                        if len(packet) == VOICE_BYTES and (audio_frame := decode_frame(packet)) is not None:
                            enqueue_audio(speaker, audio_frame)
                if not output.active:
                    raise OSError("扬声器音频流已停止")
                if link.status != previous_status:
                    previous_status = link.status
                    self.statuses.put(previous_status)
                self.stop.wait(0.005)


class Talker(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("Talker 对讲机")
        self.geometry("480x400")
        self.minsize(420, 380)
        self.session = None
        self.held = False
        self.wait_for_key_up = False
        self.closing = False
        self.status = tk.StringVar(value="未连接")

        style = ttk.Style(self)
        style.configure("Title.TLabel", font=("Microsoft YaHei UI", 22, "bold"))
        style.configure("Ptt.TLabel", font=("Microsoft YaHei UI", 15), padding=16)
        panel = ttk.Frame(self, padding=24)
        panel.pack(fill="both", expand=True)
        ttk.Label(panel, text="Talker 远距对讲", style="Title.TLabel").pack(anchor="w")
        form = ttk.Frame(panel)
        form.pack(fill="x", pady=(14, 0))
        form.columnconfigure(1, weight=1)
        self.fields = {}
        self.field(form, "中继地址", "mqtt.liqihr.com")
        self.field(form, "MQTT 端口", "1883")
        self.field(form, "UDP 端口", "40100")
        self.field(form, "设备 ID", "")
        self.field(form, "MQTT 密码", "", secret=True)
        self.connect_button = ttk.Button(panel, text="连接", command=self.toggle_connection)
        self.connect_button.pack(anchor="w", pady=(8, 12))
        ttk.Label(panel, textvariable=self.status, wraplength=400).pack(anchor="w")
        self.ptt = ttk.Label(panel, text="按住空格说话", style="Ptt.TLabel", anchor="center", relief="groove")
        self.ptt.pack(fill="x", pady=(14, 0))

        self.bind_class("TalkerPTT", "<KeyPress-space>", self.key_down)
        self.bind_class("TalkerPTT", "<KeyRelease-space>", self.key_up)
        for widget in [self, self.connect_button, *self.fields.values()]:
            widget.bindtags(("TalkerPTT", *widget.bindtags()))
        self.bind("<FocusOut>", lambda event: self.after_idle(self.check_focus))
        self.protocol("WM_DELETE_WINDOW", self.close)
        self.after(20, self.poll)

    def field(self, form, name, default, *, secret=False):
        row = form.grid_size()[1]
        ttk.Label(form, text=name).grid(row=row, column=0, sticky="w", padx=(0, 14), pady=3)
        entry = ttk.Entry(form, show="•" if secret else "")
        entry.insert(0, default)
        entry.grid(row=row, column=1, sticky="ew")
        self.fields[name] = entry

    def settings(self):
        def value(name):
            return self.fields[name].get().strip()

        def number(name, maximum):
            raw = value(name)
            if not raw.isascii() or not raw.isdecimal() or len(raw) > 5 or not 1 <= int(raw) <= maximum:
                raise ValueError(f"{name}须为 1 至 {maximum} 的整数")
            return int(raw)

        password = self.fields["MQTT 密码"].get()
        if not DEVICE_ID.fullmatch(value("设备 ID")):
            raise ValueError("设备 ID 须为 1 至 32 个英文字母、数字、下划线或连字符")
        if not value("中继地址") or not password:
            raise ValueError("请填写中继地址和 MQTT 密码")
        return RemoteSettings(value("中继地址"), number("MQTT 端口", 65535),
                              number("UDP 端口", 65535), value("设备 ID"), password)

    def toggle_connection(self):
        if self.session:
            self.release()
            self.session.stop.set()
            self.connect_button.state(["disabled"])
            self.status.set("正在断开")
            return
        try:
            settings = self.settings()
        except ValueError as error:
            self.status.set(str(error))
            return
        for widget in self.fields.values():
            widget.state(["disabled"])
        self.connect_button.configure(text="断开")
        self.focus_set()
        self.session = Session(settings)
        self.status.set("正在连接")
        self.session.start()

    def key_down(self, event):
        if not self.session:
            return None
        if not self.held and not self.wait_for_key_up and not self.session.stop.is_set():
            self.held = True
            self.ptt.configure(text="松开空格结束")
            self.session.commands.put(True)
        return "break"

    def key_up(self, event):
        self.wait_for_key_up = False
        if self.session:
            self.release()
            return "break"
        return None

    def release(self):
        if self.held:
            self.held = False
            self.ptt.configure(text="按住空格说话")
            if self.session:
                self.session.commands.put(False)

    def check_focus(self):
        if self.focus_displayof() is None:
            if self.held:
                self.wait_for_key_up = True
            self.release()

    def poll(self):
        if self.wait_for_key_up and not (ctypes.windll.user32.GetAsyncKeyState(VK_SPACE) & 0x8000):
            self.wait_for_key_up = False
        if self.session:
            for status in drain(self.session.statuses):
                self.status.set(status)
            if not self.session.is_alive():
                self.release()
                if self.session.stop.is_set():
                    self.status.set("未连接")
                self.session = None
                for widget in self.fields.values():
                    widget.state(["!disabled"])
                self.connect_button.configure(text="连接")
                self.connect_button.state(["!disabled"])
        if self.closing and self.session is None:
            self.destroy()
        else:
            self.after(20, self.poll)

    def close(self):
        self.closing = True
        self.release()
        if self.session:
            self.session.stop.set()


if __name__ == "__main__":
    Talker().mainloop()
