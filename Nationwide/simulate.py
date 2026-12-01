"""A test peer for the nationwide MQTT/UDP protocol."""

import argparse
from getpass import getpass
import math
import os
from queue import Empty, SimpleQueue
import secrets
import socket
import struct
import time
import wave

from relay.core import CONTROL, CURRENT_VERSION, NUMBER, NUMBERS, NO_FRAME, UDP, VOICE_BYTES, Control, Media

SAMPLE_RATE = 16000
FRAME_SAMPLES = 320
FRAME_SECONDS = FRAME_SAMPLES / SAMPLE_RATE
PCM = struct.Struct("<320h")
AUDIO = struct.Struct("<BBBBhB")
INDEX = (-1, -1, -1, -1, 2, 4, 6, 8)
STEP = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37,
    41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
    190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
    20350, 22385, 24623, 27086, 29794, 32767,
)


def apply_code(predictor, index, code):
    step = STEP[index]
    delta = step >> 3
    for bit, shift in ((4, 0), (2, 1), (1, 2)):
        if code & bit:
            delta += step >> shift
    predictor += -delta if code & 8 else delta
    return max(-32768, min(32767, predictor)), max(0, min(88, index + INDEX[code & 7]))


def encode_frame(samples, frame, predictor, index):
    prefix = AUDIO.pack(0x57, 1, 1, frame & 255, predictor, index)
    codes = []
    for sample in samples:
        delta = abs(sample - predictor)
        code = 8 if sample < predictor else 0
        for bit, shift in ((4, 0), (2, 1), (1, 2)):
            step = STEP[index] >> shift
            if delta >= step:
                code |= bit
                delta -= step
        predictor, index = apply_code(predictor, index, code)
        codes.append(code)
    body = bytes(low | high << 4 for low, high in zip(codes[::2], codes[1::2]))
    return prefix + body, predictor, index


def decode_frame(packet):
    magic, version, _, _, predictor, index = AUDIO.unpack_from(packet)
    if (magic, version) != (0x57, 1) or index >= len(STEP):
        return None
    samples = []
    for value in packet[AUDIO.size:]:
        for code in (value & 15, value >> 4):
            predictor, index = apply_code(predictor, index, code)
            samples.append(predictor)
    return PCM.pack(*samples)


def source_frames(filename):
    if filename == "tone":
        frames = (
            tuple(int(6000 * math.sin(2 * math.pi * (440 + 220 * (frame // 25)) * sample / SAMPLE_RATE))
                  for sample in range(frame * FRAME_SAMPLES, (frame + 1) * FRAME_SAMPLES))
            for frame in range(100)
        )
        yield from encoded(frames)
        return
    with wave.open(filename, "rb") as source:
        if (source.getnchannels(), source.getsampwidth(), source.getframerate()) != (1, 2, SAMPLE_RATE):
            raise ValueError("Use a mono, 16-bit PCM WAV at 16000 Hz")
        frames = iter(lambda: source.readframes(FRAME_SAMPLES), b"")
        yield from encoded(PCM.unpack(data.ljust(PCM.size, b"\0")) for data in frames)


def encoded(frames):
    predictor, index = 0, 0
    for number, samples in enumerate(frames):
        packet, predictor, index = encode_frame(samples, number, predictor, index)
        yield packet


class TestPeer:
    def __init__(self, args, mqtt, password, udp):
        self.args = args
        self.udp = udp
        self.incoming = SimpleQueue()
        self.recorded = {}
        self.nonce = secrets.token_bytes(8)
        self.token = None
        self.challenge = 0
        self.probe_id = 0
        self.confirmed = False
        self.online = False
        self.peer_ready = False
        self.press = secrets.randbelow(0xFFFFFFFF) + 1
        self.waiting = False
        self.talk = None
        self.frame = 0
        self.next_frame = 0.0
        self.source = iter(source_frames(args.send)) if args.send else None
        self.up = f"talker/v1/{args.device}/up"
        self.down = f"talker/v1/{args.device}/down"
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=args.device)
        self.client.username_pw_set(args.device, password)
        self.client.on_connect = self.connected
        self.client.on_subscribe = lambda *_: self.incoming.put(True)
        self.client.on_disconnect = lambda *_: self.incoming.put(False)
        self.client.on_message = lambda _client, _data, message: self.incoming.put(message.payload)

    def connected(self, client, _data, _flags, reason, _properties):
        if reason.is_failure:
            print(f"MQTT connection refused: {reason}")
        else:
            client.subscribe(self.down, qos=1)

    def publish(self, kind, body=b"", qos=1):
        packet = CONTROL.pack(CURRENT_VERSION, kind, 1, self.nonce) + body
        return self.client.publish(self.up, packet, qos=qos)

    def process_control(self):
        while True:
            try:
                message = self.incoming.get_nowait()
            except Empty:
                break
            if isinstance(message, bool):
                self.online = message
                if not message:
                    self.nonce = secrets.token_bytes(8)
                    self.token = None
                    self.challenge = 0
                    self.confirmed = False
                    self.peer_ready = False
                    self.waiting = False
                    self.talk = None
                continue
            if len(message) < CONTROL.size:
                continue
            version, kind, room, nonce = CONTROL.unpack_from(message)
            if (version, room, nonce) != (CURRENT_VERSION, 1, self.nonce):
                continue
            body = message[CONTROL.size:]
            if kind == Control.WELCOME and len(body) == 17:
                if self.token != body[:-1]:
                    self.token = body[:-1]
                    self.challenge = 0
                    self.confirmed = False
                    print("MQTT registered")
                ready = bool(body[-1])
                if ready != self.peer_ready:
                    print(f"Peer ready: {ready}")
                self.peer_ready = ready
            elif kind == Control.GRANT and len(body) == 8 and self.waiting:
                request, talk = NUMBERS.unpack(body)
                if request == self.press:
                    self.talk = talk
                    self.waiting = False
                    self.next_frame = time.monotonic()
                    self.frame = 0
                    print("Speech granted")
            elif kind in (Control.BUSY, Control.UNREADY) and self.waiting:
                print("Busy" if kind == Control.BUSY else "Peer not ready")
                self.waiting = False
                self.press = self.press % 0xFFFFFFFF + 1

    def datagram(self, kind, body):
        if self.token is not None:
            self.udp.send(UDP.pack(b"TK", CURRENT_VERSION, kind, self.token) + body)

    def process_udp(self):
        for _ in range(16):
            try:
                packet = self.udp.recv(512)
            except BlockingIOError:
                return
            if len(packet) < UDP.size + NUMBERS.size:
                continue
            magic, version, kind, token = UDP.unpack_from(packet)
            if (magic, version, token) != (b"TK", CURRENT_VERSION, self.token):
                continue
            first, second = NUMBERS.unpack_from(packet, UDP.size)
            if kind == Media.ACK and first == self.probe_id and len(packet) == UDP.size + NUMBERS.size:
                if self.challenge and second and not self.confirmed and not self.args.no_udp_echo:
                    self.confirmed = True
                    print("UDP return path confirmed")
                self.challenge = second
            elif kind == Media.VOICE and len(packet) == UDP.size + NUMBERS.size + VOICE_BYTES:
                if self.args.receive:
                    audio = decode_frame(packet[UDP.size + NUMBERS.size:])
                    if audio is not None:
                        self.recorded.setdefault(first, {}).setdefault(second, audio)

    def transmit(self, now):
        if self.talk is None or now < self.next_frame:
            return
        packet = next(self.source, None)
        if packet is None:
            self.publish(Control.PTT_RELEASE, NUMBERS.pack(self.press, self.frame - 1 if self.frame else NO_FRAME))
            print(f"Sent {self.frame} frames")
            self.talk = None
            self.source = None
            return
        self.datagram(Media.VOICE, NUMBERS.pack(self.talk, self.frame) + packet)
        self.frame += 1
        self.next_frame = max(self.next_frame + FRAME_SECONDS, now)

    def run(self):
        self.client.connect(self.args.host, self.args.mqtt_port, keepalive=10)
        self.client.loop_start()
        started = time.monotonic()
        next_hello = next_probe = next_request = started
        try:
            while (now := time.monotonic()) - started < self.args.seconds:
                self.process_control()
                self.process_udp()
                if self.online and now >= next_hello:
                    self.publish(Control.HELLO, bytes([not self.args.probe_only]), qos=0)
                    next_hello = now + 2
                if self.token is not None and now >= next_probe:
                    self.probe_id += 1
                    echo = 0 if self.args.no_udp_echo else self.challenge
                    self.datagram(Media.HELLO, NUMBERS.pack(self.probe_id, echo))
                    next_probe = now + 1
                if self.source is not None and self.confirmed and self.peer_ready and not self.args.probe_only:
                    if self.talk is None and now >= next_request:
                        if self.waiting:
                            self.publish(Control.PTT_RELEASE, NUMBERS.pack(self.press, NO_FRAME))
                            self.press = self.press % 0xFFFFFFFF + 1
                        self.publish(Control.PTT_REQUEST, NUMBER.pack(self.press))
                        next_request = now + 2
                        self.waiting = True
                self.transmit(now)
                time.sleep(0.005)
        except KeyboardInterrupt:
            pass
        finally:
            if self.online:
                result = self.publish(Control.OFFLINE)
                if result.rc == 0:
                    result.wait_for_publish(timeout=1)
            self.client.disconnect()
            self.client.loop_stop()

    def save(self):
        if not self.args.receive:
            return
        with wave.open(self.args.receive, "wb") as output:
            output.setparams((1, 2, SAMPLE_RATE, 0, "NONE", "not compressed"))
            for talk in self.recorded.values():
                last = -1
                for frame, audio in sorted(talk.items()):
                    output.writeframesraw(bytes(PCM.size * min(3, frame - last - 1)))
                    output.writeframesraw(audio)
                    last = frame
        print(f"Saved {sum(len(talk) for talk in self.recorded.values())} frames to {self.args.receive}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--device", required=True)
    parser.add_argument("--mqtt-port", type=int, default=1883)
    parser.add_argument("--udp-port", type=int, default=40100)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--send", metavar="WAV|tone")
    parser.add_argument("--receive", metavar="WAV")
    parser.add_argument("--probe-only", action="store_true")
    parser.add_argument("--no-udp-echo", action="store_true")
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    try:
        import paho.mqtt.client as mqtt
    except ImportError:
        parser.exit(2, "Install the packages listed in relay/requirements.txt first.\n")
    password = os.environ.get("TALKER_TEST_PASSWORD") or getpass("MQTT test password: ")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.connect((args.host, args.udp_port))
        udp.setblocking(False)
        peer = TestPeer(args, mqtt, password, udp)
        peer.run()
        peer.save()


if __name__ == "__main__":
    main()
