"""Transport-independent control and UDP relay state."""

from dataclasses import dataclass
from enum import IntEnum
import logging
import re
import secrets
import struct

TOPIC = "talker/v1"
DEVICE_ID = re.compile(r"[a-zA-Z0-9_-]{1,32}")
CONTROL = struct.Struct("!BBB8s")
UDP = struct.Struct("!2sBB16s")
NUMBER = struct.Struct("!I")
NUMBERS = struct.Struct("!II")
VERSION = 1
CURRENT_VERSION = 2
VOICE_BYTES = 167
CONTROL_TTL = 8.0
ENDPOINT_TTL = 5.0
FIRST_VOICE_TTL = 1.5
FLOOR_IDLE_TTL = 0.8
TAIL_TTL = 0.16
NO_FRAME = 0xFFFFFFFF
REORDER_WINDOW = 32
TOKEN_BYTES = 16
RATE = 65
BURST_FRAMES = 10
log = logging.getLogger(__name__)


class Control(IntEnum):
    HELLO = 1
    WELCOME = 2
    PTT_REQUEST = 3
    PTT_RELEASE = 4
    GRANT = 5
    BUSY = 6
    OFFLINE = 7
    UNREADY = 8
    START = 9
    END = 10


class Media(IntEnum):
    HELLO = 1
    ACK = 2
    VOICE = 3


@dataclass
class Session:
    room: tuple[str, int]
    nonce: bytes
    token: bytes
    last_control: float
    version: int
    endpoint: tuple[str, int] | None = None
    last_probe: float = 0.0
    last_confirmed: float | None = None
    challenge: int = 0
    listening: bool = False
    latest_press: int | None = None
    last_result: Control | None = None

    def udp_ready(self, now: float) -> bool:
        if self.endpoint is None or now - self.last_probe >= ENDPOINT_TTL:
            return False
        if self.version == VERSION:
            return True
        return self.last_confirmed is not None and now - self.last_confirmed < ENDPOINT_TTL

    def ready(self, now: float) -> bool:
        return self.listening and now - self.last_control < CONTROL_TTL and self.udp_ready(now)


@dataclass
class Floor:
    owner: str
    press: int
    talk_id: int
    expires: float
    rate_updated: float
    budget: float = BURST_FRAMES
    last_sequence: int | None = None
    greatest_frame: int | None = None
    seen_frames: int = 0
    last_allowed_frame: int | None = None

    def accept_frame(self, number: int) -> bool:
        if self.last_allowed_frame is not None and number > self.last_allowed_frame:
            return False
        if self.greatest_frame is None:
            self.greatest_frame = number
            self.seen_frames = 1
        elif number > self.greatest_frame:
            advance = min(number - self.greatest_frame, REORDER_WINDOW)
            self.seen_frames = ((self.seen_frames << advance) | 1) & ((1 << REORDER_WINDOW) - 1)
            self.greatest_frame = number
        else:
            distance = self.greatest_frame - number
            if distance >= REORDER_WINDOW or self.seen_frames & (1 << distance):
                return False
            self.seen_frames |= 1 << distance
        return True


class Relay:
    def __init__(self, devices: dict[str, str], publish, send):
        self.devices = devices
        self.publish = publish
        self.send = send
        self.sessions: dict[str, Session] = {}
        self.owners: dict[bytes, str] = {}
        self.floors: dict[tuple[str, int], Floor] = {}
        self.tails: dict[tuple[str, int], Floor] = {}
        self.talk_id = secrets.randbits(32)
        self.registered: set[str] = set()
        self.reconnections = 0
        self.forwarded_frames = 0

    def broker_disconnected(self) -> None:
        self.sessions.clear()
        self.owners.clear()
        self.floors.clear()
        self.tails.clear()

    def update_devices(self, devices: dict[str, str], changed: set[str], now: float) -> None:
        ended = []
        for device in changed:
            session = self.sessions.get(device)
            if session is None:
                continue
            floor = self.floors.get(session.room)
            if floor is not None and floor.owner == device:
                ended.append((session.room, floor))
            self.remove(device)
        self.devices = devices
        for room, floor in ended:
            self.notify(room, floor.owner, Control.END,
                        NUMBERS.pack(floor.talk_id, self.last_frame(floor)), now)

    def remove(self, device: str) -> None:
        session = self.sessions.pop(device)
        del self.owners[session.token]
        floor = self.floors.get(session.room)
        if floor is not None and floor.owner == device:
            del self.floors[session.room]
        tail = self.tails.get(session.room)
        if tail is not None and tail.owner == device:
            del self.tails[session.room]

    def expire(self, now: float) -> None:
        for device, session in tuple(self.sessions.items()):
            if now - session.last_control >= CONTROL_TTL:
                self.remove(device)
        for room, floor in tuple(self.floors.items()):
            if now >= floor.expires or not self.sessions[floor.owner].ready(now):
                del self.floors[room]
                self.notify(room, floor.owner, Control.END,
                            NUMBERS.pack(floor.talk_id, self.last_frame(floor)), now)
        for room, tail in tuple(self.tails.items()):
            if now >= tail.expires:
                del self.tails[room]

    def answer(self, device: str, session: Session, kind: Control, payload: bytes, qos: int) -> None:
        prefix = CONTROL.pack(session.version, kind, session.room[1], session.nonce)
        self.publish(f"{TOPIC}/{device}/down", prefix + payload, qos)

    def peers(self, room: tuple[str, int], owner: str, now: float):
        return ((device, peer) for device, peer in self.sessions.items()
                if device != owner and peer.room == room and peer.ready(now))

    def notify(self, room: tuple[str, int], owner: str, kind: Control, payload: bytes, now: float) -> None:
        for device, peer in self.peers(room, owner, now):
            if peer.version == CURRENT_VERSION:
                self.answer(device, peer, kind, payload, 1)

    @staticmethod
    def last_frame(floor: Floor) -> int:
        return floor.greatest_frame if floor.greatest_frame is not None else NO_FRAME

    def finish_floor(self, session: Session, floor: Floor, last: int, now: float) -> None:
        del self.floors[session.room]
        if session.version == CURRENT_VERSION and last != NO_FRAME:
            floor.last_allowed_frame = last
            floor.expires = now + TAIL_TTL
            self.tails[session.room] = floor
        self.notify(session.room, floor.owner, Control.END, NUMBERS.pack(floor.talk_id, last), now)

    def control(self, topic: str, payload: bytes, now: float) -> None:
        parts = topic.split("/")
        if len(parts) != 4 or parts[:2] != ["talker", "v1"] or parts[3] != "up":
            return
        device = parts[2]
        if device not in self.devices or len(payload) < CONTROL.size:
            return
        version, kind, channel, nonce = CONTROL.unpack_from(payload)
        if (version not in (VERSION, CURRENT_VERSION) or not 1 <= channel <= 6
                or (version == CURRENT_VERSION and channel != 1)):
            return
        self.expire(now)
        room = self.devices[device], channel
        session = self.sessions.get(device)
        body = payload[CONTROL.size:]
        valid_hello = not body if version == VERSION else body in (b"\x00", b"\x01")
        if kind == Control.HELLO and valid_hello:
            if (session is None or session.nonce != nonce or session.room != room
                    or session.version != version):
                if session is not None:
                    self.remove(device)
                token = secrets.token_bytes(TOKEN_BYTES)
                session = Session(room, nonce, token, now, version)
                self.sessions[device] = session
                self.owners[token] = device
                if device in self.registered:
                    self.reconnections += 1
                self.registered.add(device)
                log.info("Device registered: %s, group=%s, channel=%d", device, *room)
            session.last_control = now
            session.listening = version == VERSION or body == b"\x01"
            peer_state = bytes((any(self.peers(room, device, now)),)) if version == CURRENT_VERSION else b""
            self.answer(device, session, Control.WELCOME, session.token + peer_state, 0)
            return
        if session is None or session.room != room or session.nonce != nonce or session.version != version:
            return
        if kind == Control.OFFLINE and version == CURRENT_VERSION and not body:
            floor = self.floors.get(room)
            if floor is not None and floor.owner == device:
                self.notify(room, device, Control.END, NUMBERS.pack(floor.talk_id, self.last_frame(floor)), now)
            self.remove(device)
            return
        if kind not in (Control.PTT_REQUEST, Control.PTT_RELEASE):
            return
        release_with_frame = kind == Control.PTT_RELEASE and version == CURRENT_VERSION
        if len(body) != (NUMBERS.size if release_with_frame else NUMBER.size):
            return
        press, = NUMBER.unpack_from(body)
        if press == 0:
            return
        floor = self.floors.get(room)
        held = floor is not None and floor.owner == device and floor.press == press
        previous = session.latest_press
        newer = previous is None or 0 < ((press - previous) & 0xFFFFFFFF) < 0x80000000
        if kind == Control.PTT_RELEASE:
            if newer:
                session.latest_press = press
            if newer or press == previous:
                session.last_result = Control.BUSY
            if held:
                last = NUMBER.unpack_from(body, NUMBER.size)[0] if release_with_frame else self.last_frame(floor)
                self.finish_floor(session, floor, last, now)
            return
        if newer:
            session.latest_press = press
            if floor is not None:
                session.last_result = Control.BUSY
            elif version == CURRENT_VERSION and (not session.ready(now) or not any(self.peers(room, device, now))):
                session.last_result = Control.UNREADY
            elif session.ready(now):
                self.talk_id = (self.talk_id + 1) & 0xFFFFFFFF
                floor = Floor(device, press, self.talk_id, now + FIRST_VOICE_TTL, now)
                self.floors[room] = floor
                self.tails.pop(room, None)
                held = True
                session.last_result = Control.GRANT
                self.notify(room, device, Control.START, NUMBER.pack(floor.talk_id), now)
        result = Control.GRANT if held else Control.BUSY
        if not held and press == session.latest_press and session.last_result == Control.UNREADY:
            result = Control.UNREADY
        response = NUMBER.pack(press)
        if held and version == CURRENT_VERSION:
            response += NUMBER.pack(floor.talk_id)
        self.answer(device, session, result, response, 1)

    def datagram(self, data: bytes, address: tuple[str, int], now: float) -> None:
        if len(data) < UDP.size:
            return
        magic, version, kind, token = UDP.unpack_from(data)
        device = self.owners.get(token)
        if magic != b"TK" or device is None:
            return
        session = self.sessions[device]
        if version != session.version:
            return
        if now - session.last_control >= CONTROL_TTL:
            self.remove(device)
            return
        header_size = UDP.size
        if kind == Media.HELLO and len(data) == header_size + (NUMBERS.size if version == CURRENT_VERSION else 0):
            answer = UDP.pack(b"TK", version, Media.ACK, token)
            if version == CURRENT_VERSION:
                probe, confirmed = NUMBERS.unpack_from(data, header_size)
                if address != session.endpoint:
                    session.last_confirmed = None
                elif confirmed != 0 and confirmed == session.challenge:
                    session.last_confirmed = now
                session.challenge = secrets.randbits(32) or 1
                answer += NUMBERS.pack(probe, session.challenge)
            session.endpoint = address
            session.last_probe = now
            self.send(answer, address)
            return
        extra = NUMBERS.size if version == CURRENT_VERSION else NUMBER.size
        if (kind != Media.VOICE or len(data) != header_size + extra + VOICE_BYTES
                or address != session.endpoint or not session.ready(now)):
            return
        floor = self.floors.get(session.room)
        if floor is None and version == CURRENT_VERSION:
            floor = self.tails.get(session.room)
        if floor is None or floor.owner != device or now >= floor.expires:
            return
        voice = data[header_size + extra:]
        if voice[:2] != b"W\x01" or voice[6] > 88:
            return
        if version == CURRENT_VERSION:
            talk, frame = NUMBERS.unpack_from(data, header_size)
            if talk != floor.talk_id or frame == NO_FRAME:
                return
        else:
            press, = NUMBER.unpack_from(data, header_size)
            if floor.press != press or voice[2] != session.room[1]:
                return
            delta = 0 if floor.last_sequence is None else (voice[3] - floor.last_sequence) & 255
            if floor.last_sequence is not None and not 0 < delta < 128:
                return
            frame = 0 if floor.greatest_frame is None else floor.greatest_frame + delta
        floor.budget = min(BURST_FRAMES, floor.budget + (now - floor.rate_updated) * RATE)
        floor.rate_updated = now
        if floor.budget < 1 or not floor.accept_frame(frame):
            return
        floor.budget -= 1
        floor.last_sequence = voice[3]
        if floor.last_allowed_frame is None:
            floor.expires = now + FLOOR_IDLE_TTL
        for _, peer in self.peers(session.room, device, now):
            header = UDP.pack(b"TK", peer.version, Media.VOICE, peer.token)
            if peer.version == CURRENT_VERSION:
                body = NUMBERS.pack(floor.talk_id, frame) + voice
            else:
                legacy_voice = voice if version == VERSION else voice[:2] + bytes((peer.room[1], frame & 255)) + voice[4:]
                body = NUMBER.pack(floor.talk_id) + legacy_voice
            self.send(header + body, peer.endpoint)
            self.forwarded_frames += 1
