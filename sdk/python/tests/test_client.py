"""Client only: what test_equivalence cannot run for both clients."""

import asyncio
import socket
import time
from decimal import Decimal

import pytest
from fake_engine import FakeEngine, order_event, tick

from tradingplatform import Client, ConnectionClosed, Instrument, NotAccepted, Product, Side, Tick
from tradingplatform._proto.tp.v1 import bus_pb2, session_pb2
from tradingplatform.session import encode_frame

INFY = Instrument("NSE:INFY")
EVENT = session_pb2.Envelope(algo_stopped=bus_pb2.AlgoStopped(deployment_id="d" * 60_000))  # big


class Flooding(socket.socket):
    """An engine that never stops sending events: every recv has more until end (then EOF)."""

    end = 0.0  # time.monotonic() value

    def recv(self, bufsize: int, flags: int = 0) -> bytes:
        return encode_frame(EVENT.SerializeToString()) if time.monotonic() < self.end else b""


def test_reads_while_waiting_with_no_time_limit_and_with_none() -> None:  # poll: <= 2**31 ms
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await asyncio.to_thread(Client.connect, engine.path, "s1", "d1", float("inf"))
            await asyncio.to_thread(client.subscribe, INFY)
            engine.push(session_pb2.Envelope(ticks_dropped=bus_pb2.TicksDropped(count=3)))
            engine.push(session_pb2.Envelope(algo_stopped=bus_pb2.AlgoStopped(deployment_id="d1")))
            tick(engine, INFY, "100")
            with pytest.raises(NotAccepted):  # unknown_order, read after the events (not held)
                await asyncio.to_thread(client.get_order, "e")
            tick(engine, INFY, "101")  # written at once: waiting in the socket
            assert await asyncio.to_thread(client.wait_for_update, None, 0) == {INFY}
            assert client.latest_tick(INFY) == Tick(INFY, Decimal("101"), 1)
            client.close()

    asyncio.run(run())


def test_a_flood_of_events_does_not_keep_a_call_past_its_timeout() -> None:
    ours, theirs = socket.socketpair()
    client = Client("unused", "s1", "d1", 0.2)
    client._sock = flooding = Flooding(fileno=ours.detach())
    flooding.end = time.monotonic() + 5.0  # bounds the test if the call keeps reading
    start = time.monotonic()
    with pytest.raises(ConnectionClosed, match="no reply"):  # timed out, not the end at 5 s
        client.get_order("a")
    assert time.monotonic() - start < 1.0
    client.timeout, start = 5.0, time.monotonic()
    assert client.wait_for_update(timeout=0) == frozenset()  # read about 4 MiB, then returned
    assert list(client.events(timeout=0)) == []  # the same; not held: before the first call
    assert time.monotonic() - start < 1.0
    client.close()
    theirs.close()


def test_events_with_a_timeout() -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await asyncio.to_thread(Client.connect, engine.path, "s1", "d1", 5.0)
            await asyncio.to_thread(client.subscribe, INFY)
            tick(engine, INFY, "99")  # written at once: waiting in the socket
            assert list(client.events(timeout=0)) == []  # read, not held: before the first call
            assert client.latest_tick(INFY) == Tick(INFY, Decimal("99"), 1)
            tick(engine, INFY, "100")
            assert list(client.events(timeout=0)) == [Tick(INFY, Decimal("100"), 1)]
            start = time.monotonic()
            assert await asyncio.to_thread(list, client.events(timeout=0.05)) == []
            assert time.monotonic() - start >= 0.05  # read until the timeout; nothing came
            tick(engine, INFY, "101")
            await asyncio.to_thread(client.subscribe, INFY)  # read with no iterator: still held
            tick(engine, INFY, "102")
            ticks = [Tick(INFY, Decimal(price), 1) for price in ("101", "102")]
            assert list(client.events(timeout=0)) == ticks
            client.close()

    asyncio.run(run())


def test_a_loop_that_breaks_off_stops_holding() -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await asyncio.to_thread(Client.connect, engine.path, "s1", "d1", 5.0)
            await asyncio.to_thread(client.subscribe, INFY)
            await asyncio.to_thread(client.submit, "a", INFY, Side.BUY, 10, Product.INTRADAY)
            client.events_buffer = 2
            assert list(client.events(timeout=0)) == []  # holds from here
            tick(engine, INFY, "1")  # written at once: waiting in the socket
            for _ in client.events(timeout=0):
                break  # the iterator is dropped: closed, so holding stops
            for price in "234":  # more ticks than the buffer holds
                tick(engine, INFY, price)
            assert client.wait_for_update(timeout=0) == {INFY}
            order_event(engine, "a", 2)  # would not fit if still held
            assert client.wait_for_update(timeout=0) == frozenset()
            assert await asyncio.to_thread(client.subscribe, INFY) == (INFY,)  # still connected
            assert engine.closed == 0
            client.close()

    asyncio.run(run())
