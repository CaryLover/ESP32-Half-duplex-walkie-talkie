"""Appearance and audio controls in the slide-out settings panel."""
from dataclasses import dataclass
from math import cos, pi, sin
import tkinter as tk
from tkinter import ttk
from PIL import Image, ImageDraw, ImageTk

from audio_io import DEFAULT_DEVICE, devices
from console_view import FONT, surface


@dataclass(frozen=True)
class Palette:
    background: str
    card: str
    text: str
    muted: str
    line: str
    field: str
    accent: str
    selected: str
    face: str
    dial: str
    marks: str
    tx: str
    rx: str
    ready: str
    error: str


LIGHT = Palette("#F1F4F5", "#FFFFFF", "#20343D", "#536873", "#C7D3D7", "#EDF2F3",
                "#17696F", "#D7EBE9", "#E6EFF0", "#D3E3E4", "#749295",
                "#905000", "#255C99", "#156D63", "#A23735")
DARK = Palette("#14181B", "#21272B", "#F1F4F5", "#B8C3C8", "#3B464B", "#2C3439",
               "#FFBF52", "#443823", "#1C292F", "#2B3D45", "#587078",
               "#FFD18A", "#A3D3FF", "#8DE4D2", "#FFB3AC")


def menu_elements(app, style):
    images = []
    for name, c in (("light", LIGHT), ("dark", DARK)):
        for role, color, radius in (("card", c.card, 10), ("tab", c.field, 6), ("active", c.selected, 6)):
            r = app.px(radius)
            images.append(surface(app, color, r))
            style.element_create(name+"."+role, "image", images[-1], border=r+1, width=r*2+3, height=r*2+3)
        style.element_create(name+".tabsurface", "image", images[-2], ("selected", images[-1]),
                             border=app.px(7), padding=0, height=app.px(30), width=app.px(40))
        size = app.px(16)
        knob = Image.new("RGBA", (64, 64))
        ImageDraw.Draw(knob).ellipse((3, 3, 60, 60), fill=c.accent)
        images.append(ImageTk.PhotoImage(knob.resize((size, size), Image.Resampling.LANCZOS), master=app))
        style.element_create(name+".slider", "image", images[-1])
        track = Image.new("RGB", (120, size), c.card)
        ImageDraw.Draw(track).rounded_rectangle((1, size//2-2, 118, size//2+1), radius=2, fill=c.line)
        images.append(ImageTk.PhotoImage(track, master=app))
        style.element_create(name+".trough", "image", images[-1], border=(3, 0, 3, 0), sticky="ew")
        for enabled in (False, True):
            switch = Image.new("RGBA", (120, 66))
            pen = ImageDraw.Draw(switch)
            pen.rounded_rectangle((0, 0, 119, 65), radius=32, fill=c.accent if enabled else c.muted)
            left = 60 if enabled else 7
            pen.ellipse((left, 7, left+52, 58), fill=c.card)
            size = (app.px(36), app.px(20))
            images.append(ImageTk.PhotoImage(switch.resize(size, Image.Resampling.LANCZOS), master=app))
        style.element_create(name+".switch", "image", images[-2], ("selected", images[-1]))
    return images


def toolbar_icon(master, kind, color, size):
    im = Image.new("RGBA", (96, 96))
    d = ImageDraw.Draw(im)
    if kind == "settings":
        points = []
        for i in range(8):
            for offset, radius in ((-.50, 30), (-.29, 30), (-.21, 40), (.21, 40), (.29, 30)):
                angle = (i + offset) * pi / 4
                points.append((48 + radius*cos(angle), 48 + radius*sin(angle)))
        d.polygon(points, fill=color)
        d.ellipse((34, 34, 62, 62), fill=(0, 0, 0, 0))
    else:
        for i in range(3):
            x = 11 + 22*i
            d.rounded_rectangle((x, 60-15*i, x+14, 77), radius=4,
                                fill=color if kind == "online" or i == 0 else None, outline=color, width=4)
        if kind in ("offline", "error"):
            d.line((10, 15, 85, 84), fill=(0, 0, 0, 0), width=17)
            d.line((10, 15, 85, 84), fill=color, width=7)
        elif kind == "pending":
            for x in (14, 29, 44):
                d.ellipse((x, 12, x+8, 20), fill=color)
    return ImageTk.PhotoImage(im.resize((size, size), Image.Resampling.LANCZOS), master=master)


class Tip:
    def __init__(self, widget, caption):
        self.widget, self.caption = widget, caption
        self.popup = self.timer = None
        for event in ("<Enter>", "<FocusIn>"):
            widget.bind(event, self.schedule, add="+")
        for event in ("<Leave>", "<FocusOut>", "<ButtonPress>", "<Unmap>"):
            widget.bind(event, self.hide, add="+")

    def schedule(self, _event):
        self.hide()
        self.timer = self.widget.after(350, self.show)

    def show(self):
        self.hide()
        self.popup = tk.Toplevel(self.widget)
        self.popup.overrideredirect(True)
        self.popup.attributes("-topmost", True)
        ttk.Label(self.popup, text=self.caption(), style="Tip.TLabel", padding=5).pack()
        self.popup.update_idletasks()
        x = min(self.widget.winfo_rootx(), self.widget.winfo_screenwidth()-self.popup.winfo_reqwidth())
        self.popup.geometry(f"+{max(0, x)}+{self.widget.winfo_rooty()+self.widget.winfo_height()+4}")

    def hide(self, _event=None):
        if self.timer is not None:
            self.widget.after_cancel(self.timer)
            self.timer = None
        if self.popup is not None:
            self.popup.destroy()
            self.popup = None


class SoundPanel(ttk.Frame):
    def __init__(self, parent, app):
        super().__init__(parent, style="Page.TFrame")
        self.app = app
        p = app.px
        self.selectors, self.gains, self.readouts, self.tests = {}, {}, {}, {}
        self.theme = tk.StringVar(self, app.audio.prefs.theme)
        self.heading("外观")
        card = self.card()
        row = self.row(card)
        self.label(row, "主题")
        for value, label in (("dark", "深色"), ("light", "浅色")):
            ttk.Radiobutton(row, text=label, value=value, variable=self.theme,
                            style="Segment.TRadiobutton", command=self.change_theme).pack(side="right")
        self.heading("音频")
        for kind, title, gain, caption, maximum in (
                ("output", "播放设备", "volume", "播放音量", 100),
                ("input", "麦克风", "sensitivity", "麦克风灵敏度", 200)):
            card = self.card()
            row = self.row(card)
            self.label(row, title)
            button = ttk.Button(row, text="试听" if kind == "output" else "试麦", style="Mini.TButton",
                                command=lambda k=kind: app.toggle_test(k))
            button.pack(side="right")
            self.tests[kind] = button
            combo = ttk.Combobox(row, state="readonly", font=(FONT, 10), width=8, takefocus=True,
                                 postcommand=lambda k=kind: self.list_devices(k))
            combo.set(getattr(app.audio.prefs, kind) or DEFAULT_DEVICE)
            combo.pack(side="right", fill="x", expand=True, padx=p(8))
            combo.bind("<<ComboboxSelected>>", lambda _, k=kind: self.pick(k))
            Tip(combo, combo.get)
            self.selectors[kind] = combo
            row = self.row(card)
            self.label(row, caption)
            value = getattr(app.audio.prefs, gain)
            number = ttk.Label(row, text=f"{value}%", width=5, anchor="e", style="Sub.TLabel")
            number.pack(side="right")
            self.readouts[gain] = number
            var = tk.DoubleVar(self, value)
            slider = ttk.Scale(row, from_=0, to=maximum, orient="horizontal", style="Gain.Horizontal.TScale",
                               variable=var, length=p(80), takefocus=True)
            slider.pack(side="right", fill="x", expand=True, padx=p(8))
            var.trace_add("write", lambda *_, g=gain, v=var: self.gain(g, round(v.get())))
            self.gains[gain] = (var, slider)
            if kind == "output":
                self.ptt_sounds = tk.BooleanVar(self, app.audio.prefs.ptt_sounds)
                self.cue_button = ttk.Checkbutton(
                    self.row(card), text="PTT 提示音", variable=self.ptt_sounds, style="Cue.TCheckbutton",
                    command=lambda: app.set_preference("ptt_sounds", self.ptt_sounds.get()))
                self.cue_button.pack(fill="x")
        self.meter = ttk.Progressbar(self, maximum=100, style="Level.Horizontal.TProgressbar")
        self.note = ttk.Label(self, text="", style="Note.TLabel", wraplength=p(285), justify="left")
        self.note.pack(fill="x", pady=(p(3), 0))
        self.bind("<Configure>", lambda e: self.note.configure(wraplength=max(1, e.width-4)))

    def heading(self, title):
        ttk.Label(self, text=title, style="Section.TLabel").pack(anchor="w", pady=(self.app.px(12), self.app.px(6)))

    def card(self):
        frame = ttk.Frame(self, style="Card.TFrame")
        frame.pack(fill="x", pady=(0, self.app.px(5)))
        return frame

    def row(self, card):
        row = ttk.Frame(card, style="Row.TFrame")
        row.pack(fill="x", padx=self.app.px(12), pady=self.app.px(8))
        return row

    def label(self, row, text):
        ttk.Label(row, text=text, style="Row.TLabel").pack(side="left")

    def change_theme(self):
        self.app.set_preference("theme", self.theme.get())
        self.app.apply_theme()

    def gain(self, kind, value):
        self.readouts[kind].configure(text=f"{value}%")
        self.app.set_preference(kind, value)

    def list_devices(self, kind):
        try:
            choices = list(devices(kind))
        except Exception as exc:
            choices = []
            self.note.configure(text=f"读取设备失败：{exc}")
        self.selectors[kind].configure(values=[DEFAULT_DEVICE, *choices])

    def pick(self, kind):
        value = self.selectors[kind].get()
        self.app.set_preference(kind, "" if value == DEFAULT_DEVICE else value)
        self.note.configure(text="")

    def test_state(self, kind=None):
        if kind == "input":
            self.meter.pack(before=self.note, fill="x", pady=(4, 0))
        else:
            self.meter.pack_forget()
        for key in ("input", "output"):
            self.selectors[key].configure(state="disabled" if kind else "readonly")
            self.tests[key].configure(text="停止" if kind == key else ("试麦" if key == "input" else "试听"),
                                      state="disabled" if kind and kind != key else "normal")
