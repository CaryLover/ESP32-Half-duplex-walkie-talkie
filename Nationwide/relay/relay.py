"""Run the plaintext MQTT control service and UDP voice relay."""

import asyncio
import json
import logging
import os
from pathlib import Path
import re
import signal
import threading

from core import DEVICE_ID, Relay, TOPIC

log = logging.getLogger(__name__)
RELAY_USER = "_relay"
GROUP = re.compile(r"[a-zA-Z0-9_-]{1,32}")


def load_devices(path: Path) -> dict[str, str]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not data:
        raise ValueError("devices.json must contain an object mapping device IDs to groups")
    for device, group in data.items():
        if (not DEVICE_ID.fullmatch(device) or device == RELAY_USER
                or not isinstance(group, str) or not GROUP.fullmatch(group)):
            raise ValueError(f"Invalid device/group entry: {device!r}")
    return data


class UdpProtocol(asyncio.DatagramProtocol):
    def __init__(self, loop, devices, client):
        self.loop = loop
        self.relay = Relay(devices, self.publish, self.send)
        self.client = client
        self.transport = None

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, address):
        self.relay.datagram(data, address, self.loop.time())

    def error_received(self, error):
        log.debug("UDP send error: %s", error)

    def publish(self, topic, payload, qos):
        self.client.publish(topic, payload, qos, retain=False)

    def send(self, data, address):
        self.transport.sendto(data, address)


async def run():
    import paho.mqtt.client as mqtt

    devices_path = Path(os.environ.get("TALKER_DEVICES", "runtime/devices.json"))
    devices = load_devices(devices_path)
    host = os.environ.get("TALKER_MQTT_HOST", "127.0.0.1")
    mqtt_port = int(os.environ.get("TALKER_MQTT_PORT", "1883"))
    udp_port = int(os.environ.get("TALKER_UDP_PORT", "40100"))
    password = os.environ.get("TALKER_RELAY_PASSWORD")
    if not password:
        raise ValueError("TALKER_RELAY_PASSWORD is required")

    loop = asyncio.get_running_loop()
    uplinks_ready = threading.Event()
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="_talker_relay")
    client.username_pw_set(RELAY_USER, password)
    client.reconnect_delay_set(min_delay=1, max_delay=15)
    client.max_queued_messages_set(128)
    transport, server = await loop.create_datagram_endpoint(
        lambda: UdpProtocol(loop, devices, client),
        local_addr=("0.0.0.0", udp_port),
    )

    def connected(mqtt_client, _data, _flags, reason, _properties):
        uplinks_ready.clear()
        if reason.is_failure:
            log.warning("EMQX connection refused: %s", reason)
            return
        mqtt_client.subscribe(f"{TOPIC}/+/up", qos=1)

    def subscribed(_client, _data, _mid, reasons, _properties):
        if not reasons or any(reason.is_failure for reason in reasons):
            log.error("EMQX refused the device uplink subscription: %s", reasons)
        else:
            uplinks_ready.set()
            log.info("Subscribed to EMQX device uplinks on %s:%d", host, mqtt_port)

    def disconnected(_client, _data, _flags, reason, _properties):
        uplinks_ready.clear()
        log.warning("EMQX disconnected: %s", reason)
        loop.call_soon_threadsafe(server.relay.broker_disconnected)

    def received(_client, _data, message):
        if not message.retain and len(message.payload) in (11, 12, 15, 19):
            loop.call_soon_threadsafe(
                server.relay.control, message.topic, message.payload, loop.time()
            )

    client.on_connect = connected
    client.on_subscribe = subscribed
    client.on_disconnect = disconnected
    client.on_message = received
    client.connect_async(host, mqtt_port, keepalive=15)
    client.loop_start()

    stop = asyncio.Event()
    if os.name != "nt":
        loop.add_signal_handler(signal.SIGTERM, stop.set)
    log.info("UDP relay on port %d, %d provisioned devices", udp_port, len(devices))
    next_report = loop.time() + 60
    try:
        while not stop.is_set():
            try:
                await asyncio.wait_for(stop.wait(), timeout=1)
            except TimeoutError:
                now = loop.time()
                relay = server.relay
                relay.expire(now)
                if now >= next_report:
                    log.info("Sessions=%d ready=%d reconnections=%d forwarded_frames=%d",
                             len(relay.sessions), sum(session.ready(now) for session in relay.sessions.values()),
                             relay.reconnections, relay.forwarded_frames)
                    next_report = now + 60
                if client.is_connected() and not uplinks_ready.is_set():
                    client.subscribe(f"{TOPIC}/+/up", qos=1)
    finally:
        client.disconnect()
        client.loop_stop()
        transport.close()


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        asyncio.run(run())
    except KeyboardInterrupt:
        pass
