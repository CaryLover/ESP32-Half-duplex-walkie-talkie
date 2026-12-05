"""Live transport for the nationwide MQTT/UDP relay."""

from dataclasses import dataclass, field
from queue import Empty, SimpleQueue
import secrets
import socket
from typing import Literal, NamedTuple

from relay.core import (
    CONTROL, CONTROL_TTL, CURRENT_VERSION, DEVICE_ID, ENDPOINT_TTL, FIRST_VOICE_TTL,
    FLOOR_IDLE_TTL, NO_FRAME, NUMBER, NUMBERS, REORDER_WINDOW, TAIL_TTL, TOKEN_BYTES,
    TOPIC, UDP, VOICE_BYTES, Control, Media,
)
from simulate import AUDIO, STEP

HELLO_INTERVAL = 2.0
PROBE_INTERVAL = 1.0
WELCOME_TIMEOUT = CONTROL_TTL - HELLO_INTERVAL
UDP_TIMEOUT = ENDPOINT_TTL - PROBE_INTERVAL
REQUEST_TIMEOUT = 1.8
REORDER_WAIT = 0.04
TAIL_WAIT = TAIL_TTL + 0.02
NOTICE_DURATION = 2.0
CHANNEL = 1
MEDIA_PREFIX = UDP.size + NUMBERS.size


class RadioState(NamedTuple):
    phase: Literal["offline", "connecting", "closing", "error", "ready", "alone",
                   "requesting", "tx", "rx", "notice"]
    detail: str = ""


def valid_voice(packet: bytes) -> bool:
    return (len(packet) == VOICE_BYTES and packet[:2] == b"W\x01"
            and packet[AUDIO.size - 1] < len(STEP))


@dataclass
class IncomingTalk:
    expires: float
    frames: dict[int, bytes] = field(default_factory=dict)
    next_frame: int = 0
    gap_deadline: float | None = None
    last_frame: int | None = None

    def add(self, frame: int, packet: bytes, now: float) -> None:
        if frame < self.next_frame or frame in self.frames:
            return
        if self.last_frame is not None and (frame > self.last_frame or now >= self.expires):
            return
        if frame >= self.next_frame + REORDER_WINDOW:
            self.frames.clear()
            self.next_frame = frame
            self.gap_deadline = None
        self.frames[frame] = packet
        if self.last_frame is None:
            self.expires = now + FLOOR_IDLE_TTL

    def end(self, last_frame: int, now: float) -> None:
        if self.last_frame is not None:
            return
        self.last_frame = -1 if last_frame == NO_FRAME else last_frame
        self.expires = now + TAIL_WAIT
        self.frames = {frame: packet for frame, packet in self.frames.items()
                       if frame <= self.last_frame}

    def suspend(self, now: float) -> None:
        if self.frames:
            self.next_frame = max(self.frames) + 1
            self.frames.clear()
        self.gap_deadline = None
        self.expires = min(self.expires, now)

    def active(self, now: float) -> bool:
        return now < self.expires and (self.last_frame is None or self.next_frame <= self.last_frame)

    def drain(self, now: float) -> list[bytes]:
        packets = []
        while self.frames:
            packet = self.frames.pop(self.next_frame, None)
            if packet is not None:
                packets.append(packet)
                self.next_frame += 1
                self.gap_deadline = None
                continue
            if self.gap_deadline is None:
                self.gap_deadline = now + REORDER_WAIT
            if now < min(self.gap_deadline, self.expires):
                break
            self.next_frame = min(self.frames)
        return packets


class Remote:
    """Paho owns MQTT I/O. The audio worker owns protocol state and UDP I/O."""

    def __init__(self, host: str, mqtt_port: int, udp_port: int, device: str, password: str):
        import paho.mqtt.client as mqtt

        if DEVICE_ID.fullmatch(device) is None:
            raise ValueError("远距设备账号须由 1 至 32 个英文字母、数字、下划线或连字符组成")

        self._closed = False
        self._now = 0.0
        self._events: SimpleQueue = SimpleQueue()
        self._up = f"{TOPIC}/{device}/up"
        self._down = f"{TOPIC}/{device}/down"
        self._connected = False
        self._subscribed = False
        self._subscription_id: int | None = None
        self._next_subscribe = 0.0
        self._mqtt_status = "正在连接 MQTT"
        self._press_id = 0
        self._press: int | None = None
        self._outgoing_talk: int | None = None
        self._outgoing_frame = 0
        self._outgoing_last = NO_FRAME
        self._outgoing_deadline = 0.0
        self._notice = ""
        self._notice_deadline = 0.0
        self._reset_session()

        self._client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=device)
        self._client.username_pw_set(device, password)
        self._client.connect_timeout = 3.0
        self._client.reconnect_delay_set(min_delay=1, max_delay=15)
        self._client.max_queued_messages_set(32)
        self._client.on_connect = self._on_connect
        self._client.on_connect_fail = lambda *_: self._events.put(("connect_failed", None))
        self._client.on_disconnect = lambda *_: self._events.put(("disconnect", None))
        self._client.on_subscribe = self._on_subscribe
        self._client.on_message = self._on_message

        self._udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            self._udp.connect((host, udp_port))
            self._udp.setblocking(False)
            self._client.connect_async(host, mqtt_port, keepalive=10)
            self._client.loop_start()
        except Exception:
            self._udp.close()
            raise

    def _on_connect(self, _client, _data, _flags, reason, _properties) -> None:
        self._events.put(("refused" if reason.is_failure else "connect", None))

    def _on_subscribe(self, _client, _data, mid, reasons, _properties) -> None:
        self._events.put(("subscribe", (mid, bool(reasons) and not any(r.is_failure for r in reasons))))

    def _on_message(self, _client, _data, message) -> None:
        if (message.topic == self._down and not message.retain
                and CONTROL.size <= len(message.payload) <= CONTROL.size + TOKEN_BYTES + 1):
            self._events.put(("control", message.payload))

    def _reset_session(self) -> None:
        self._nonce = secrets.token_bytes(8)
        self._token: bytes | None = None
        self._token_at = float("-inf")
        self._welcome_at = float("-inf")
        self._hello_at = self._now
        self._next_hello = self._now
        self._probe_id = 0
        self._probe_at = float("-inf")
        self._awaiting_ack = False
        self._probe_echo = 0
        self._challenge = 0
        self._udp_at = float("-inf")
        self._next_probe = self._now
        self._peer_ready = False
        self._press = None
        self._outgoing_talk = None
        self._latest_talk: int | None = None
        self._incoming: IncomingTalk | None = None

    def _publish(self, kind: Control, body: bytes = b"", qos: int = 1):
        payload = CONTROL.pack(CURRENT_VERSION, kind, CHANNEL, self._nonce) + body
        return self._client.publish(self._up, payload, qos=qos)

    def _datagram(self, kind: Media, body: bytes) -> bool:
        if self._token is None:
            return False
        data = UDP.pack(b"TK", CURRENT_VERSION, kind, self._token) + body
        try:
            return self._udp.send(data) == len(data)
        except OSError:
            return False

    @property
    def _ready(self) -> bool:
        return (not self._closed and self._subscribed and self._token is not None
                and self._now - self._welcome_at < WELCOME_TIMEOUT
                and self._now - self._udp_at < UDP_TIMEOUT)

    @property
    def transmitting(self) -> bool:
        return (self._ready and self._outgoing_talk is not None
                and self._now < self._outgoing_deadline)

    @property
    def state(self) -> RadioState:
        if self._closed:
            return RadioState("offline", "远距连接已关闭")
        if not self._subscribed:
            return RadioState("connecting", self._mqtt_status)
        if self._token is None:
            detail = "中继登记超时，正在重试" if self._now - self._hello_at >= WELCOME_TIMEOUT else "正在登记中继"
            return RadioState("connecting", detail)
        if not self._ready:
            detail = "UDP 回程超时，正在重试" if self._now - self._token_at >= UDP_TIMEOUT else "正在确认 UDP 回程"
            return RadioState("connecting", detail)
        if self.transmitting:
            return RadioState("tx", "正在发射")
        if self._incoming is not None and self._incoming.active(self._now):
            return RadioState("rx", "正在接收")
        if self._press is not None:
            return RadioState("requesting", "正在申请远距话权")
        if self._now < self._notice_deadline:
            return RadioState("notice", self._notice)
        if self._peer_ready:
            return RadioState("ready", "远距已就绪")
        return RadioState("alone", "远距已就绪，暂无在线对端")

    @property
    def status(self) -> str:
        return self.state.detail

    def _show_notice(self, message: str) -> None:
        self._notice = message
        self._notice_deadline = self._now + NOTICE_DURATION

    def press(self) -> bool:
        if not self._ready or self._press is not None:
            return False
        if (self._incoming is not None and self._incoming.last_frame is None
                and self._incoming.active(self._now)):
            self._show_notice("频道正忙")
            return False
        self._press_id = self._press_id % NO_FRAME + 1
        self._press = self._press_id
        self._outgoing_last = NO_FRAME
        self._outgoing_deadline = self._now + REQUEST_TIMEOUT
        if self._publish(Control.PTT_REQUEST, NUMBER.pack(self._press)).rc == 0:
            return True
        self.release()
        self._show_notice("远距话权申请发送失败")
        return False

    def release(self) -> None:
        press, self._press = self._press, None
        self._outgoing_talk = None
        if press is not None and self._subscribed:
            self._publish(Control.PTT_RELEASE, NUMBERS.pack(press, self._outgoing_last))

    def send(self, packet: bytes) -> None:
        talk = self._outgoing_talk
        if talk is None or not self.transmitting or not valid_voice(packet):
            return
        frame = self._outgoing_frame
        if self._datagram(Media.VOICE, NUMBERS.pack(talk, frame) + packet):
            self._outgoing_last = frame
            self._outgoing_deadline = self._now + FLOOR_IDLE_TTL
        self._outgoing_frame += 1

    def _select_incoming(self, talk: int) -> IncomingTalk | None:
        if self._latest_talk is not None:
            difference = (talk - self._latest_talk) & NO_FRAME
            if difference == 0:
                return self._incoming
            if difference >= 0x80000000:
                return None
        if self._outgoing_talk is not None:
            self.release()
        self._latest_talk = talk
        self._incoming = IncomingTalk(self._now + FIRST_VOICE_TTL)
        return self._incoming

    def _read_control(self, payload: bytes) -> None:
        version, kind, channel, nonce = CONTROL.unpack_from(payload)
        if (version, channel, nonce) != (CURRENT_VERSION, CHANNEL, self._nonce):
            return
        body = payload[CONTROL.size:]
        if kind == Control.WELCOME and len(body) == TOKEN_BYTES + 1 and body[-1] in (0, 1):
            token = body[:TOKEN_BYTES]
            if self._token is not None and self._token != token:
                self._reset_session()
                return
            if self._token is None:
                self._token_at = self._now
            self._token = token
            self._welcome_at = self._now
            self._peer_ready = bool(body[-1])
        elif self._token is not None and kind == Control.START and len(body) == NUMBER.size:
            self._select_incoming(NUMBER.unpack(body)[0])
        elif self._token is not None and kind == Control.END and len(body) == NUMBERS.size:
            talk, last = NUMBERS.unpack(body)
            incoming = self._select_incoming(talk)
            if incoming is not None:
                incoming.end(last, self._now)
        elif (self._ready and self._press is not None and self._outgoing_talk is None
              and self._now < self._outgoing_deadline):
            self._read_press_response(kind, body)

    def _read_press_response(self, kind: int, body: bytes) -> None:
        if kind == Control.GRANT and len(body) == NUMBERS.size:
            press, talk = NUMBERS.unpack(body)
            if press == self._press:
                if self._latest_talk is not None and not 0 < ((talk - self._latest_talk) & NO_FRAME) < 0x80000000:
                    self.release()
                    return
                self._outgoing_talk = talk
                self._outgoing_frame = 0
                self._outgoing_deadline = self._now + FIRST_VOICE_TTL
                self._latest_talk = talk
                self._incoming = None
        elif kind in (Control.BUSY, Control.UNREADY) and len(body) == NUMBER.size:
            if NUMBER.unpack(body)[0] == self._press:
                self._press = None
                self._show_notice("频道正忙" if kind == Control.BUSY else "对端尚未就绪")

    def _read_mqtt(self) -> None:
        for _ in range(64):
            try:
                event, value = self._events.get_nowait()
            except Empty:
                return
            if event == "control":
                if self._subscribed:
                    self._read_control(value)
            elif event == "subscribe":
                mid, success = value
                if self._connected and mid == self._subscription_id:
                    self._subscribed = success
                    self._hello_at = self._now
                    self._mqtt_status = "MQTT 订阅失败，正在重试"
            else:
                self._connected = event == "connect"
                self._subscribed = False
                self._subscription_id = None
                self._next_subscribe = self._now
                self._mqtt_status = {
                    "connect": "正在订阅 MQTT",
                    "refused": "MQTT 拒绝连接，请检查账号与密码",
                    "disconnect": "MQTT 已断开，正在重连",
                    "connect_failed": "MQTT 连接失败，正在重试",
                }[event]
                self._reset_session()

    def _read_udp(self) -> None:
        for _ in range(64):
            try:
                data = self._udp.recv(MEDIA_PREFIX + VOICE_BYTES + 1)
            except OSError:
                return
            if self._token is None or len(data) < MEDIA_PREFIX:
                continue
            magic, version, kind, token = UDP.unpack_from(data)
            if (magic, version, token) != (b"TK", CURRENT_VERSION, self._token):
                continue
            first, second = NUMBERS.unpack_from(data, UDP.size)
            if kind == Media.ACK and len(data) == MEDIA_PREFIX:
                if (self._awaiting_ack and first == self._probe_id and second != 0
                        and self._now - self._probe_at < PROBE_INTERVAL):
                    self._awaiting_ack = False
                    if self._probe_echo:
                        self._udp_at = self._probe_at
                    else:
                        self._next_probe = self._now
                    self._challenge = second
            elif kind == Media.VOICE and self._ready and second != NO_FRAME:
                packet = data[MEDIA_PREFIX:]
                if valid_voice(packet):
                    incoming = self._select_incoming(first)
                    if incoming is not None:
                        incoming.add(second, packet, self._now)

    def _poll_registration(self) -> None:
        if self._connected and not self._subscribed and self._now >= self._next_subscribe:
            result, mid = self._client.subscribe(self._down, qos=1)
            self._subscription_id = mid if result == 0 else None
            self._next_subscribe = self._now + HELLO_INTERVAL
            if result != 0:
                self._mqtt_status = "MQTT 订阅失败，正在重试"
        if self._subscribed and self._now >= self._next_hello:
            self._publish(Control.HELLO, b"\x01", qos=0)
            self._next_hello = self._now + HELLO_INTERVAL
        if self._token is not None and self._now >= self._next_probe:
            self._probe_id = self._probe_id % NO_FRAME + 1
            self._probe_echo, self._challenge = self._challenge, 0
            self._probe_at = self._now
            self._awaiting_ack = self._datagram(Media.HELLO, NUMBERS.pack(self._probe_id, self._probe_echo))
            self._next_probe = self._now + PROBE_INTERVAL

    def tick(self, now: float) -> list[bytes]:
        if self._closed:
            return []
        self._now = now
        if self._token is not None and now - self._welcome_at >= WELCOME_TIMEOUT:
            self.release()
            self._reset_session()
        if self._press is not None and now >= self._outgoing_deadline:
            self._show_notice("远距话权申请超时" if self._outgoing_talk is None else "远距话权已结束")
            self.release()

        self._read_mqtt()
        self._read_udp()
        self._poll_registration()
        if not self._ready:
            self.release()
            if self._incoming is not None:
                self._incoming.suspend(now)
            return []
        return self._incoming.drain(now) if self._incoming is not None else []

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            if self._subscribed:
                receipt = self._publish(Control.OFFLINE)
                if receipt.rc == 0:
                    receipt.wait_for_publish(timeout=0.25)
        finally:
            self._udp.close()
            self._client.disconnect()
            self._client.loop_stop()
