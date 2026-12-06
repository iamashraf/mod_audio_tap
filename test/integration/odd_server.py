#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""WebSocket servers that do what test/receiver.py never does, to test the module's handling of them.

Modes:
  noproto  completes the handshake without selecting a subprotocol (the module must refuse it)
  hostile  after the client's start: an unknown message, a binary frame, an oversized message,
           invalid JSON, a stop with a non-string reason, and a fragmented unknown message
  silent   accepts TCP and never answers the handshake (a connect that hangs)
  flood    after the client's start: 100 unknown messages at once
  burst    once --taps clients have sent their start: 20 unknown messages to each, at once
  half     first connection: half a message, then abort; later ones: a stop

Prints "LISTENING <port>" on stderr when ready and a JSON summary on stdout at SIGTERM.
"""
import argparse
import asyncio
import json
import signal
import socket
import ssl
import sys

from websockets.asyncio.server import serve


async def hostile(ws, summary, big):
    async for message in ws:
        summary["received"] += 1
        if isinstance(message, str) and summary["received"] == 1:
            await ws.send(json.dumps({"type": "transcript", "text": "hello"}))
            await ws.send(b"\x00\x01binary")
            await ws.send(json.dumps({"type": "note", "pad": "x" * big}))
            await ws.send("{not json")
            await ws.send(json.dumps({"type": "stop", "reason": 5}))
            await ws.send(iter(['{"type":"fra', 'gmented"}']))
            summary["sent"] = 6


async def flood(ws, summary):
    async for message in ws:
        summary["received"] += 1
        if isinstance(message, str) and summary["received"] == 1:
            for i in range(100):
                await ws.send(json.dumps({"type": "note", "n": i}))
            summary["sent"] = 100


async def burst(ws, summary, taps, waiting):
    async for message in ws:
        summary["received"] += 1
        if isinstance(message, str) and ws not in waiting:
            waiting.append(ws)
            if len(waiting) == taps:
                for i in range(20):
                    for other in waiting:
                        await other.send(json.dumps({"type": "note", "n": i}))
                summary["sent"] = 20 * taps


async def half(ws, summary):
    await ws.recv()
    if summary["connections"] > 1:
        await ws.send(json.dumps({"type": "stop"}))
        async for _ in ws:
            summary["received"] += 1
        return

    async def parts():
        yield '{"type":"no'
        await asyncio.sleep(0.5)
        ws.transport.abort()
        yield 'te"}'

    await ws.send(parts())


async def main(args):
    waiting = []
    summary = {"connections": 0, "received": 0, "sent": 0}
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(sig, stop.set)
    context = None
    if args.cert:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(args.cert, args.key)
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", args.port))

    if args.mode == "silent":
        sock.listen(16)
        sock.setblocking(False)
        held = []
        print(f"LISTENING {sock.getsockname()[1]}", file=sys.stderr, flush=True)
        while not stop.is_set():
            try:
                conn, _ = sock.accept()
                held.append(conn)
                summary["connections"] += 1
            except BlockingIOError:
                await asyncio.sleep(0.05)
        print(json.dumps(summary), flush=True)
        return

    async def handler(ws):
        summary["connections"] += 1
        if args.mode == "hostile":
            await hostile(ws, summary, args.big)
        elif args.mode == "flood":
            await flood(ws, summary)
        elif args.mode == "burst":
            await burst(ws, summary, args.taps, waiting)
        elif args.mode == "half":
            await half(ws, summary)
        else:
            async for _ in ws:
                summary["received"] += 1

    subprotocols = None if args.mode == "noproto" else ["audio-tap.v1"]
    async with serve(handler, sock=sock, ssl=context, subprotocols=subprotocols, compression=None,
                     max_size=None, ping_interval=None) as server:
        print(f"LISTENING {server.sockets[0].getsockname()[1]}", file=sys.stderr, flush=True)
        await stop.wait()
    print(json.dumps(summary), flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--mode", choices=("noproto", "hostile", "silent", "flood", "burst", "half"), required=True)
    p.add_argument("--taps", type=int, default=30, help="burst: clients to wait for")
    p.add_argument("--port", type=int, default=0)
    p.add_argument("--cert")
    p.add_argument("--key")
    p.add_argument("--big", type=int, default=70000, help="size of the oversized message")
    asyncio.run(main(p.parse_args()))
