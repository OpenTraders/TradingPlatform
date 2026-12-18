"""One scenario suite for both clients: each test runs once with Client (sync) and AsyncClient."""

import asyncio
from decimal import Decimal
from typing import Any

import pytest
from fake_engine import BIG, FakeEngine, Script, finish, order_event, position_view, tick

from tradingplatform import (
    AlgoStopped,
    AsyncClient,
    Client,
    ConnectionClosed,
    ErrorCode,
    Fill,
    Instrument,
    ModifyStatus,
    NotAccepted,
    Order,
    OrderStatus,
    OrderType,
    OutcomeUnknown,
    Position,
    Product,
    Purpose,
    Side,
    Tick,
    TicksDropped,
    session,
)
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2

INFY, TCS = Instrument("NSE:INFY"), Instrument("NSE:TCS")
LIMIT = INFY, Side.BUY, 10, Product.INTRADAY, OrderType.LIMIT


class Adapter:
    """Either client, every call awaited (a Client's in a thread) and bounded: a hang fails fast."""

    def __init__(self, kind: type[Client | AsyncClient]) -> None:
        self.kind: Any = kind
        self.client: Any = None

    async def __call__(self, name: str, *args: object, **kwargs: object) -> Any:  # noqa: ANN401
        method = getattr(self.client or self.kind, name)
        async with asyncio.timeout(10):
            if self.kind is Client:
                return await asyncio.to_thread(method, *args, **kwargs)
            return await method(*args, **kwargs)

    async def connect(self, *args: object, timeout: float = 5.0) -> None:
        self.client = None
        self.client = await self("connect", *args, timeout=timeout)

    async def read_to_end(self) -> None:
        """Until AsyncClient's read task has read the end of stream; a Client reads in its call."""
        if self.kind is AsyncClient:
            async with asyncio.timeout(1):
                await self.client._task

    async def next(self, events: Any) -> Any:  # noqa: ANN401
        """The next event of an events() iterator (a Client's read in a thread), bounded."""
        async with asyncio.timeout(10):
            if self.kind is Client:
                held = [events]  # the thread's call may outlive the result: hold it apart
                try:
                    return await asyncio.to_thread(lambda: next(held[0]))
                finally:
                    held.clear()  # so a del of the caller's last reference closes it at once
            return await anext(events)

    async def aclose(self, events: Any) -> None:  # noqa: ANN401
        """Closes an events() iterator."""
        await (asyncio.to_thread(events.close) if self.kind is Client else events.aclose())

    async def read(self, instrument: Instrument, price: str) -> None:
        """Until the client has read instrument's tick at price (a Client: in the call running)."""
        expected = Decimal(price)
        async with asyncio.timeout(1):
            while getattr(self.client.latest_tick(instrument), "last_price", None) != expected:
                await asyncio.sleep(0.001)


@pytest.fixture(params=[Client, AsyncClient], ids=["sync", "async"])
def client(request: pytest.FixtureRequest) -> Adapter:
    return Adapter(request.param)


def test_submit_get_order_and_close_position(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            order = await client("submit", "entry-1", *LIMIT, price=Decimal("100.05"))
            assert (order.status, order.engine_order_id) == (OrderStatus.WORKING, 1)
            assert await client("get_order", "entry-1") == await client("get_order", 1) == order
            close = await client("close_position", "exit-1", INFY, Side.SELL, Product.INTRADAY)
            assert (close.purpose, close.order_type) == (Purpose.CLOSE, OrderType.MARKET)
            assert not engine.requests[-1].submit_order.HasField("quantity")  # full position
            await client("close")

    asyncio.run(run())


def test_modify_and_cancel(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("submit", "entry-1", *LIMIT, price=Decimal("100.05"))
            result = await client("modify", 1, "move-1", price=Decimal("101.50"))
            assert (result.order.price, result.order.quantity) == (Decimal("101.5"), 10)
            assert result.action.status is ModifyStatus.CONFIRMED
            order = (await client("modify", 1, "move-2", quantity=20)).order
            assert (order.quantity, order.price) == (20, Decimal("101.5"))
            again = await client("modify", 1, "move-1", price=Decimal("101.50"))
            assert (again.action.request_key, again.order.last_modify.request_key) == (
                "move-1",
                "move-2",
            )
            assert (await client("cancel", 1)).status is OrderStatus.CANCELLED
            await client("close")

    asyncio.run(run())


def test_key_conflict_and_busy_are_not_accepted(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({"b": [Script.BUSY]}) as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("submit", "entry-1", *LIMIT, price=Decimal("100.05"))
            refusals = [("entry-1", 20, ErrorCode.KEY_CONFLICT), ("b", 10, ErrorCode.BUSY)]
            for key, quantity, code in refusals:
                with pytest.raises(NotAccepted) as refused:
                    await client("submit", key, INFY, Side.BUY, quantity, Product.INTRADAY)
                assert refused.value.code is code
            order = await client("submit", "b", INFY, Side.BUY, 10, Product.INTRADAY)  # again
            assert order.status is OrderStatus.WORKING
            assert engine.submits == {"entry-1": 2, "b": 2}
            await client("close")

    asyncio.run(run())


def test_timeout_raises_and_never_resends(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({"entry-1": Script.NEVER, "g": Script.NEVER}) as engine:
            await client.connect(engine.path, "s1", "d1", timeout=0.05)
            with pytest.raises(OutcomeUnknown) as lost:
                await client("submit", "entry-1", INFY, Side.BUY, 10, Product.INTRADAY)
            assert lost.value.request_key == "entry-1"
            with pytest.raises(ConnectionClosed):
                await client("get_order", "g")
            client.client.timeout = 5.0
            order = await client("get_order", lost.value.request_key)  # still connected
            assert order.status is OrderStatus.WORKING
            assert engine.submits == {"entry-1": 1}
            assert len([r for r in engine.requests if r.get_order.request_key == "g"]) == 1
            await client("close")

    asyncio.run(run())


def test_engine_not_reading(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({"s": Script.STALL}) as engine:
            await client.connect(engine.path, "s1", "d1", timeout=0.1)
            with pytest.raises(ConnectionClosed):
                await client("get_order", "s")  # the engine stops reading
            for _ in range(20):  # until the socket's buffers are full too
                with pytest.raises(ConnectionClosed) as big:
                    await client("get_order", BIG)
                if "not sent" in str(big.value):
                    break
            else:
                pytest.fail("never blocked writing")
            with pytest.raises(OutcomeUnknown):  # not ConnectionClosed, though never written
                await client("submit", "t", INFY, Side.BUY, 10, Product.NORMAL)
            await client("close")

    asyncio.run(run())


def test_connect_defaults_and_reconnect(client: Adapter, monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            monkeypatch.setenv("TP_STRATEGY_SOCKET", engine.path)
            monkeypatch.setenv("TP_STRATEGY_ID", "s1")
            monkeypatch.delenv("TP_DEPLOYMENT_ID", raising=False)
            with pytest.raises(ValueError, match="TP_DEPLOYMENT_ID is not set"):
                await client.connect()
            await client.connect(None, None, "dep-2")
            assert engine.requests[0].hello.deployment_id == "dep-2"
            for key in ("a", "b"):
                await client("submit", key, INFY, Side.BUY, 10, Product.INTRADAY)
            finish(engine, "b")
            engine.drop()
            await engine.until(lambda: engine.closed == 1)  # the end of stream is in the socket
            await client.read_to_end()  # it came before the call
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client("get_order", "a")
            snapshot = await client("reconnect")
            assert (snapshot.orders[0].request_key, snapshot.unknown) == ("a", ())
            assert [(o.engine_order_id, o.status) for o in snapshot.swept] == [
                (2, OrderStatus.FILLED)
            ]
            await client("close")
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client("submit", "c", INFY, Side.BUY, 10, Product.INTRADAY)
            assert [o.request_key for o in (await client("reconnect")).orders] == ["a"]
            await client("close")

    asyncio.run(run())


def test_order_command_after_connection_loss_is_not_sent(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            engine.drop()
            await engine.until(lambda: engine.closed == 1)  # the end of stream is in the socket
            await client.read_to_end()  # it came before the call
            with pytest.raises(ConnectionClosed, match="not sent"):  # not OutcomeUnknown
                await client("submit", "x", *LIMIT, price=Decimal("100.05"))
            assert not engine.submits
            await client("close")

    asyncio.run(run())


def test_reconnect_to_a_restarted_engine(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            for key in ("a", "b"):
                await client("submit", key, INFY, Side.BUY, 10, Product.INTRADAY)
            await client("modify", 1, "m", quantity=20)  # a at revision 2
            engine.instance = 8  # revisions start over
            engine.orders["a"].revision, engine.orders["a"].quantity = 1, 30
            finish(engine, "b")
            snapshot = await client("reconnect")  # on an open connection
            assert [(o.revision, o.quantity) for o in snapshot.orders] == [(1, 30)]
            assert [o.engine_order_id for o in snapshot.swept] == [2]  # the caches were replaced
            await client("close")

    asyncio.run(run())


def test_sweep_reports_orders_the_engine_does_not_know(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({("get", 3): Script.BUSY}) as engine:
            await client.connect(engine.path, "s1", "d1")
            for key in ("a", "b", "c"):
                await client("submit", key, INFY, Side.BUY, 10, Product.INTRADAY)
            cached = client.client._session.orders[2]
            engine.instance = 8  # restarted, and lost b
            del engine.orders["b"]
            finish(engine, "c")
            with pytest.raises(NotAccepted, match="busy"):  # c; b is not forgotten unreported
                await client("reconnect")
            engine.script = {}
            snapshot = await client("reconnect")
            assert snapshot.unknown == (cached,)  # as last cached; the outcome is unknown
            assert [o.engine_order_id for o in snapshot.swept] == [3]
            assert 2 not in client.client._session.orders
            assert "b" not in client.client._session.orders_by_key
            sent = len(engine.requests)
            assert not (await client("reconnect")).unknown
            bodies = [r.WhichOneof("body") for r in engine.requests[sent:]]
            assert bodies == ["hello", "snapshot_request"]  # b is not read again
            await client("close")

    asyncio.run(run())


def test_subscribe_and_latest_tick(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            tick(engine, INFY, "99")  # not subscribed: not sent
            assert await client("subscribe", INFY) == (INFY,)
            assert engine.requests[-1].subscribe == session.subscribe([INFY])
            assert client.client.latest_tick(INFY) is None  # no tick yet
            tick(engine, INFY, "100.05", 5)
            assert await client("subscribe", TCS, INFY) == (INFY, TCS)  # the whole subscription
            assert client.client.latest_tick(INFY) == Tick(INFY, Decimal("100.05"), 5)
            assert client.client.latest_tick(TCS) is None
            for refused in [(Instrument("NSE:SBIN"),), ()]:  # unknown, none
                with pytest.raises(NotAccepted) as error:
                    await client("subscribe", *refused)
                assert error.value.code is ErrorCode.INVALID_ARGUMENT
            assert await client("subscribe", TCS) == (INFY, TCS)  # nothing was added
            await client("close")

    asyncio.run(run())


def test_wait_for_update(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY, TCS)
            tick(engine, INFY, "100")
            tick(engine, TCS, "200")
            await client("subscribe", INFY)  # replied after the ticks: they have arrived
            assert await client("wait_for_update", [INFY]) == {INFY}  # ticked before the call
            assert await client("wait_for_update", timeout=0) == {TCS}
            assert await client("wait_for_update", timeout=0.01) == frozenset()  # timed out
            for price, drop in [("101", False), ("102", True)]:  # a tick, then a connection loss
                waiting = asyncio.create_task(client("wait_for_update", [TCS]))  # no timeout
                tick(engine, INFY, price)  # not selected
                await client.read(INFY, price)  # a Client is waiting
                assert not waiting.done()
                if drop:
                    engine.drop()
                    with pytest.raises(ConnectionClosed, match="lost while waiting"):
                        await waiting
                else:
                    tick(engine, TCS, "201")
                    assert await waiting == {TCS}
            assert client.client.latest_tick(TCS) == Tick(TCS, Decimal("201"), 1)
            with pytest.raises(ConnectionClosed, match="not connected"):
                await client("wait_for_update", timeout=0)  # INFY's update is kept
            await client("reconnect")
            assert await client("wait_for_update", timeout=0) == {INFY}
            engine.drop()  # lost before the call
            await engine.until(lambda: engine.closed == 2)  # the end of stream is in the socket
            await client.read_to_end()
            with pytest.raises(ConnectionClosed, match="not connected"):
                await client("wait_for_update", timeout=0)
            await client("close")

    asyncio.run(run())


def test_reconnect_subscribes_again_and_a_restart_drops_updates(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", TCS, INFY)
            tick(engine, INFY, "100")
            await client("subscribe", INFY)  # INFY's tick has arrived
            sent = len(engine.requests)
            await client("reconnect")
            bodies = [r.WhichOneof("body") for r in engine.requests[sent:]]
            assert bodies == ["hello", "subscribe", "snapshot_request"]
            assert engine.requests[sent + 1].subscribe == session.subscribe([TCS, INFY])
            assert client.client.latest_tick(INFY) == Tick(INFY, Decimal("100"), 1)  # kept
            tick(engine, TCS, "200")
            assert await client("wait_for_update", [TCS], timeout=5) == {TCS}
            tick(engine, INFY, "101")  # an update not yet returned
            await client("subscribe", INFY)
            engine.instance = 8
            await client("reconnect")
            assert client.client.latest_tick(INFY) is None  # a restarted engine: cleared
            assert await client("wait_for_update", timeout=0.01) == frozenset()  # INFY's dropped
            await client("close")

    asyncio.run(run())


def test_reconnect_drops_refused_instruments(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY, TCS)
            await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            tick(engine, TCS, "200")
            await client("subscribe", INFY)  # TCS's tick has arrived, not yet returned
            engine.instruments = {INFY.id}  # TCS no longer known
            finish(engine, "a")
            engine.script = {("get", 1): Script.BUSY}
            with pytest.raises(NotAccepted):
                await client("reconnect")  # its sweep fails after the per-instrument subscribes
            engine.script = {}
            sent = len(engine.requests)
            assert (await client("reconnect")).unsubscribed == (TCS,)  # still connected
            subscribes = [r.subscribe for r in engine.requests[sent:] if r.HasField("subscribe")]
            assert subscribes == [session.subscribe(i) for i in ([INFY, TCS], [INFY], [TCS])]
            tick(engine, INFY, "100")
            assert await client("wait_for_update", timeout=5) == {INFY}  # TCS's update dropped
            assert client.client.latest_tick(TCS) == Tick(TCS, Decimal("200"), 1)  # kept
            sent = len(engine.requests)
            assert (await client("reconnect")).unsubscribed == ()
            assert engine.requests[sent + 1].subscribe == session.subscribe([INFY])  # TCS gone
            await client("close")

    asyncio.run(run())


def test_events_in_order_from_the_first_call(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            tick(engine, INFY, "100")
            await client("subscribe", INFY)
            events = client.client.events()  # buffers from here on: not the tick before
            assert client.client.latest_tick(INFY) == Tick(INFY, Decimal("100"), 1)
            tick(engine, INFY, "101", 2)
            order_event(engine, "a", 2)
            fill = orders_pb2.FillView(broker_fill_id="f1", engine_order_id=1, quantity=10)
            fill.side, fill.price.value = common_pb2.SIDE_BUY, "101"
            fill.bucket.CopyFrom(position_view(2, 10).bucket)
            engine.push(session_pb2.Envelope(fill_event=bus_pb2.FillEvent(fill=fill)))
            position = bus_pb2.PositionEvent(position=position_view(2, 10))
            engine.push(session_pb2.Envelope(position_event=position))
            got = [await client.next(events) for _ in range(4)]
            assert got[0] == Tick(INFY, Decimal("101"), 2) == client.client.latest_tick(INFY)
            assert isinstance(got[1], Order) and (got[1].engine_order_id, got[1].revision) == (1, 2)
            assert isinstance(got[2], Fill) and got[2].broker_fill_id == "f1"
            assert isinstance(got[3], Position) and got[3].platform_net == 10
            await client("close")

    asyncio.run(run())


def test_events_surface_algo_stopped_and_connection_closed(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({"e": Script.STOP}) as engine:
            await client.connect(engine.path, "s1", "d1")
            events = client.client.events()
            with pytest.raises(AlgoStopped):
                await client("submit", "e", INFY, Side.BUY, 10, Product.NORMAL)
            with pytest.raises(AlgoStopped, match="d1 stopped"):
                await client.next(events)
            with pytest.raises(ConnectionClosed, match="connection closed"):
                await client.next(client.client.events())  # after the last event of the connection
            with pytest.raises(ConnectionClosed, match="not connected"):
                await client.next(client.client.events())  # nothing buffered: at once

    asyncio.run(run())


def test_events_after_a_connection_loss(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            events = client.client.events()
            tick(engine, INFY, "100")
            engine.drop()
            assert await client.next(events) == Tick(INFY, Decimal("100"), 1)  # before the loss
            with pytest.raises(ConnectionClosed, match="connection closed"):
                await client.next(events)
            await client("reconnect")  # subscribes again; the lost connection gives no marker
            events = client.client.events()  # one iterator: a dropped one stops holding (async)
            tick(engine, INFY, "101")
            assert await client.next(events) == Tick(INFY, Decimal("101"), 1)
            for _ in range(2):
                await client("reconnect")  # each closes one
            tick(engine, INFY, "102")
            with pytest.raises(ConnectionClosed):  # once for both
                await client.next(events)
            assert await client.next(client.client.events()) == Tick(INFY, Decimal("102"), 1)
            await client("close")

    asyncio.run(run())


def test_slow_events_consumer(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            client.client.events_buffer = 2
            events = client.client.events()
            for price in "1234":
                tick(engine, INFY, price)
            await client("subscribe", INFY)  # all four have arrived
            got = [await client.next(events) for _ in range(3)]
            assert got == [*(Tick(INFY, Decimal(p), 1) for p in "12"), TicksDropped(2)]
            assert client.client.latest_tick(INFY) == Tick(INFY, Decimal("4"), 1)  # all cached
            for revision in (2, 3, 4):
                order_event(engine, "a", revision)  # the third does not fit
            with pytest.raises(ConnectionClosed):  # a Client reads them in this call
                await client("get_order", "a")
            await engine.until(lambda: engine.closed == 1)  # so the client closed the connection
            assert (await client("reconnect")).orders[0].revision == 4  # not lost
            orders = [await client.next(events) for _ in range(2)]
            assert [o.revision for o in orders if isinstance(o, Order)] == [2, 3]
            await client("reconnect")  # closes the following connection normally
            with pytest.raises(ConnectionClosed, match="buffer full"):  # still reported
                await client.next(events)
            await client("close")

    asyncio.run(run())


def test_events_overflow_during_an_order_command(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine({"b": Script.NEVER}) as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            client.client.events_buffer = 1
            events = client.client.events()
            tick(engine, INFY, "1")  # fills the buffer
            await client("subscribe", INFY)  # it has arrived
            waiting = asyncio.create_task(
                client("submit", "b", INFY, Side.BUY, 10, Product.INTRADAY)
            )
            await engine.until(lambda: engine.submits["b"] == 1)
            order_event(engine, "a", 2)  # does not fit: the connection closes
            async with asyncio.timeout(1):  # not the 5 s reply timeout
                with pytest.raises(OutcomeUnknown):
                    await waiting
            assert await client.next(events) == Tick(INFY, Decimal("1"), 1)
            with pytest.raises(ConnectionClosed, match="buffer full"):
                await client.next(events)
            await client("close")

    asyncio.run(run())


def test_engine_ticks_dropped_counted_when_full(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            client.client.events_buffer = 1
            events = client.client.events()
            tick(engine, INFY, "1")
            tick(engine, INFY, "2")  # dropped here
            engine.push(session_pb2.Envelope(ticks_dropped=bus_pb2.TicksDropped(count=3)))
            await client("subscribe", INFY)  # still connected
            assert [await client.next(events) for _ in range(2)] == [
                Tick(INFY, Decimal("1"), 1),
                TicksDropped(4),
            ]
            await client("close")

    asyncio.run(run())


def test_unread_errors_kept_once_per_kind(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            events = client.client.events()
            for message in ("first", "second"):  # errors for no request
                error = common_pb2.Error(code=common_pb2.ERROR_CODE_INTERNAL, message=message)
                engine.push(session_pb2.Envelope(error=error))
            await client("subscribe", INFY)  # both have arrived
            for _ in range(3):
                await client("reconnect")  # each closes a connection
            with pytest.raises(NotAccepted, match="second"):
                await client.next(events)
            events = client.client.events()
            with pytest.raises(ConnectionClosed):
                await client.next(events)
            tick(engine, INFY, "1")
            assert await client.next(client.client.events()) == Tick(INFY, Decimal("1"), 1)
            await client("close")

    asyncio.run(run())


def test_events_after_close_and_a_failed_reconnect(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            events = client.client.events()
            await client("close")
            with pytest.raises(ConnectionClosed, match="connection closed"):
                await client.next(events)
            client.client._path += ".gone"
            with pytest.raises(OSError):
                await client("reconnect")  # never connected: no ConnectionClosed held for it
            with pytest.raises(ConnectionClosed, match="not connected"):
                await client.next(client.client.events())  # at once, though no timeout

    asyncio.run(run())


def test_events_dedup_against_events_not_replies(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            events = client.client.events()
            order = await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            cancelled = await client("cancel", order.engine_order_id)  # a reply, then its event
            for revision in (cancelled.revision, cancelled.revision, cancelled.revision + 1):
                order_event(engine, "a", revision)  # the second is a duplicate
            got = [await client.next(events) for _ in range(2)]
            revisions = [o.revision for o in got if isinstance(o, Order)]
            assert revisions == [cancelled.revision, cancelled.revision + 1]
            engine.instance = 8  # restarted: revisions start again
            await client("reconnect")
            with pytest.raises(ConnectionClosed):
                await client.next(events)
            order_event(engine, "a", 1)
            restarted = await client.next(client.client.events())
            assert isinstance(restarted, Order) and restarted.revision == 1
            await client("close")

    asyncio.run(run())


def test_closed_events_iterator_stops_buffering(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            client.client.events_buffer = 2
            events = client.client.events()
            with pytest.raises(RuntimeError, match="already has a consumer"):
                client.client.events()
            tick(engine, INFY, "1")
            assert await client.next(events) == Tick(INFY, Decimal("1"), 1)
            del events  # dropped while open: closed, so buffering stops
            await client("submit", "a", INFY, Side.BUY, 10, Product.INTRADAY)
            for revision in (2, 3, 4):  # more than the buffer holds
                order_event(engine, "a", revision)
            await client("subscribe", INFY)  # still connected
            replacement = client.client.events()  # buffers from this call on
            tick(engine, INFY, "2")
            assert await client.next(replacement) == Tick(INFY, Decimal("2"), 1)
            del replacement  # async: its close runs later; it must not end the next one's holding
            replacement = client.client.events()
            tick(engine, INFY, "3")
            assert await client.next(replacement) == Tick(INFY, Decimal("3"), 1)
            await client.aclose(replacement)
            for revision in (5, 6, 7):
                order_event(engine, "a", revision)
            await client("subscribe", INFY)
            assert engine.closed == 0
            await client("close")

    asyncio.run(run())


def test_events_after_a_closed_or_dropped_iterator_start_from_the_call(client: Adapter) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            await client.connect(engine.path, "s1", "d1")
            await client("subscribe", INFY)
            unstarted = client.client.events()
            tick(engine, INFY, "1")
            await client("subscribe", INFY)  # held, then discarded by the close
            await client.aclose(unstarted)  # never started: its body does not run
            dropped = client.client.events()
            tick(engine, INFY, "2")
            await client("subscribe", INFY)
            del dropped  # never started, dropped
            started = client.client.events()
            for price in "34":
                tick(engine, INFY, price)
            assert await client.next(started) == Tick(INFY, Decimal("3"), 1)
            del started  # "4" held; events() follows with no await between
            events = client.client.events()
            tick(engine, INFY, "5")
            assert await client.next(events) == Tick(INFY, Decimal("5"), 1)
            await client("close")

    asyncio.run(run())
