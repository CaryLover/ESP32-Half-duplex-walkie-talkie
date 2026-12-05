"""Windows desktop push-to-talk client."""

from contextlib import ExitStack
import ctypes
from dataclasses import replace
from pathlib import Path
from queue import Empty, SimpleQueue
import sys
from threading import Event, Thread
from time import monotonic
import tkinter as tk
from tkinter import ttk

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Nationwide"))

from relay.core import DEVICE_ID, VOICE_BYTES
from simulate import PCM, decode_frame, encode_frame
from audio_io import DEFAULT_DEVICE, AudioControls, AudioPorts, Preferences, SoundTest, local_test, put_recent
from remote import RadioState
from account import RemoteSettings, profile_path, read_settings, save_settings
from console_view import FACE, FONT, INK, MUTED, PAPER, RadioFace, brand_mark, surface
from settings_panel import DARK, LIGHT, SoundPanel, Tip, menu_elements, toolbar_icon

VK_SPACE = 0x20


def drain(queue):
    while True:
        try:
            item = queue.get_nowait()
        except Empty:
            return
        yield item


class Session(Thread):
    def __init__(self, settings, audio):
        super().__init__(daemon=True)
        self.settings = settings
        self.audio = audio
        self.commands = SimpleQueue()
        self.statuses = SimpleQueue()
        self.stop = Event()

    def run(self):
        try:
            self.run_audio()
        except Exception as error:
            self.statuses.put((0, RadioState("error", str(error))))

    def run_audio(self):
        ports = AudioPorts(self.audio)
        with ExitStack() as cleanup:
            link = self.settings.connect()
            cleanup.callback(link.close)
            cleanup.callback(ports.close)
            ports.select("input")
            ports.select("output")
            cleanup.callback(link.release)
            predictor = index = sequence = 0
            revision = 0
            previous_status = None

            def send_captured():
                nonlocal predictor, index, sequence
                for samples in drain(ports.microphone):
                    packet, predictor, index = encode_frame(PCM.unpack(samples), sequence, predictor, index)
                    link.send(packet)
                    sequence = (sequence + 1) & 0xFF

            while not self.stop.is_set():
                ports.select("input")
                ports.select("output")
                for revision, pressed in drain(self.commands):
                    if pressed:
                        if not (self.audio.testing("input") or self.audio.testing("output")):
                            link.press()
                    else:
                        ports.update(False)
                        if link.transmitting:
                            send_captured()
                        link.release()
                received = link.tick(monotonic())
                if link.transmitting and not ports.transmitting:
                    for _ in drain(ports.microphone):
                        pass
                    for _ in drain(ports.speaker):
                        pass
                    predictor = index = 0
                ports.update(link.transmitting)
                if link.transmitting:
                    send_captured()
                else:
                    for packet in received:
                        if len(packet) == VOICE_BYTES and (audio_frame := decode_frame(packet)) is not None:
                            put_recent(ports.speaker, audio_frame)
                snapshot = (revision, link.state)
                if snapshot != previous_status:
                    previous_status = snapshot
                    self.statuses.put(snapshot)
                self.stop.wait(0.005)


class Talker(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("Talker 远距对讲台")
        icon = Path(sys.executable) if getattr(sys, "frozen", False) else Path(__file__).with_name("talker.ico")
        if sys.platform == "win32":
            self.iconbitmap(default=str(icon))
        self.configure(bg=PAPER)
        self.scale = float(self.tk.call("tk", "scaling")) * 0.75
        self.geometry(f"{self.px(940)}x{self.px(590)}")
        self.minsize(self.px(740), self.px(530))
        self.session = None
        self.inputs = set()
        self.revision = self.seen_revision = 0
        self.radio = RadioState("offline")
        self.wait_for_key_up = False
        self.closing = False
        self.fields = {}
        self.advanced_open = False
        self.drawer_open = False
        self.drawer_fraction = 0.0
        self.slide_timer = None
        self.saved_login = None
        self.remember_pending = False
        self.audio = AudioControls(Preferences.load())
        self.test_thread = None
        self.save_timer = None
        self.build_console()
        self.apply_theme()
        self.bind_class("TalkerPTT", "<KeyPress-space>", self.key_down)
        self.bind_class("TalkerPTT", "<KeyRelease-space>", self.key_up)
        for widget in [self, self.face.dial, self.drawer_button, self.connect_button,
                       self.advanced_button, self.forget_button, *self.fields.values()]:
            widget.bindtags(("TalkerPTT", *widget.bindtags()))
        self.face.dial.bind("<ButtonPress-1>", self.mouse_down)
        self.face.dial.bind("<ButtonRelease-1>", lambda _: self.input_up("mouse"))
        self.bind("<FocusOut>", lambda event: self.after_idle(self.check_focus))
        self.bind("<Escape>", lambda _: self.set_drawer(False))
        self.bind("<KeyRelease-space>", self.key_up, add="+")
        self.protocol("WM_DELETE_WINDOW", self.close)
        self.after(20, self.poll)
        self.after_idle(self.restore_login)

    def px(self, value):
        return round(value * self.scale)

    def build_console(self):
        p = self.px
        style = ttk.Style(self)
        style.theme_use("clam")
        self.menu_tiles = menu_elements(self, style)
        radius = p(10)
        self.face_tiles = {}
        for name, pal in (("light", LIGHT), ("dark", DARK)):
            tile = self.face_tiles[name] = surface(self, pal.face, radius)
            style.element_create(name+".surface", "image", tile, border=radius+1,
                                 width=2*radius+3, height=2*radius+3, sticky="nsew")
        radius = p(6)
        self.button_tiles = [surface(self, color, radius) for color in
                             ("#21697A", "#257B8D", "#174D5C", "#586D77")]
        normal, hover, pressed, disabled = self.button_tiles
        style.element_create("Action.surface", "image", normal, ("disabled", disabled),
                             ("pressed", pressed), ("active", hover), border=radius+1,
                             width=2*radius+3, height=2*radius+3, sticky="nsew")
        style.layout("Action.TButton", [("Action.surface", {"sticky": "nsew", "children": [
            ("Button.focus", {"sticky": "nsew", "children": [
                ("Button.padding", {"sticky": "nsew", "children": [
                    ("Button.label", {"sticky": "nsew"})]})]})]})])
        style.configure("TEntry", fieldbackground="white", foreground=INK, bordercolor="#A6B6C2",
                        lightcolor="white", darkcolor="white", padding=p(5))
        style.map("TEntry", bordercolor=[("focus", "#216F83")],
                  fieldbackground=[("disabled", "#E8EDF1")], foreground=[("disabled", MUTED)])
        style.configure("Action.TButton", font=(FONT, 11, "bold"), foreground="white",
                        background=PAPER, borderwidth=0, focuscolor="white", padding=(p(8), p(3)))
        style.map("Action.TButton", background=[("active", PAPER)], foreground=[("disabled", "white")])
        style.configure("Settings.TButton", background=PAPER, foreground="#28596B",
                        borderwidth=0, padding=p(4), anchor="w", font=(FONT, 10))
        style.map("Settings.TButton", background=[("active", "#E3EBEF")])

        bar = tk.Frame(self, bg="white")
        bar.pack(fill="x")
        size = p(32)
        logo = tk.Canvas(bar, width=size, height=size, bg=FACE, highlightthickness=0)
        logo.pack(side="left", padx=(p(24), p(9)), pady=p(12))
        brand_mark(logo, size)
        tk.Label(bar, text="Talker", font=("Segoe UI", 18, "bold"), fg=INK,
                 bg="white").pack(side="left")
        tk.Frame(bar, width=1, height=p(19), bg="#CBD4DB").pack(side="left", padx=p(13))
        tk.Label(bar, text="远距对讲台", font=(FONT, 10), fg=MUTED, bg="white").pack(side="left")
        self.badge = ttk.Label(bar, takefocus=True, style="Icon.TLabel", padding=p(6))
        self.drawer_button = ttk.Button(bar, text="设置", command=self.toggle_drawer,
                                       style="Icon.TButton", takefocus=True)
        self.status_tip = Tip(self.badge, lambda: self.status_label)
        self.badge.bind("<Button-1>", lambda _: self.status_tip.show(), add="+")
        self.menu_tip = Tip(self.drawer_button, lambda: "收起设置" if self.drawer_open else "设置")
        self.drawer_button.pack(side="right", padx=(0, p(20)))
        self.badge.pack(side="right", padx=p(12))
        tk.Frame(self, height=1, bg="#DCE3E8").pack(fill="x")

        body = self.body = tk.Frame(self, bg=PAPER)
        body.pack(fill="both", expand=True, padx=p(20), pady=p(18))
        self.face = RadioFace(body, p)
        self.face.place(x=0, y=0, relwidth=1, relheight=1)
        self.drawer = tk.Frame(body, bg=PAPER)
        self.pages = ttk.Notebook(self.drawer)
        self.pages.pack(fill="both", expand=True)
        self.sound_panel = SoundPanel(self.pages, self)
        self.pages.add(self.sound_panel, text="常规与音频")
        rail = self.connection_page = tk.Frame(self.pages, bg=PAPER)
        self.pages.add(rail, text="设备连接")
        self.pages.bind("<<NotebookTabChanged>>", self.page_changed)
        body.bind("<Configure>", lambda _: self.position_drawer())
        rail.columnconfigure(0, weight=1)
        form = self.login = tk.Frame(rail, bg=PAPER)
        form.grid(row=0, column=0, sticky="ew")
        form.columnconfigure(0, weight=1)
        tk.Label(form, text="设备连接", fg=INK, bg=PAPER, font=(FONT, 16, "bold")).grid(
            row=0, column=0, sticky="w", pady=(0, p(8)))
        self.field(form, "设备 ID", "", 1)
        self.field(form, "MQTT 密码", "", 2, secret=True)
        self.advanced_button = ttk.Button(form, text="▸  中继设置", style="Settings.TButton",
                                          command=self.toggle_advanced)
        self.advanced_button.grid(row=3, column=0, sticky="w", pady=p(4))
        self.advanced = tk.Frame(form, bg=PAPER)
        self.advanced.grid(row=4, column=0, sticky="ew")
        for col in (0, 1):
            self.advanced.columnconfigure(col, weight=1, uniform="ports")
        self.field(self.advanced, "中继地址", "mqtt.liqihr.com", 0, span=2)
        self.field(self.advanced, "MQTT 端口", "1883", 1)
        self.field(self.advanced, "UDP 端口", "40100", 1, col=1)
        self.advanced.grid_remove()
        self.info = tk.Frame(rail, bg=PAPER)
        self.info.grid(row=0, column=0, sticky="ew")
        tk.Label(self.info, text="设备信息", fg=INK, bg=PAPER, font=(FONT, 16, "bold")).pack(
            anchor="w", pady=(0, p(12)))
        self.device_name = self.info_line("本机设备 ID")
        self.relay_name = self.info_line("中继服务器")
        self.info.grid_remove()
        self.connect_button = ttk.Button(rail, text="连接中继", style="Action.TButton",
                                         command=self.toggle_connection)
        self.connect_button.grid(row=1, column=0, sticky="ew", pady=(p(12), 0))
        self.forget_button = ttk.Button(form, text="忘记登录信息", style="Settings.TButton",
                                        command=self.forget_login)
        self.profile_note = tk.Label(rail, bg=PAPER, fg=MUTED, font=(FONT, 9), wraplength=p(230))
        self.profile_note.grid(row=3, column=0, sticky="w")

        # Preserve each native account widget's role when switching the palette.
        self.native_colors = []
        def collect(widget):
            if widget in (self.face, self.sound_panel):
                return
            if isinstance(widget, (tk.Frame, tk.Label)):
                self.native_colors.append((widget, widget.cget("background"),
                                           widget.cget("foreground") if isinstance(widget, tk.Label) else None))
            for child in widget.winfo_children():
                collect(child)
        collect(self)

    def apply_theme(self):
        name = self.audio.prefs.theme
        c = self.palette = DARK if name == "dark" else LIGHT
        style = ttk.Style(self)
        p = self.px
        self.configure(bg=c.background)
        colors = {PAPER: c.background, "white": c.card, INK: c.text, MUTED: c.muted,
                  "#CBD4DB": c.line, "#DCE3E8": c.line}
        for widget, bg, fg in self.native_colors:
            widget.configure(bg=colors.get(bg, bg))
            if fg:
                widget.configure(fg=colors.get(fg, fg))
        style.configure(".", background=c.background, foreground=c.text, bordercolor=c.line,
                        lightcolor=c.background, darkcolor=c.background, troughcolor=c.field)
        style.layout("Radio.TFrame", [(name+".surface", {"sticky": "nsew"})])
        style.configure("Radio.TFrame", background=c.background)
        for key, color in (("Page.TFrame", c.background), ("Row.TFrame", c.card), ("Card.TFrame", c.background)):
            style.configure(key, background=color)
        style.layout("Card.TFrame", [(name+".card", {"sticky": "nsew"})])
        style.configure("Cue.TCheckbutton", background=c.card, foreground=c.text,
                        font=(FONT, 10, "bold"), focuscolor=c.accent)
        style.map("Cue.TCheckbutton", background=[("active", c.card)])
        style.layout("Cue.TCheckbutton", [("Checkbutton.focus", {"sticky": "nsew", "children": [
            ("Checkbutton.label", {"side": "left"}), (name+".switch", {"side": "right"})]})])
        style.layout("Gain.Horizontal.TScale", [(name+".trough", {"sticky": "ew", "children": [
            (name+".slider", {"side": "left", "sticky": ""})]})])
        for key, bg, fg, font in (("Section.TLabel", c.background, c.text, (FONT, 12, "bold")),
                                  ("Row.TLabel", c.card, c.text, (FONT, 10, "bold")),
                                  ("Sub.TLabel", c.card, c.muted, (FONT, 9)),
                                  ("Note.TLabel", c.background, c.muted, (FONT, 9)),
                                  ("Tip.TLabel", c.text, c.card, (FONT, 9)),
                                  ("Icon.TLabel", c.card, c.text, (FONT, 10))):
            style.configure(key, background=bg, foreground=fg, font=font)
        for key, bg in (("Mini.TButton", c.field), ("Settings.TButton", c.background), ("Icon.TButton", c.card)):
            style.configure(key, background=bg, foreground=c.text, focuscolor=c.accent,
                            font=(FONT, 9), borderwidth=0, padding=(p(8), p(4)), width=0)
            style.map(key, background=[("pressed", c.selected), ("active", c.selected)],
                      foreground=[("disabled", c.muted)])
        style.configure("Action.TButton", background=c.background)
        style.map("Action.TButton", background=[("active", c.background)])
        style.configure("Segment.TRadiobutton", font=(FONT, 9), foreground=c.muted, background=c.field,
                        padding=(p(10), p(3)), focuscolor=c.accent)
        style.layout("Segment.TRadiobutton", [("Radiobutton.padding", {"children": [
            ("Radiobutton.focus", {"children": [("Radiobutton.label", {})]})]})])
        style.map("Segment.TRadiobutton", background=[("selected", c.selected), ("active", c.field)],
                  foreground=[("selected", c.accent)])
        style.configure("TNotebook", borderwidth=0, background=c.background, tabmargins=(0, 0, 0, p(6)))
        style.layout("TNotebook", [("Notebook.padding", {"sticky": "nsew"})])
        style.layout("TNotebook.Tab", [(name+".tabsurface", {"sticky": "nsew", "children": [
            ("Notebook.padding", {"sticky": "nsew", "children": [
                ("Notebook.focus", {"sticky": "nsew", "children": [("Notebook.label", {})]})]})]})])
        style.configure("TNotebook.Tab", font=(FONT, 10, "bold"), padding=(p(15), p(6)), focuscolor=c.accent)
        style.map("TNotebook.Tab", background=[("selected", c.selected), ("!selected", c.field)],
                  foreground=[("selected", c.accent), ("!selected", c.muted)])
        style.configure("TEntry", fieldbackground=c.card, foreground=c.text, insertcolor=c.text,
                        lightcolor=c.card, darkcolor=c.card, bordercolor=c.line)
        style.map("TEntry", bordercolor=[("focus", c.accent)], fieldbackground=[("disabled", c.field)],
                  foreground=[("disabled", c.muted)])
        style.configure("TCombobox", arrowcolor=c.text, bordercolor=c.line, padding=p(4))
        style.map("TCombobox", fieldbackground=[("readonly", c.field), ("disabled", c.field)],
                  foreground=[("readonly", c.text), ("disabled", c.muted)],
                  selectforeground=[("readonly", c.text)], selectbackground=[("readonly", c.field)],
                  background=[("readonly", c.field)])
        for combo in self.sound_panel.selectors.values():
            pop = self.tk.call("ttk::combobox::PopdownWindow", str(combo))
            self.tk.call(str(pop)+".f.l", "configure", "-background", c.card, "-foreground", c.text,
                         "-selectbackground", c.selected, "-selectforeground", c.accent)
        style.configure("Level.Horizontal.TProgressbar", background=c.ready, troughcolor=c.field,
                        borderwidth=0, thickness=p(4))
        self.icons = {kind: toolbar_icon(self, kind, color, p(23))
                      for kind, color in (("settings", c.text), ("online", c.ready),
                                          ("offline", c.muted), ("pending", c.tx), ("error", c.error))}
        self.drawer_button.configure(image=self.icons["settings"])
        self.face.set_palette(c)
        self.render()

    def page_changed(self, _event):
        if self.pages.select() != str(self.sound_panel):
            self.stop_test()

    def set_preference(self, key, value):
        self.audio.prefs = replace(self.audio.prefs, **{key: value})
        if self.save_timer is not None:
            self.after_cancel(self.save_timer)
        self.save_timer = self.after(250, self.save_preferences)

    def save_preferences(self):
        self.save_timer = None
        try:
            self.audio.prefs.save()
        except OSError:
            self.sound_panel.note.configure(text="设置已应用，无法保存到当前用户目录")

    def toggle_test(self, kind):
        if self.audio.test:
            self.stop_test()
            return
        self.release_all()
        test = self.audio.test = SoundTest(kind)
        panel = self.sound_panel
        panel.test_state(kind)
        panel.meter.configure(value=0)
        panel.note.configure(text="请对着麦克风说话，观察输入电平" if kind == "input" else "正在播放两声测试音")
        if not self.session:
            self.connect_button.state(["disabled"])
            self.test_thread = Thread(target=local_test, args=(self.audio, test), daemon=True)
            self.test_thread.start()

    def stop_test(self):
        if self.audio.test:
            self.audio.test.finish("测试已停止")

    def poll_audio(self):
        panel = self.sound_panel
        for kind, requested, previous, message in drain(self.audio.errors):
            if getattr(self.audio.prefs, kind) == requested:
                self.set_preference(kind, previous)
                panel.selectors[kind].set(previous or DEFAULT_DEVICE)
                panel.note.configure(text=message)
        test = self.audio.test
        if test is None:
            return
        if monotonic() >= test.deadline:
            test.finish("音频设备没有响应，请检查设备")
        if test.done.is_set() and not (self.test_thread and self.test_thread.is_alive()):
            self.audio.test = self.test_thread = None
            panel.note.configure(text=test.message)
            panel.meter.configure(value=0)
            panel.test_state()
            if not self.session:
                self.connect_button.state(["!disabled"])
        elif test.kind == "input":
            panel.meter.configure(value=test.level)

    def toggle_drawer(self):
        self.set_drawer(not self.drawer_open)

    def set_drawer(self, opened):
        if self.drawer_open == opened:
            return
        self.release_all()
        self.drawer_open = opened
        if not opened:
            self.stop_test()
        self.render()
        self.drawer_button.configure(text="收起设置" if opened else "设置")
        self.focus_set()
        if sys.platform == "win32" and ctypes.windll.user32.GetAsyncKeyState(VK_SPACE) & 0x8000:
            self.wait_for_key_up = True
        if self.slide_timer is not None:
            self.after_cancel(self.slide_timer)
        start, since = self.drawer_fraction, monotonic()
        animate = ctypes.c_int(1)
        if sys.platform == "win32":
            ctypes.windll.user32.SystemParametersInfoW(0x1042, 0, ctypes.byref(animate), 0)

        def slide():
            progress = min(1, (monotonic() - since) / 0.19) if animate.value else 1
            self.drawer_fraction = float(opened) + (start - float(opened)) * (1 - progress) ** 3
            self.position_drawer()
            self.slide_timer = self.after(15, slide) if progress < 1 else None
            if progress == 1 and opened:
                target = self.pages
                if self.pages.select() == str(self.connection_page):
                    target = self.connect_button if self.session else self.fields["设备 ID"]
                target.focus_set()
        slide()

    def position_drawer(self):
        width = min(self.px(420), round(self.body.winfo_width() * .53))
        offset = round(width * self.drawer_fraction)
        self.face.place_configure(width=-offset)
        if offset:
            inset = self.px(18)
            self.drawer.place(relx=1, x=inset-offset, y=0, width=max(1, width-inset),
                              relheight=1)
        else:
            self.drawer.place_forget()

    def restore_login(self):
        try:
            self.saved_login = read_settings()
        except (ValueError, TypeError, OSError):
            self.radio = RadioState("error", "无法读取已保存的登录信息，请打开连接设置重新登录")
            self.render()
            return
        if self.saved_login is None:
            return
        settings = self.saved_login
        for name, value in (("中继地址", settings.host), ("设备 ID", settings.device),
                            ("MQTT 密码", settings.password), ("MQTT 端口", settings.mqtt_port),
                            ("UDP 端口", settings.udp_port)):
            self.fields[name].delete(0, "end")
            self.fields[name].insert(0, str(value))
        self.toggle_connection()

    def forget_login(self):
        try:
            profile_path().unlink(missing_ok=True)
        except OSError:
            self.profile_note.configure(text="清除失败，请检查本机用户目录权限")
            return
        self.saved_login = None
        self.fields["MQTT 密码"].delete(0, "end")
        self.forget_button.grid_remove()
        self.profile_note.configure(text="已清除本机保存的登录信息")

    def info_line(self, name):
        tk.Label(self.info, text=name, fg=MUTED, bg=PAPER, font=(FONT, 10)).pack(anchor="w")
        value = tk.Label(self.info, fg=INK, bg=PAPER, font=(FONT, 11, "bold"),
                         anchor="w", justify="left")
        value.pack(fill="x", pady=(self.px(2), self.px(12)))
        value.bind("<Configure>", lambda e: value.configure(wraplength=max(1, e.width - 4)))
        return value

    def field(self, form, name, default, row, *, col=0, span=1, secret=False):
        block = tk.Frame(form, bg=PAPER)
        block.grid(row=row, column=col, columnspan=span, sticky="ew",
                   padx=(self.px(8) if col else 0, 0), pady=(0, self.px(5)))
        tk.Label(block, text=name, fg=MUTED, bg=PAPER, font=(FONT, 10)).pack(anchor="w")
        entry = ttk.Entry(block, show="•" if secret else "", width=8, font=("Segoe UI", 11))
        entry.insert(0, default)
        entry.pack(fill="x", pady=(self.px(2), 0))
        entry.bind("<Return>", lambda _: self.toggle_connection() if not self.session else None)
        self.fields[name] = entry

    def toggle_advanced(self):
        self.advanced_open = not self.advanced_open
        if self.advanced_open:
            self.advanced.grid()
        else:
            self.advanced.grid_remove()
        self.advanced_button.configure(text=("▾" if self.advanced_open else "▸") + "  中继设置")

    def settings(self):
        def value(name):
            return self.fields[name].get().strip()

        def number(name, maximum):
            raw = value(name)
            if not raw.isascii() or not raw.isdecimal() or len(raw) > 5 or not 1 <= int(raw) <= maximum:
                raise ValueError(f"{name}须为 1 至 {maximum} 的整数", name)
            return int(raw)

        password = self.fields["MQTT 密码"].get()
        if not DEVICE_ID.fullmatch(value("设备 ID")):
            raise ValueError("设备 ID 须为 1 至 32 个英文字母、数字、下划线或连字符", "设备 ID")
        if not password:
            raise ValueError("请输入设备的 MQTT 密码", "MQTT 密码")
        if not value("中继地址"):
            raise ValueError("请输入中继地址", "中继地址")
        return RemoteSettings(value("中继地址"), number("MQTT 端口", 65535),
                              number("UDP 端口", 65535), value("设备 ID"), password)

    def toggle_connection(self):
        if self.session:
            self.stop_test()
            self.release_all()
            self.session.stop.set()
            self.connect_button.state(["disabled"])
            self.radio = RadioState("closing")
            self.render()
            return
        if self.test_thread and self.test_thread.is_alive():
            return
        try:
            settings = self.settings()
        except ValueError as error:
            message, field = error.args
            if field in ("中继地址", "MQTT 端口", "UDP 端口") and not self.advanced_open:
                self.toggle_advanced()
                self.update_idletasks()
            self.fields[field].focus_set()
            self.radio = RadioState("error", message)
            self.render()
            return
        for widget in self.fields.values():
            widget.state(["disabled"])
        self.device_name.configure(text=settings.device)
        self.relay_name.configure(text=f"{settings.host}\nMQTT {settings.mqtt_port}   /   UDP {settings.udp_port}")
        self.login.grid_remove()
        self.info.grid()
        self.connect_button.configure(text="断开连接")
        self.set_drawer(False)
        self.focus_set()
        self.release_all()
        self.revision = self.seen_revision = 0
        self.session = Session(settings, self.audio)
        self.remember_pending = settings != self.saved_login
        self.profile_note.configure(text="")
        self.radio = RadioState("connecting", "正在打开音频设备与中继连接")
        self.render()
        self.session.start()

    def command(self, pressed):
        self.revision += 1
        self.session.commands.put((self.revision, pressed))

    def input_down(self, source):
        if self.audio.test or source in self.inputs:
            return
        first = not self.inputs
        self.inputs.add(source)
        if first and self.session and self.radio.phase in ("ready", "alone", "rx", "notice", "tx", "requesting"):
            self.command(True)
        self.render()

    def input_up(self, source):
        if source in self.inputs:
            self.inputs.remove(source)
            if not self.inputs and self.session:
                self.command(False)
            self.render()

    def mouse_down(self, _event):
        self.focus_set()
        self.input_down("mouse")

    def key_down(self, event):
        if isinstance(event.widget, (ttk.Entry, ttk.Button)) and "space" not in self.inputs:
            return None
        if not self.wait_for_key_up:
            self.input_down("space")
        return "break"

    def key_up(self, event):
        guarded = self.wait_for_key_up
        self.wait_for_key_up = False
        if guarded or "space" in self.inputs:
            self.input_up("space")
            return "break"
        return None

    def release_all(self):
        if self.inputs:
            if "space" in self.inputs:
                self.wait_for_key_up = True
            self.inputs.clear()
            if self.session:
                self.command(False)
            self.render()

    def check_focus(self):
        if self.focus_displayof() is None:
            self.release_all()

    def render(self):
        phase, detail = self.radio
        online = phase in ("ready", "alone", "rx", "tx", "requesting", "notice")
        if online:
            icon, self.status_label = "online", "中继已连接"
        elif phase in ("connecting", "closing"):
            icon, self.status_label = "pending", detail or ("正在连接" if phase == "connecting" else "正在断开")
        elif phase == "error":
            icon, self.status_label = "error", detail
        else:
            icon, self.status_label = "offline", "中继未连接"
        self.badge.configure(text=self.status_label, image=self.icons[icon], compound="none")
        self.face.dial.configure(cursor="hand2" if online else "")

        if not self.inputs and phase in ("tx", "requesting"):
            phase = "ready"
        elif self.inputs and online and self.revision != self.seen_revision:
            phase = "requesting"
        titles = {
            "offline": ("等待连接", "打开设置中的「设备连接」登录"),
            "connecting": ("正在连接", detail),
            "closing": ("正在断开", "正在关闭音频与中继连接"),
            "error": ("连接未完成", detail),
            "ready": ("待机收听", "按住空格键或中央话筒说话"),
            "alone": ("等待对端上线", "已连接中继，群组内暂无其他在线设备"),
            "requesting": ("正在申请话权", "请继续按住，显示「正在发射」后开始说话"),
            "tx": ("正在发射", "麦克风已开启，松开即结束发言"),
            "rx": ("正在接收", "正在播放群组语音"),
            "notice": (detail, "松开后可重试" if self.inputs else "按住可重新申请话权"),
        }
        title, hint = titles[phase]
        if self.inputs and phase in ("ready", "alone"):
            hint = "松开后再次按住，即可申请话权"
        elif self.inputs and phase == "rx":
            hint = "频道正忙，请等对方说完后松开重试"
        self.face.show(phase, title, hint, "space" in self.inputs)

    def poll(self):
        self.poll_audio()
        if self.wait_for_key_up and not (ctypes.windll.user32.GetAsyncKeyState(VK_SPACE) & 0x8000):
            self.wait_for_key_up = False
        if self.session:
            # Once the thread is finished, this drain includes its final status.
            finished = not self.session.is_alive()
            changed = False
            for revision, state in drain(self.session.statuses):
                if not self.session.stop.is_set():
                    self.seen_revision, self.radio = revision, state
                    changed = True
                    if self.remember_pending and state.phase in ("ready", "alone", "rx", "requesting", "tx", "notice"):
                        self.remember_pending = False
                        try:
                            save_settings(self.session.settings)
                            self.saved_login = self.session.settings
                        except OSError:
                            self.profile_note.configure(text="本次连接正常，未能保存自动登录信息")
            if finished:
                self.stop_test()
                if self.session.stop.is_set() or self.radio.phase != "error":
                    self.radio = RadioState("offline")
                self.session = None
                self.release_all()
                for widget in self.fields.values():
                    widget.state(["!disabled"])
                self.info.grid_remove()
                self.login.grid()
                if self.saved_login:
                    self.forget_button.grid(row=3, column=0, sticky="e")
                self.connect_button.configure(text="连接中继")
                self.connect_button.state(["!disabled"])
            if changed or finished:
                self.render()
        if self.closing and self.session is None and self.test_thread is None:
            self.destroy()
        else:
            self.after(20, self.poll)

    def close(self):
        self.closing = True
        self.stop_test()
        if self.save_timer is not None:
            self.after_cancel(self.save_timer)
            self.save_preferences()
        self.release_all()
        if self.session:
            self.session.stop.set()


if __name__ == "__main__":
    Talker().mainloop()
