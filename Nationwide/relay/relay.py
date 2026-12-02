"""Run the plaintext MQTT control service and UDP voice relay."""

import asyncio
import logging
import os
from pathlib import Path
import signal
import sqlite3
import threading

from core import Relay, TOPIC
from registry import Registry, RELAY_USER, load_devices

log = logging.getLogger(__name__)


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
    db_path = os.environ.get("TALKER_DB")
    registry = Registry(Path(db_path)) if db_path else None
    if registry:
        registry.initialize(devices_path)
        records = registry.enabled()
        devices = {device: group for device, (group, _) in records.items()}
    else:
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
    next_subscribe = 0
    next_snapshot = 0
    last_ready = None
    registry_available = True
    try:
        while not stop.is_set():
            try:
                await asyncio.wait_for(stop.wait(), timeout=0.5)
            except TimeoutError:
                relay = server.relay
                if registry:
                    try:
                        updated = await asyncio.to_thread(registry.enabled)
                    except sqlite3.Error:
                        if registry_available:
                            log.error("Device registry unavailable, withdrawing remote sessions")
                        registry_available = False
                        updated = {}
                    else:
                        if not registry_available:
                            log.info("Device registry available again")
                        registry_available = True
                    if updated != records:
                        changed = {device for device, value in records.items() if updated.get(device) != value}
                        relay.update_devices({device: group for device, (group, _) in updated.items()},
                                             changed, loop.time())
                        log.info("Device registry updated: enabled=%d, invalidated=%d", len(updated), len(changed))
                        records = updated
                now = loop.time()
                relay.expire(now)
                if registry and registry_available:
                    ready = {device: records[device][1] for device, session in relay.sessions.items()
                             if session.ready(now) and uplinks_ready.is_set()}
                    if now >= next_snapshot or ready != last_ready:
                        try:
                            await asyncio.to_thread(registry.record_readiness, ready)
                        except sqlite3.Error:
                            log.warning("Could not publish relay status to the device registry")
                        else:
                            last_ready = ready
                            next_snapshot = now + 2
                if now >= next_report:
                    log.info("Sessions=%d ready=%d reconnections=%d forwarded_frames=%d",
                             len(relay.sessions), sum(session.ready(now) for session in relay.sessions.values()),
                             relay.reconnections, relay.forwarded_frames)
                    next_report = now + 60
                if now >= next_subscribe and client.is_connected() and not uplinks_ready.is_set():
                    client.subscribe(f"{TOPIC}/+/up", qos=1)
                    next_subscribe = now + 1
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
