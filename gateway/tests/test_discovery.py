import asyncio
import socket

import pytest
from websockets.asyncio.server import serve

from discovery import DISCOVERY_REQUEST, start_discovery


@pytest.mark.asyncio
async def test_discovery_uses_actual_websocket_port_and_requires_exact_query():
    loop = asyncio.get_running_loop()
    async with serve(lambda ws: ws.close(), "127.0.0.1", 0) as listener:
        transport, = await start_discovery(listener, discovery_port=0)
        try:
            addr = transport.get_extra_info("sockname")
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.setblocking(False)
                await loop.sock_sendto(client, b"unrelated", addr)
                await loop.sock_sendto(client, DISCOVERY_REQUEST, addr)
                response, sender = await asyncio.wait_for(loop.sock_recvfrom(client, 128), 1)
                assert sender == addr
                assert response == f"ICEBREAKER_GATEWAY_1 {listener.sockets[0].getsockname()[1]}".encode()
                with pytest.raises(TimeoutError):
                    await asyncio.wait_for(loop.sock_recvfrom(client, 128), 0.05)
        finally:
            transport.close()
