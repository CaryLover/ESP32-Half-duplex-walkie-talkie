"""Drive the Tk input bindings with delayed worker acknowledgements."""

from queue import SimpleQueue
import os
from tempfile import TemporaryDirectory
from threading import Event
from time import monotonic, sleep
import tkinter as tk
import unittest
from unittest.mock import Mock, patch

from talker import Talker, drain
from remote import RadioState
from account import RemoteSettings, profile_path, read_settings, save_settings
from audio_io import Preferences


class ConsoleTests(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        environment = patch.dict(os.environ, LOCALAPPDATA=directory.name)
        environment.start()
        self.addCleanup(environment.stop)
        try:
            self.app = Talker()
        except tk.TclError as exc:
            if "display" in str(exc).lower():
                self.skipTest(str(exc))
            raise
        self.addCleanup(self.dispose)
        self.app.update()
        self.app.focus_force()
        self.app.update()
        self.worker = Mock(commands=SimpleQueue(), statuses=SimpleQueue(), stop=Event())
        self.worker.is_alive.return_value = True

    def dispose(self):
        for timer in self.app.tk.call("after", "info"):
            self.app.after_cancel(timer)
        self.app.destroy()

    def connect(self):
        self.app.fields["设备 ID"].insert(0, "console")
        self.app.fields["MQTT 密码"].insert(0, "sample")
        self.worker.settings = self.app.settings()
        with patch("talker.Session", return_value=self.worker):
            self.app.connect_button.invoke()
        self.report(0, "ready")

    def settle_drawer(self):
        deadline = monotonic() + 2
        while self.app.slide_timer is not None and monotonic() < deadline:
            self.app.update()
            sleep(0.01)
        self.app.update()
        self.assertIsNone(self.app.slide_timer)

    def report(self, revision, phase, detail=""):
        self.worker.statuses.put((revision, RadioState(phase, detail)))
        self.app.poll()

    def key(self, action):
        self.app.event_generate(f"<Key{action}-space>")

    def title(self):
        return self.app.face.headline.cget("text")

    def test_space_feedback_and_late_grant_after_repress(self):
        self.connect()
        self.key("Press")
        self.key("Press")
        self.assertEqual(list(drain(self.worker.commands)), [(1, True)])
        self.assertEqual(self.app.face.key_status.cget("text"), "已按下")
        self.assertEqual(self.title(), "正在申请话权")
        self.report(1, "tx")
        self.assertEqual(self.title(), "正在发射")
        self.key("Release")
        self.assertEqual(self.title(), "待机收听")
        self.assertEqual(self.app.face.key_status.cget("text"), "已松开")
        self.key("Press")
        self.report(1, "tx")
        self.assertEqual(self.title(), "正在申请话权")
        self.report(3, "notice", "频道正忙")
        self.assertEqual(self.title(), "频道正忙")
        self.key("Release")
        self.report(4, "rx")
        self.assertEqual(self.title(), "正在接收")

    def test_focus_loss_releases_both_inputs_and_disconnect_clears_transmit(self):
        self.connect()
        self.app.face.dial.event_generate("<ButtonPress-1>")
        self.key("Press")
        self.app.face.dial.event_generate("<ButtonRelease-1>")
        self.assertEqual(list(drain(self.worker.commands)), [(1, True)])
        with patch.object(self.app, "focus_displayof", return_value=None):
            self.app.check_focus()
        self.key("Press")
        self.assertEqual(list(drain(self.worker.commands)), [(2, False)])
        self.key("Release")
        self.key("Press")
        self.report(3, "tx")
        self.app.connect_button.invoke()
        self.report(3, "tx")
        self.assertEqual(self.title(), "正在断开")
        self.worker.is_alive.return_value = False
        self.app.poll()
        self.assertEqual(self.title(), "等待连接")
        self.assertEqual(self.app.face.key_status.cget("text"), "已松开")

    def test_form_space_and_collapsed_invalid_port(self):
        self.app.drawer_button.invoke()
        self.settle_drawer()
        self.app.pages.select(self.app.connection_page)
        self.app.update()
        entry = self.app.fields["MQTT 密码"]
        entry.focus_force()
        entry.event_generate("<KeyPress-space>")
        self.assertEqual(entry.get(), " ")
        self.assertEqual(self.app.face.key_status.cget("text"), "已松开")
        self.app.fields["设备 ID"].insert(0, "console")
        self.app.fields["UDP 端口"].delete(0, "end")
        self.app.connect_button.invoke()
        self.app.update()
        self.assertTrue(self.app.advanced_open)
        self.assertIn("UDP 端口", self.app.face.hint.cget("text"))
        self.assertEqual(self.app.focus_get(), self.app.fields["UDP 端口"])

    def test_saved_login_starts_with_drawer_hidden_and_manual_toggle_reverses(self):
        self.assertFalse(self.app.drawer.winfo_ismapped())
        self.connect()
        self.assertEqual(read_settings(), self.worker.settings)
        self.assertNotIn(b"sample", profile_path().read_bytes())
        self.dispose()
        with patch("talker.Session", return_value=self.worker) as factory:
            self.app = Talker()
            self.app.update()
            factory.assert_called_once_with(self.worker.settings, self.app.audio)
        self.report(0, "connecting", "MQTT 连接失败，正在重试")
        self.assertFalse(self.app.drawer.winfo_ismapped())
        self.report(0, "ready")
        self.assertFalse(self.app.drawer.winfo_ismapped())
        self.app.drawer_button.invoke()
        self.app.drawer_button.invoke()
        self.app.drawer_button.invoke()
        self.settle_drawer()
        self.app.pages.select(self.app.connection_page)
        self.app.update()
        self.assertTrue(self.app.info.winfo_viewable())
        self.app.connect_button.focus_force()
        self.app.update()
        self.app.connect_button.event_generate("<Escape>")
        self.settle_drawer()
        self.assertFalse(self.app.drawer.winfo_ismapped())

    def test_failed_login_keeps_previous_account_and_forget_prevents_autologin(self):
        previous = RemoteSettings("localhost", 1883, 40100, "old", "old-password")
        save_settings(previous)
        self.app.saved_login = previous
        self.app.fields["设备 ID"].insert(0, "new")
        self.app.fields["MQTT 密码"].insert(0, "invalid")
        with patch("talker.Session", return_value=self.worker):
            self.app.toggle_connection()
        self.worker.is_alive.return_value = False
        self.report(0, "error", "登录失败")
        self.assertEqual(read_settings(), previous)
        self.assertFalse(self.app.drawer_open)
        self.app.forget_button.invoke()
        self.assertIsNone(read_settings())

    def test_drawer_theme_device_and_gains_persist_with_drawer_closed_on_restart(self):
        self.app.drawer_button.invoke()
        self.settle_drawer()
        panel = self.app.sound_panel
        self.assertTrue(panel.ptt_sounds.get())
        panel.cue_button.invoke()
        panel.theme.set("dark")
        panel.change_theme()
        self.assertEqual(self.app.face.dial.cget("background"), self.app.palette.face)
        slider = panel.gains["volume"][1]
        self.app.update()
        x, y = slider.coords()
        slider.event_generate("<ButtonPress-1>", x=x, y=y)
        slider.event_generate("<B1-Motion>", x=slider.winfo_width()//3, y=y)
        slider.event_generate("<ButtonRelease-1>", x=slider.winfo_width()//3, y=y)
        self.assertLess(self.app.audio.prefs.volume, 50)
        panel.gains["sensitivity"][0].set(145)
        panel.gains["volume"][0].set(60)
        panel.selectors["output"].set("耳机")
        panel.pick("output")
        self.app.close()
        saved = Preferences.load()
        self.assertEqual((saved.theme, saved.output, saved.volume, saved.sensitivity),
                         ("dark", "耳机", 60, 145))
        self.dispose()
        self.app = Talker()
        self.app.update()
        self.assertFalse(self.app.drawer.winfo_ismapped())
        self.assertEqual(self.app.sound_panel.selectors["output"].get(), "耳机")
        self.assertEqual(self.app.sound_panel.theme.get(), "dark")
        self.assertFalse(self.app.sound_panel.ptt_sounds.get())
