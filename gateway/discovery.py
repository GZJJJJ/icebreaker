"""Find the desktop gateway from the board on the same IPv4 hotspot."""

import asyncio
import logging
import socket

DISCOVERY_PORT = 38765
DISCOVERY_REQUEST = b"ICEBREAKER_DISCOVER_1"
LOG = logging.getLogger("icebreaker.discovery")


class DiscoveryResponder(asyncio.DatagramProtocol):
    def __init__(self, websocket_port):
        self.response = f"ICEBREAKER_GATEWAY_1 {websocket_port}".encode("ascii")

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if data == DISCOVERY_REQUEST:
            self.transport.sendto(self.response, addr)


async def start_discovery(listener, discovery_port=DISCOVERY_PORT):
    transports = []
    for sock in listener.sockets:
        if sock.family != socket.AF_INET:
            continue
        address, websocket_port = sock.getsockname()
        try:
            transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
                lambda: DiscoveryResponder(websocket_port), local_addr=(address, discovery_port)
            )
        except OSError as exc:
            LOG.warning("UDP discovery unavailable on %s:%d (%s). Fixed WebSocket URLs still work.",
                        address, discovery_port, exc)
        else:
            transports.append(transport)
    return transports
