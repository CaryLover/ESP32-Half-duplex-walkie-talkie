"""The radio face and its keyboard indicator, drawn at the window's current size."""

from math import cos, radians, sin
import tkinter as tk
from tkinter import ttk
from PIL import Image, ImageDraw, ImageTk


PAPER = "#F4F6F8"
INK = "#203043"
MUTED = "#526578"
FACE = "#172E43"
EDGE = "#395467"
PALE = "#D4E1EC"
AQUA = "#8DE4D2"
AMBER = "#FFD18A"
SKY = "#A3D3FF"
CORAL = "#FFB3AC"
FONT = "Microsoft YaHei UI"


def brand_mark(canvas, size):
    """Four voice bars shared by the window header and application icon."""
    for index, height in enumerate((0.22, 0.48, 0.66, 0.32)):
        x = size * (0.25 + 0.17 * index)
        canvas.create_line(x, size * (1 - height) / 2, x, size * (1 + height) / 2,
                           fill=AQUA, width=max(2, size * 0.075), capstyle="round")


def surface(master, fill, radius, border=None):
    # A nine-slice element gives Tk controls antialiased corners at any window size.
    # Tk tiles the centre region. A broad solid tile keeps large windows cheap to paint.
    side = radius * 2 + 128
    image = Image.new("RGBA", (side * 3, side * 3))
    ImageDraw.Draw(image).rounded_rectangle((0, 0, side*3-1, side*3-1), radius=radius*3,
                                            fill=fill, outline=border, width=3)
    return ImageTk.PhotoImage(image.resize((side, side), Image.Resampling.LANCZOS), master=master)


class RadioFace(ttk.Frame):
    def __init__(self, parent, px):
        super().__init__(parent, style="Radio.TFrame")
        self.px = px
        self.accent = PALE
        self.mode = "offline"
        inset = px(24)
        self.tag = tk.Label(self, text="收发状态", font=(FONT, 10, "bold"))
        self.tag.pack(anchor="w", padx=inset, pady=(px(18), 0))
        self.dial = tk.Canvas(self, bg=FACE, bd=0, highlightthickness=0,
                              width=px(150), height=px(115))
        self.dial.pack(fill="both", expand=True, padx=inset)
        self.dial.bind("<Configure>", self.draw)
        self.image_key = None
        self.headline = tk.Label(self, font=(FONT, 23, "bold"), fg="white", bg=FACE)
        self.headline.pack()
        self.hint = tk.Label(self, font=(FONT, 10), fg=PALE, bg=FACE,
                             wraplength=px(340), justify="center")
        self.hint.pack(fill="x", padx=inset, pady=(px(3), px(18)))
        self.bind("<Configure>", lambda e: self.hint.configure(wraplength=max(1, e.width - 2 * inset)))
        self.rule = tk.Frame(self, height=1)
        self.rule.pack(fill="x", padx=inset)
        foot = self.footer = tk.Frame(self, bg=FACE)
        foot.pack(fill="x", padx=inset, pady=px(14))
        self.key = tk.Label(foot, text="空格键", font=(FONT, 10, "bold"),
                            padx=px(10), pady=px(2), bd=0, highlightthickness=1)
        self.key.pack(side="left")
        self.key_status = tk.Label(foot, font=(FONT, 10), fg=PALE, bg=FACE)
        self.key_status.pack(side="left", padx=px(8))
        self.legend = tk.Label(foot, text="按住说话  /  松开收听", font=(FONT, 9))
        self.legend.pack(side="right")

    def set_palette(self, palette):
        self.palette = palette
        self.image_key = None
        for item in (self.tag, self.key_status, self.hint, self.legend):
            item.configure(bg=palette.face, fg=palette.muted)
        for item in (self.dial, self.headline, self.footer):
            item.configure(bg=palette.face)
        self.rule.configure(bg=palette.line)

    def show(self, mode, title, hint, key_down):
        p = self.palette
        accent = {"tx": p.tx, "requesting": p.tx, "rx": p.rx, "ready": p.ready,
                  "notice": p.tx, "error": p.error}.get(mode, p.muted)
        if (mode, accent) != (self.mode, self.accent) or self.image_key is None:
            self.mode, self.accent = mode, accent
            self.draw()
        self.headline.configure(text=title, fg=accent if mode in ("tx", "rx", "error") else p.text)
        self.hint.configure(text=hint)
        self.key.configure(bg=p.tx if key_down else p.face, fg=p.face if key_down else p.text,
                           highlightbackground=p.tx if key_down else p.marks)
        self.key_status.configure(text="已按下" if key_down else "已松开")

    def draw(self, _event=None):
        c = self.dial
        cx, cy = c.winfo_width() / 2, c.winfo_height() / 2
        radius = int(min(cx - self.px(4), cy - self.px(5), self.px(101)))
        if radius < 5 or not hasattr(self, "palette"):
            return
        key = radius, self.mode
        if key != self.image_key:
            self.image = ImageTk.PhotoImage(dial_image(2 * radius, self.mode, self.accent, self.palette), master=c)
            self.image_key = key
        c.delete("all")
        c.create_image(cx, cy, image=self.image)


def dial_image(size, mode, accent, palette):
    # Draw once per size or radio transition. The rings indicate floor state, not audio level.
    image = Image.new("RGB", (600, 600), palette.face)
    pen = ImageDraw.Draw(image)

    def circle(radius):
        return 300 - radius, 300 - radius, 300 + radius, 300 + radius

    for degree in range(0, 360, 6):
        angle = radians(degree)
        major = degree % 30 == 0
        inner = 265 if major else 278
        pen.line([(300 + inner*cos(angle), 300 + inner*sin(angle)),
                  (300 + 286*cos(angle), 300 + 286*sin(angle))],
                 fill=accent if major else palette.marks, width=4 if major else 3)
    tint = palette.dial
    pen.ellipse(circle(243), outline=palette.line, width=3)
    extent = {"tx": 165, "rx": 118, "requesting": 52, "ready": 40}.get(mode, 18)
    for middle in (0, 180):
        pen.arc(circle(243), middle-extent/2, middle+extent/2, fill=accent, width=7)
    pen.ellipse(circle(213), fill=tint, outline=palette.line, width=3)
    if mode == "rx":
        pen.polygon([(198, 266), (245, 266), (313, 209), (313, 391),
                     (245, 334), (198, 334)], fill=accent)
        for r in (63, 102):
            pen.arc((300-r, 300-r, 300+r, 300+r), -52, 52, fill=accent, width=13)
    else:
        pen.rounded_rectangle((260, 191, 340, 323), radius=40, fill=accent)
        for y in (240, 258, 276):
            pen.rounded_rectangle((277, y, 323, y+6), radius=3, fill=tint)
        pen.arc((231, 228, 369, 366), 0, 180, fill=accent, width=12)
        for x in (231, 358):
            pen.rounded_rectangle((x, 279, x+11, 299), radius=5, fill=accent)
        pen.rectangle((294, 358, 306, 394), fill=accent)
        pen.rounded_rectangle((262, 389, 338, 401), radius=6, fill=accent)
    return image.resize((size, size), Image.Resampling.LANCZOS)
