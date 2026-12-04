"""Exercise the Windows client against the shipped relay with in-memory transports."""

from collections import deque
from pathlib import Path
import sys
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Nationwide"))

from relay.core import CONTROL, NUMBER, NUMBERS, UDP, Control, Media, Relay
from simulate import FRAME_SAMPLES, encode_frame

from remote import Remote


SUCCESS = SimpleNamespace(is_failure=False)


class MqttClient:
    def __init__(self, _version, client_id):
        self.device = client_id

    def username_pw_set(self, _device, _password):
        pass

    def reconnect_delay_set(self, **_bounds):
        pass

    def max_queued_messages_set(self, _count):
        pass

    def connect_async(self, _host, _port, **_options):
        pass

    def loop_start(self):
        self.on_connect(self, None, None, SUCCESS, None)

    def subscribe(self, _topic, qos):
        self.on_subscribe(self, None, 1, [SUCCESS], None)
        return 0, 1

    def publish(self, topic, payload, qos):
        self.relay.control(topic, payload, self.clock())
        return SimpleNamespace(rc=0, wait_for_publish=lambda timeout: None)

    def disconnect(self):
        self.on_disconnect(self, None, None, None, None)

    def loop_stop(self):
        pass


class DatagramSocket:
    def __init__(self, outgoing, address):
        self.outgoing = outgoing
        self.address = address
        self.incoming = deque()

    def connect(self, _address):
        pass

    def setblocking(self, _blocking):
        pass

    def send(self, data):
        self.outgoing.append((data, self.address))
        return len(data)

    def recv(self, size):
        if not self.incoming:
            raise BlockingIOError
        return self.incoming.popleft()[:size]

    def close(self):
        self.incoming.clear()


class RemoteWireTests(unittest.TestCase):
    def setUp(self):
        self.now = 0.0
        self.withheld = {Control.GRANT, Control.BUSY}
        self.delayed_control = []
        self.delay_voice = False
        self.delayed_voice = []
        self.drop_ack = False
        self.drop_ack_to = None
        self.clients = {}
        self.datagrams = deque()
        self.sockets = {}
        self.relay = Relay({"one": "room", "two": "room"}, self.relay_control, self.relay_udp)

        paho = ModuleType("paho")
        paho.mqtt = ModuleType("paho.mqtt")
        paho.mqtt.client = ModuleType("paho.mqtt.client")
        paho.mqtt.client.CallbackAPIVersion = SimpleNamespace(VERSION2=2)
        paho.mqtt.client.Client = self.client_factory
        modules = {"paho": paho, "paho.mqtt": paho.mqtt, "paho.mqtt.client": paho.mqtt.client}
        with patch.dict(sys.modules, modules), patch("remote.socket.socket", self.socket_factory):
            self.one = Remote("127.0.0.1", 1883, 40100, "one", "password")
            self.addCleanup(self.one.close)
            self.two = Remote("127.0.0.1", 1883, 40100, "two", "password")
            self.addCleanup(self.two.close)
        self.packet_one = encode_frame([0] * FRAME_SAMPLES, 0, 0, 0)[0]
        self.packet_two = encode_frame([2000] * FRAME_SAMPLES, 1, 0, 0)[0]

    def client_factory(self, version, client_id):
        client = MqttClient(version, client_id)
        client.relay = self.relay
        client.clock = lambda: self.now
        self.clients[client_id] = client
        return client

    def socket_factory(self, _family, _kind):
        address = ("127.0.0.1", 9000 + len(self.sockets))
        connection = DatagramSocket(self.datagrams, address)
        self.sockets[address] = connection
        return connection

    def relay_control(self, topic, payload, _qos):
        if CONTROL.unpack_from(payload)[1] in self.withheld:
            self.delayed_control.append((topic, payload))
        else:
            self.deliver_control(topic, payload)

    def deliver_control(self, topic, payload):
        client = self.clients[topic.split("/")[2]]
        client.on_message(client, None, SimpleNamespace(topic=topic, payload=payload, retain=False))

    def relay_udp(self, data, address):
        kind = UDP.unpack_from(data)[2]
        if kind == Media.ACK and (self.drop_ack or address == self.drop_ack_to):
            return
        if kind == Media.VOICE and self.delay_voice:
            self.delayed_voice.append((data, address))
        else:
            self.deliver_udp(data, address)

    def deliver_udp(self, data, address):
        self.sockets[address].incoming.append(data)

    def step(self, delay=0.01):
        self.now += delay
        received = self.one.tick(self.now), self.two.tick(self.now)
        while self.datagrams:
            data, address = self.datagrams.popleft()
            self.relay.datagram(data, address, self.now)
        self.relay.expire(self.now)
        return received

    def ready(self):
        for _ in range(12):
            self.step()
        self.assertTrue(all(session.ready(self.now) for session in self.relay.sessions.values()))
        self.assertIn("已就绪", self.one.status)
        self.assertIn("已就绪", self.two.status)

    def test_release_cancels_a_delayed_grant_and_other_press_responses_are_ignored(self):
        self.ready()
        self.assertTrue(self.one.press())
        first_topic, first_grant = self.delayed_control.pop()
        self.one.release()
        self.assertFalse(self.relay.floors)
        self.assertTrue(self.one.press())
        topic, second_grant = self.delayed_control.pop()
        press, _ = NUMBERS.unpack_from(second_grant, CONTROL.size)
        version, _, channel, nonce = CONTROL.unpack_from(second_grant)
        wrong_press = CONTROL.pack(version, Control.BUSY, channel, nonce) + NUMBER.pack(press - 1)
        self.deliver_control(topic, wrong_press)
        self.deliver_control(first_topic, first_grant)
        self.step()
        self.assertFalse(self.one.transmitting)
        self.deliver_control(topic, second_grant)
        self.step()
        self.assertTrue(self.one.transmitting)
        self.assertFalse(self.two.press())

    def test_voice_before_or_after_end_is_ordered_and_deduplicated(self):
        self.ready()
        self.withheld.clear()
        self.assertTrue(self.one.press())
        self.step()
        self.delay_voice = True
        self.one.send(self.packet_one)
        self.one.send(self.packet_two)
        self.step()
        self.one.release()
        earliest, latest = self.delayed_voice
        self.deliver_udp(*latest)
        self.deliver_udp(*latest)
        self.assertEqual(self.step()[1], [])
        self.deliver_udp(*earliest)
        self.assertEqual(self.step()[1], [self.packet_one, self.packet_two])
        self.deliver_udp(*earliest)
        self.assertEqual(self.step()[1], [])

        self.delay_voice = False
        self.assertTrue(self.two.press())
        self.step()
        self.assertTrue(self.two.transmitting)
        self.two.send(self.packet_two)
        self.step()
        self.assertEqual(self.step()[0], [self.packet_two])

    def test_missing_ack_withholds_readiness_and_disconnect_stops_transmission(self):
        self.drop_ack = True
        for _ in range(6):
            self.step()
        self.assertFalse(self.one.press())
        self.drop_ack = False
        self.step(1.1)
        self.ready()
        self.withheld.clear()
        self.assertTrue(self.one.press())
        self.step()
        self.assertTrue(self.one.transmitting)
        self.clients["one"].disconnect()
        self.step()
        self.assertFalse(self.one.transmitting)
        self.assertFalse(self.one.press())

    def test_request_timeout_releasing_last_frame_when_nothing_sent(self):
        self.ready()
        self.assertTrue(self.one.press())
        topic, stale_grant = self.delayed_control.pop()
        self.now += 1.8
        self.deliver_control(topic, stale_grant)
        self.step()
        self.assertFalse(self.one.transmitting)
        self.assertFalse(self.relay.floors)
        self.assertFalse(self.relay.tails)

    def test_active_talk_resumes_after_receiver_udp_recovers(self):
        self.ready()
        self.withheld.clear()
        self.assertTrue(self.one.press())
        self.step()
        self.one.send(self.packet_one)
        self.step()
        self.assertEqual(self.step()[1], [self.packet_one])

        self.drop_ack_to = self.relay.sessions["two"].endpoint
        for _ in range(45):
            self.one.send(self.packet_one)
            self.step(0.1)
        self.assertIn("UDP 回程超时", self.two.status)

        self.drop_ack_to = None
        for _ in range(20):
            self.one.send(self.packet_two)
            if self.packet_two in self.step(0.1)[1]:
                break
        else:
            self.fail("The receiver did not resume the active talk after UDP recovery")
        self.assertTrue(self.one.transmitting)
        self.assertEqual(self.two.status, "正在接收")


if __name__ == "__main__":
    unittest.main()
