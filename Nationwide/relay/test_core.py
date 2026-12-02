import unittest

from core import CONTROL, CURRENT_VERSION, NUMBER, NUMBERS, UDP, Control, Media, Relay


class RelayTest(unittest.TestCase):
    def setUp(self):
        self.control = []
        self.media = []
        self.relay = Relay(
            {"passport": "home", "watcher": "home", "isolated": "other"},
            lambda *frame: self.control.append(frame),
            lambda *frame: self.media.append(frame),
        )
        self.addresses = {
            "passport": ("127.0.0.1", 10001),
            "watcher": ("127.0.0.1", 10002),
            "isolated": ("127.0.0.1", 10003),
        }
        self.tokens = {}

    def command(self, device, action, at, press=None, *, nonce=b"testseed", room=1):
        payload = CONTROL.pack(1, action, room, nonce)
        if press is not None:
            payload += NUMBER.pack(press)
        self.relay.control(f"talker/v1/{device}/up", payload, at)

    def register(self, device, *, at=1, nonce=b"testseed", room=1):
        self.command(device, Control.HELLO, at, nonce=nonce, room=room)
        topic, payload, qos = self.control[-1]
        self.assertEqual((topic, qos), (f"talker/v1/{device}/down", 0))
        self.assertEqual(CONTROL.unpack_from(payload), (1, Control.WELCOME, room, nonce))
        self.tokens[device] = payload[CONTROL.size:]
        self.probe(device, at)

    def probe(self, device, at):
        token = self.tokens[device]
        self.relay.datagram(UDP.pack(b"TK", 1, Media.HELLO, token), self.addresses[device], at)
        self.assertEqual(self.media.pop(), (UDP.pack(b"TK", 1, Media.ACK, token), self.addresses[device]))

    def voice(self, device, press, sequence, at, *, address=None, room=1, step=0):
        packet = bytes((0x57, 1, room, sequence, 0, 0, step)) + bytes(160)
        header = UDP.pack(b"TK", 1, Media.VOICE, self.tokens[device])
        self.relay.datagram(header + NUMBER.pack(press) + packet, address or self.addresses[device], at)
        return packet

    def last_command_kind(self):
        _, payload, qos = self.control[-1]
        self.assertEqual(qos, 1)
        return CONTROL.unpack_from(payload)[1]

    def test_only_granted_speaker_reaches_same_group(self):
        for device in self.addresses:
            self.register(device)
        self.voice("passport", 1, 1, 1.1)
        self.assertEqual(self.media, [])
        self.command("passport", Control.PTT_REQUEST, 1.2, 1)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.command("watcher", Control.PTT_REQUEST, 1.2, 1)
        self.assertEqual(self.last_command_kind(), Control.BUSY)
        packet = self.voice("passport", 1, 254, 1.3)
        self.assertEqual(len(self.media), 1)
        forwarded, address = self.media.pop()
        self.assertEqual(address, self.addresses["watcher"])
        self.assertEqual(UDP.unpack_from(forwarded), (b"TK", 1, Media.VOICE, self.tokens["watcher"]))
        self.assertEqual(forwarded[UDP.size + NUMBER.size:], packet)
        self.voice("watcher", 1, 0, 1.3)
        self.voice("passport", 1, 254, 1.3)
        self.voice("passport", 1, 253, 1.3)
        self.voice("passport", 1, 255, 1.3, address=("127.0.0.1", 9000))
        self.voice("passport", 1, 255, 1.3, room=2)
        self.voice("passport", 1, 255, 1.3, step=89)
        self.assertEqual(self.media, [])
        self.voice("passport", 1, 0, 1.4)
        self.assertEqual(len(self.media), 1)

    def test_release_and_expiry_are_idempotent(self):
        for device in ("passport", "watcher"):
            self.register(device)
        self.command("passport", Control.PTT_REQUEST, 1.1, 1)
        self.command("passport", Control.PTT_REQUEST, 1.2, 1)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.command("passport", Control.PTT_RELEASE, 1.3, 1)
        self.command("passport", Control.PTT_REQUEST, 1.4, 1)
        self.assertEqual(self.last_command_kind(), Control.BUSY)
        self.command("watcher", Control.PTT_REQUEST, 1.5, 1)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.command("watcher", Control.PTT_RELEASE, 1.6, 3)
        self.command("watcher", Control.PTT_REQUEST, 1.7, 3)
        self.assertEqual(self.last_command_kind(), Control.BUSY)
        self.command("passport", Control.PTT_REQUEST, 3.1, 3)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.voice("passport", 3, 0, 3.2)
        self.command("watcher", Control.PTT_REQUEST, 4.1, 5)
        self.assertEqual(self.last_command_kind(), Control.GRANT)

    def test_nat_rebind_and_broker_outage(self):
        for device in ("passport", "watcher"):
            self.register(device)
        original = self.addresses["watcher"]
        self.addresses["watcher"] = ("127.0.0.1", 11002)
        self.probe("watcher", 2)
        self.command("passport", Control.PTT_REQUEST, 2.1, 1)
        self.voice("passport", 1, 0, 2.2)
        self.assertNotEqual(original, self.media.pop()[1])
        self.relay.broker_disconnected()
        self.voice("passport", 1, 1, 2.3)
        self.assertEqual(self.media, [])
        old_token = self.tokens["passport"]
        self.register("passport", at=2.4)
        self.assertNotEqual(old_token, self.tokens["passport"])

    def test_channel_change_revokes_floor_and_new_room_isolated(self):
        for device in ("passport", "watcher"):
            self.register(device)
        self.command("passport", Control.PTT_REQUEST, 1.1, 1)
        old_token = self.tokens["passport"]
        self.register("passport", at=1.2, nonce=b"new-room", room=2)
        self.assertNotEqual(old_token, self.tokens["passport"])
        self.command("watcher", Control.PTT_REQUEST, 1.3, 1)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.voice("watcher", 1, 0, 1.4)
        self.assertEqual(self.media, [])

    def test_mqtt_session_and_udp_endpoint_must_both_be_fresh(self):
        self.register("passport")
        self.command("passport", Control.HELLO, 5.9)
        self.command("passport", Control.PTT_REQUEST, 6.1, 1)
        self.assertEqual(self.last_command_kind(), Control.BUSY)
        self.probe("passport", 6.2)
        self.command("passport", Control.PTT_REQUEST, 6.3, 3)
        self.assertEqual(self.last_command_kind(), Control.GRANT)
        self.probe("passport", 11)
        self.relay.expire(14)
        self.relay.datagram(UDP.pack(b"TK", 1, Media.HELLO, self.tokens["passport"]),
                            self.addresses["passport"], 14.1)
        self.assertEqual(self.media, [])


class CurrentProtocolTest(unittest.TestCase):
    def setUp(self):
        self.control = []
        self.media = []
        self.devices = ("passport", "watcher")
        self.address = {"passport": ("127.0.0.1", 10001), "watcher": ("127.0.0.1", 10002)}
        self.relay = Relay(dict.fromkeys(self.devices, "home"),
                           lambda *frame: self.control.append(frame),
                           lambda *frame: self.media.append(frame))
        self.token = {}
        self.challenge = dict.fromkeys(self.devices, 0)
        self.probe_id = dict.fromkeys(self.devices, 0)

    def command(self, device, kind, now, body=b"", version=CURRENT_VERSION):
        payload = CONTROL.pack(version, kind, 1, b"session0") + body
        self.relay.control(f"talker/v1/{device}/up", payload, now)

    def reply(self, device, kind):
        messages = [packet for topic, packet, _ in self.control
                    if topic.endswith(f"/{device}/down") and packet[1] == kind]
        self.assertTrue(messages, (device, kind, self.control))
        return messages[-1][CONTROL.size:]

    def hello(self, device, now, listening=True):
        self.command(device, Control.HELLO, now, bytes([listening]))
        welcome = self.reply(device, Control.WELCOME)
        self.token[device] = welcome[:-1]
        return bool(welcome[-1])

    def probe(self, device, now, *, echo=True):
        self.probe_id[device] += 1
        probe_id = self.probe_id[device]
        body = NUMBERS.pack(probe_id, self.challenge[device] if echo else 0)
        header = UDP.pack(b"TK", CURRENT_VERSION, Media.HELLO, self.token[device])
        self.relay.datagram(header + body, self.address[device], now)
        ack, address = self.media.pop()
        self.assertEqual(address, self.address[device])
        self.assertEqual(UDP.unpack_from(ack), (b"TK", CURRENT_VERSION, Media.ACK, self.token[device]))
        acknowledged, self.challenge[device] = NUMBERS.unpack_from(ack, UDP.size)
        self.assertEqual(acknowledged, probe_id)

    def register(self, device, now=1.0, *, listening=True):
        self.hello(device, now, listening)
        self.probe(device, now + 0.01)
        self.probe(device, now + 0.02)

    def request(self, device, press, now):
        self.control.clear()
        self.command(device, Control.PTT_REQUEST, now, NUMBER.pack(press))

    def voice(self, device, talk, frame, now, *, channel=5):
        audio = bytes((0x57, 1, channel, frame % 256, 0, 0, 18)) + bytes(160)
        header = UDP.pack(b"TK", CURRENT_VERSION, Media.VOICE, self.token[device])
        self.relay.datagram(header + NUMBERS.pack(talk, frame) + audio, self.address[device], now)

    def grant(self, press=1, at=1.1):
        self.request("passport", press, at)
        _, talk = NUMBERS.unpack(self.reply("passport", Control.GRANT))
        return talk

    def test_probe_only_and_missing_downlink_are_not_listeners(self):
        self.register("passport")
        self.register("watcher", listening=False)
        self.request("passport", 1, 1.1)
        self.assertEqual(NUMBER.unpack(self.reply("passport", Control.UNREADY)), (1,))
        self.hello("watcher", 1.2, listening=True)
        self.request("passport", 1, 1.3)
        self.reply("passport", Control.UNREADY)
        self.assertTrue(self.hello("passport", 1.4))
        self.probe("watcher", 4.0, echo=False)
        self.probe("passport", 4.0)
        self.probe("watcher", 6.1, echo=False)
        self.assertFalse(self.hello("passport", 6.2))
        self.request("passport", 3, 6.21)
        self.reply("passport", Control.UNREADY)
        self.probe("watcher", 6.3)
        self.grant(5, 6.4)
        self.command("watcher", Control.OFFLINE, 6.5)
        self.assertFalse(self.hello("passport", 6.6))

    def test_new_endpoint_requires_a_fresh_echo(self):
        for device in self.devices:
            self.register(device)
        self.address["watcher"] = ("127.0.0.1", 11002)
        self.probe("watcher", 1.1)
        self.request("passport", 1, 1.2)
        self.reply("passport", Control.UNREADY)
        self.probe("watcher", 1.3)
        self.grant(3, 1.4)

    def test_live_group_changes_preserve_unaffected_sessions_and_end_old_floor(self):
        groups = dict.fromkeys((*self.devices, "spare"), "home")
        self.relay.update_devices(groups, set(), 0.9)
        self.address["spare"] = ("127.0.0.1", 10003)
        self.challenge["spare"] = self.probe_id["spare"] = 0
        for device in groups:
            self.register(device)
        talk = self.grant()
        self.voice("passport", talk, 0, 1.12)
        self.assertEqual({address for _, address in self.media}, {self.address["watcher"], self.address["spare"]})
        self.media.clear()

        self.relay.update_devices({**groups, "watcher": "other"}, {"watcher"}, 1.13)
        self.voice("passport", talk, 1, 1.14)
        self.assertEqual([address for _, address in self.media], [self.address["spare"]])
        self.media.clear()

        old_token = self.token["passport"]
        self.relay.update_devices({"watcher": "other", "spare": "home"}, {"passport"}, 1.15)
        self.assertEqual(NUMBERS.unpack(self.reply("spare", Control.END)), (talk, 1))
        self.assertNotIn(old_token, self.relay.owners)
        self.voice("passport", talk, 2, 1.16)
        self.assertEqual(self.media, [])
        self.assertIn("spare", self.relay.sessions)
        self.assertEqual(self.relay.floors, {})

    def test_tail_accepts_missing_frames_and_rejects_duplicates_and_late_frames(self):
        for device in self.devices:
            self.register(device)
        talk = self.grant()
        self.assertEqual(NUMBER.unpack(self.reply("watcher", Control.START)), (talk,))
        self.voice("passport", talk, 0, 1.12)
        self.voice("passport", talk, 2, 1.14)
        self.command("passport", Control.PTT_RELEASE, 1.16, NUMBERS.pack(1, 3))
        self.assertEqual(NUMBERS.unpack(self.reply("watcher", Control.END)), (talk, 3))
        self.voice("passport", talk, 2, 1.17)
        self.voice("passport", talk, 4, 1.18)
        self.voice("passport", talk, 1, 1.19)
        self.voice("passport", talk, 3, 1.33)
        self.assertEqual([NUMBERS.unpack_from(packet, UDP.size) for packet, _ in self.media],
                         [(talk, 0), (talk, 2), (talk, 1)])

    def test_public_audio_sequence_survives_multiple_inner_wraps(self):
        for device in self.devices:
            self.register(device)
        talk = self.grant()
        for frame in range(620):
            now = 1.2 + frame * 0.02
            if frame and frame % 50 == 0:
                for device in self.devices:
                    self.hello(device, now)
                    self.probe(device, now)
            self.voice("passport", talk, frame, now)
        self.assertEqual([NUMBERS.unpack_from(packet, UDP.size)[1] for packet, _ in self.media],
                         list(range(620)))
        self.assertEqual({packet[UDP.size + NUMBERS.size + 2] for packet, _ in self.media}, {5})

    def test_legacy_and_current_firmware_can_talk_during_upgrade(self):
        self.register("passport")
        self.command("watcher", Control.HELLO, 1.03, version=1)
        legacy = self.reply("watcher", Control.WELCOME)
        self.relay.datagram(UDP.pack(b"TK", 1, Media.HELLO, legacy), self.address["watcher"], 1.04)
        self.media.clear()
        talk = self.grant()
        self.voice("passport", talk, 0, 1.12, channel=5)
        packet, address = self.media.pop()
        self.assertEqual(address, self.address["watcher"])
        self.assertEqual(UDP.unpack_from(packet), (b"TK", 1, Media.VOICE, legacy))
        self.assertEqual(packet[UDP.size + NUMBER.size + 2], 1)
        self.command("passport", Control.PTT_RELEASE, 1.15, NUMBERS.pack(1, 0))
        self.command("watcher", Control.PTT_REQUEST, 1.16, NUMBER.pack(3), version=1)
        self.reply("watcher", Control.GRANT)
        audio = bytes((0x57, 1, 1, 253, 0, 0, 18)) + bytes(160)
        legacy_voice = UDP.pack(b"TK", 1, Media.VOICE, legacy) + NUMBER.pack(3) + audio
        self.relay.datagram(legacy_voice, self.address["watcher"], 1.17)
        packet, address = self.media.pop()
        self.assertEqual(address, self.address["passport"])
        self.assertEqual(NUMBERS.unpack_from(packet, UDP.size)[1], 0)
        self.assertEqual(packet[UDP.size + NUMBERS.size:], audio)


if __name__ == "__main__":
    unittest.main()
