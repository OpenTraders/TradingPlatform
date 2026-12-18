import asyncio
from decimal import Decimal

import pytest
from fake_engine import BIG, FakeEngine, Script, finish, position_view, tick

from tradingplatform import (
    AlgoStopped,
    AsyncClient,
    Bucket,
    ConnectionClosed,
    ErrorCode,
    Instrument,
    Modify,
    ModifyStatus,
    NotAccepted,
    Order,
    OrderStatus,
    OrderType,
    OutcomeUnknown,
    Position,
    Product,
    ProtocolIncompatible,
    ProtocolVersion,
    Purpose,
    Side,
    Snapshot,
    Tick,
    session,
)
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2

INFY, TCS = Instrument("NSE:INFY"), Instrument("NSE:TCS")


async def connect(engine: FakeEngine, timeout: float = 5.0) -> AsyncClient:
    return await AsyncClient.connect(engine.path, "s1", "d1", timeout=timeout)


def add_orders(engine: FakeEngine, *keys: str) -> None:
    """Orders the fake already holds, with engine order ids 1, 2, ... in key order."""
    for key in keys:
        submit = orders_pb2.SubmitOrder(request_key=key, quantity=10, side=common_pb2.SIDE_BUY)
        submit.instrument.value, submit.product = INFY.id, common_pb2.PRODUCT_INTRADAY
        submit.order_type, submit.purpose = common_pb2.ORDER_TYPE_LIMIT, common_pb2.PURPOSE_ORDER
        submit.price.value = "100"
        engine._order(submit)


def test_get_order_with_out_of_order_replies() -> None:
    async def run() -> None:
        async with FakeEngine({"entry-1": Script.DEFER}) as engine, await connect(engine) as client:
            add_orders(engine, "entry-1", "entry-2")
            a, b = await asyncio.gather(client.get_order("entry-1"), client.get_order(2))
            assert (a.request_key, a.engine_order_id) == ("entry-1", 1)  # its reply came after b's
            assert (b.request_key, b.engine_order_id, b.quantity) == ("entry-2", 2, 10)
            assert await client.get_order(1) == a

    asyncio.run(run())


def test_submit_close_position_and_get_order() -> None:
    async def run() -> None:
        async with FakeEngine() as engine, await connect(engine) as client:
            price = Decimal("100.05")
            args = INFY, Side.BUY, 10, Product.INTRADAY, OrderType.LIMIT
            order = await client.submit("entry-1", *args, price=price)
            assert order.status is OrderStatus.WORKING and order.price == price
            assert (order.engine_order_id, order.quantity, order.side) == (1, 10, Side.BUY)
            close = await client.close_position("exit-1", INFY, Side.SELL, Product.INTRADAY)
            assert close.purpose is Purpose.CLOSE and close.side is Side.SELL
            assert close.order_type is OrderType.MARKET
            sent = engine.requests[-1].submit_order
            assert sent.request_key == "exit-1" and not sent.HasField("quantity")  # full position

    asyncio.run(run())


def test_timeout_raises_outcome_unknown_and_never_resends() -> None:
    async def run() -> None:
        async with FakeEngine({"entry-1": Script.NEVER}) as engine:
            async with await connect(engine, timeout=0.05) as client:
                with pytest.raises(OutcomeUnknown) as lost:
                    await client.submit("entry-1", INFY, Side.BUY, 10, Product.INTRADAY)
                assert lost.value.request_key == "entry-1"
                client.timeout = 5.0
                order = await client.get_order(lost.value.request_key)  # still connected
                assert order.status is OrderStatus.WORKING
            assert engine.submits == {"entry-1": 1}

    asyncio.run(run())


def test_busy_is_not_accepted() -> None:
    async def run() -> None:
        async with FakeEngine({"b": Script.BUSY}) as engine, await connect(engine) as client:
            with pytest.raises(NotAccepted) as refused:
                await client.submit("b", INFY, Side.BUY, 10, Product.NORMAL)
            assert refused.value.code is ErrorCode.BUSY and engine.submits == {"b": 1}

    asyncio.run(run())


def test_modify_and_cancel() -> None:
    async def run() -> None:
        async with FakeEngine() as engine, await connect(engine) as client:
            args = INFY, Side.BUY, 10, Product.INTRADAY, OrderType.LIMIT
            await client.submit("entry-1", *args, price=Decimal("100.05"))
            result = await client.modify(1, "move-1", price=Decimal("101.50"))
            order = result.order
            assert (order.price, order.quantity, order.revision) == (Decimal("101.5"), 10, 2)
            moved = Modify(request_key="move-1", status=ModifyStatus.CONFIRMED, price=order.price)
            assert result.action == moved and order.last_modify == moved
            sent = engine.requests[-1].modify_order
            assert (sent.engine_order_id, sent.request_key) == (1, "move-1")
            assert sent.price.value == "101.5"
            assert not sent.HasField("quantity") and not sent.HasField("trigger_price")
            order = (await client.modify(1, "move-2", quantity=20)).order
            assert (order.quantity, order.price) == (20, Decimal("101.5"))
            assert not engine.requests[-1].modify_order.HasField("price")
            cancelled = await client.cancel(1)
            assert cancelled.status is OrderStatus.CANCELLED and cancelled.revision == 4
            assert engine.requests[-1].cancel_order == orders_pb2.CancelOrder(engine_order_id=1)

    asyncio.run(run())


def test_modify_key_replays_its_own_action() -> None:
    async def run() -> None:
        async with FakeEngine() as engine, await connect(engine) as client:
            add_orders(engine, "entry-1", "entry-2")
            first = await client.modify(1, "move-1", price=Decimal("101.5"))
            await client.modify(1, "move-2", quantity=20)  # revision 3
            again = await client.modify(1, "move-1", price=Decimal("101.50"))  # changes nothing
            assert again.action == first.action and again.order.revision == 3
            assert again.order.last_modify is not None
            assert (again.order.last_modify.request_key, again.order.quantity) == ("move-2", 20)
            cancelled = await client.cancel(1)
            assert await client.cancel(1) == cancelled and cancelled.revision == 4  # unchanged
            replayed = await client.modify(1, "move-1", price=Decimal("101.5"))  # also when final
            assert replayed.action == first.action and replayed.order == cancelled
            for code, command in [
                (ErrorCode.KEY_CONFLICT, client.modify(1, "move-1", price=Decimal("102"))),
                (ErrorCode.KEY_CONFLICT, client.modify(2, "move-1", price=Decimal("101.5"))),
                (ErrorCode.INVALID_ARGUMENT, client.modify(2, "move-3")),  # no value to change
                (ErrorCode.NOT_MODIFIABLE, client.modify(1, "move-4", quantity=5)),
            ]:
                with pytest.raises(NotAccepted) as refused:
                    await command
                assert refused.value.code is code
            assert [(await client.get_order(i)).revision for i in (1, 2)] == [4, 1]

    asyncio.run(run())


def test_broker_rejected_modify_is_a_recorded_action() -> None:
    async def run() -> None:
        script = {("modify", "move-1"): Script.REJECT}
        async with FakeEngine(script) as engine, await connect(engine) as client:
            add_orders(engine, "entry-1")
            result = await client.modify(1, "move-1", quantity=5)
            action, order = result.action, result.order
            assert action.status is ModifyStatus.REJECTED and order.quantity == 10  # unchanged
            assert (action.quantity, action.reject_reason) == (5, "price out of range")
            assert (await client.get_order(1)).last_modify == action == order.last_modify

    asyncio.run(run())


def test_modify_and_cancel_refused() -> None:
    async def run() -> None:
        script = {("modify", "move-1"): Script.BUSY, ("cancel", 1): Script.BUSY}
        async with FakeEngine(script) as engine, await connect(engine) as client:
            add_orders(engine, "entry-1")
            for command in (client.modify(1, "move-1", quantity=5), client.cancel(1)):
                with pytest.raises(NotAccepted) as busy:
                    await command
                assert busy.value.code is ErrorCode.BUSY
            for command in (client.modify(9, "move-2", quantity=5), client.cancel(9)):
                with pytest.raises(NotAccepted) as unknown:
                    await command
                assert unknown.value.code is ErrorCode.UNKNOWN_ORDER
            assert (await client.get_order(1)).revision == 1  # nothing changed

    asyncio.run(run())


def test_modify_and_cancel_timeouts_raise_outcome_unknown() -> None:
    async def run() -> None:
        script = {("modify", "move-1"): Script.NEVER, ("cancel", 1): Script.NEVER}
        async with FakeEngine(script) as engine:
            async with await connect(engine, timeout=0.05) as client:
                add_orders(engine, "entry-1")
                with pytest.raises(OutcomeUnknown) as modify:
                    await client.modify(1, "move-1", price=Decimal("99"))
                assert (modify.value.request_key, modify.value.engine_order_id) == ("move-1", 1)
                with pytest.raises(OutcomeUnknown) as cancel:
                    await client.cancel(1)
                assert (cancel.value.request_key, cancel.value.engine_order_id) == ("", 1)
                client.timeout = 5.0
                order = await client.get_order(1)  # still connected
                assert order.status is OrderStatus.CANCELLED and order.price == Decimal("99")
            sent = [r.WhichOneof("body") for r in engine.requests]
            assert sent.count("modify_order") == 1 and sent.count("cancel_order") == 1

    asyncio.run(run())


def test_algo_stopped_and_connection_loss() -> None:
    async def run() -> None:
        script = {"n": Script.NEVER, "e": Script.STOP}
        async with FakeEngine(script) as engine, await connect(engine) as client:
            args = INFY, Side.BUY, 10, Product.NORMAL
            waiting = asyncio.create_task(client.submit("n", *args))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, n
            with pytest.raises(AlgoStopped):
                await client.submit("e", *args)  # then the engine closes the connection
            with pytest.raises(OutcomeUnknown) as lost:
                await waiting
            assert lost.value.request_key == "n"
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.submit("x", *args)
            assert engine.submits == {"n": 1, "e": 1}

    asyncio.run(run())


def test_modify_and_cancel_algo_stopped_and_connection_loss() -> None:
    async def run() -> None:
        script = {("cancel", 1): Script.NEVER, ("modify", "m"): Script.STOP}
        async with FakeEngine(script) as engine, await connect(engine) as client:
            add_orders(engine, "entry-1")
            waiting = asyncio.create_task(client.cancel(1))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, cancel
            with pytest.raises(AlgoStopped):
                await client.modify(1, "m", quantity=5)  # then the engine closes the connection
            with pytest.raises(OutcomeUnknown) as lost:
                await waiting
            assert (lost.value.request_key, lost.value.engine_order_id) == ("", 1)

    asyncio.run(run())


def test_connect_defaults_from_env(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            monkeypatch.setenv("TP_STRATEGY_SOCKET", engine.path)
            monkeypatch.setenv("TP_STRATEGY_ID", "momentum")
            monkeypatch.setenv("TP_DEPLOYMENT_ID", "dep-1")
            async with await AsyncClient.connect(deployment_id="dep-2"):
                hello = engine.requests[0].hello
                assert (hello.strategy_id, hello.deployment_id) == ("momentum", "dep-2")
            monkeypatch.delenv("TP_DEPLOYMENT_ID")
            with pytest.raises(ValueError, match="TP_DEPLOYMENT_ID is not set"):
                await AsyncClient.connect()

    asyncio.run(run())


def test_read_timeout_raises_connection_closed_and_is_never_resent() -> None:
    async def run() -> None:
        async with FakeEngine({"g": Script.NEVER}) as engine:
            async with await connect(engine, timeout=0.05) as client:
                add_orders(engine, "a")
                with pytest.raises(ConnectionClosed):
                    await client.get_order("g")
                client.timeout = 5.0
                assert (await client.get_order("a")).engine_order_id == 1  # still connected
            sent = [r for r in engine.requests if r.get_order.request_key == "g"]
            assert len(sent) == 1

    asyncio.run(run())


def test_connection_loss() -> None:
    async def run() -> None:
        async with FakeEngine({"g": Script.NEVER}) as engine:
            client = await connect(engine)
            waiting = asyncio.create_task(client.get_order("g"))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, g
        async with client:  # the engine has gone, closing the connection
            with pytest.raises(ConnectionClosed, match="no reply"):
                await waiting
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order(1)

    asyncio.run(run())


def test_engine_not_reading() -> None:
    async def run() -> None:
        async with FakeEngine({"s": Script.STALL}) as engine:
            client = await connect(engine)
            client.timeout = 0.1  # after Hello
            transport = client._writer.transport
            stalled = asyncio.create_task(client.get_order("s"))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, s (stalls)
            for _ in range(20):  # until the socket's buffers are full too
                with pytest.raises(ConnectionClosed) as big:
                    await client.get_order(BIG)
                if "not sent" in str(big.value):
                    break
            else:
                pytest.fail("never blocked in drain")
            buffered = transport.get_write_buffer_size()
            with pytest.raises(ConnectionClosed, match="no reply; the request was not sent"):
                await client.get_order(1)  # times out unsent instead of adding to the buffer
            assert transport.get_write_buffer_size() == buffered
            with pytest.raises(ConnectionClosed):
                await stalled
            async with asyncio.timeout(1):
                await client.close()  # without waiting for the buffer to drain

    asyncio.run(run())


def test_order_command_blocked_in_drain_raises_outcome_unknown() -> None:
    async def run() -> None:
        async with FakeEngine({"s": Script.STALL}) as engine:
            client = await connect(engine)
            client.timeout = 0.1  # after Hello
            transport = client._writer.transport
            calls = [asyncio.create_task(client.get_order("s"))]
            calls += [asyncio.create_task(client.get_order(BIG)) for _ in range(8)]
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, s (stalls)
            await asyncio.gather(*calls, return_exceptions=True)  # the buffer stays full
            buffered = transport.get_write_buffer_size()
            args = INFY, Side.BUY, 10, Product.NORMAL
            with pytest.raises(OutcomeUnknown) as timed_out:  # not ConnectionClosed: cautious
                await client.submit("t", *args)
            assert timed_out.value.request_key == "t"
            assert transport.get_write_buffer_size() == buffered  # it was never written
            client.timeout = 5.0
            blocked = asyncio.create_task(client.close_position("c", INFY, Side.SELL, args[3]))
            await asyncio.sleep(0.05)
            assert not blocked.done()  # waiting in drain
            next(iter(engine._seqs)).write((session.MAX_FRAME_PAYLOAD + 1).to_bytes(4))
            with pytest.raises(OutcomeUnknown) as lost:  # the connection is lost
                await blocked
            assert lost.value.request_key == "c"
            await client.close()

    asyncio.run(run())


def test_writes_resumed_one_at_a_time(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine({"s": Script.STALL}) as engine:
            client = await connect(engine)
            transport, write = client._writer.transport, client._writer.write
            sizes = list[int]()

            def spy(data: bytes) -> None:  # the buffer peaks just after a write
                write(data)
                sizes.append(transport.get_write_buffer_size())

            monkeypatch.setattr(client._writer, "write", spy)
            high = transport.get_write_buffer_limits()[1]
            stalled = asyncio.create_task(client.get_order("s"))
            calls = [asyncio.create_task(client.get_order(BIG)) for _ in range(8)]
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, s (stalls)
            await asyncio.sleep(0.05)  # for the socket's buffers to fill
            assert len(sizes) < 9  # so the rest wait to be written
            engine.resume.set()
            async with asyncio.timeout(2):
                results = await asyncio.gather(*calls, return_exceptions=True)
            assert all(isinstance(r, NotAccepted) for r in results)  # unknown orders
            assert max(sizes) <= high + len(BIG) + 100
            await client.close()
            with pytest.raises(ConnectionClosed):
                await stalled

    asyncio.run(run())


def test_bad_frame_while_blocked_in_drain() -> None:
    async def run() -> None:
        async with FakeEngine({"s": Script.STALL}) as engine:
            client = await connect(engine)
            transport = client._writer.transport
            calls = [asyncio.create_task(client.get_order("s"))]
            calls += [asyncio.create_task(client.get_order(BIG)) for _ in range(8)]
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, s (stalls)
            assert not any(c.done() for c in calls)  # waiting to be written, or for a reply
            high = transport.get_write_buffer_limits()[1]
            assert transport.get_write_buffer_size() <= high + len(BIG) + 100  # the rest wait
            next(iter(engine._seqs)).write((session.MAX_FRAME_PAYLOAD + 1).to_bytes(4))
            async with asyncio.timeout(1):  # well before the 5 s request timeout
                results = await asyncio.gather(*calls, return_exceptions=True)
                await client.close()
            assert all(isinstance(r, ConnectionClosed) for r in results)
            assert "not sent" not in str(results[0]) and "not sent" in str(results[-1])

    asyncio.run(run())


def test_cancelled_request() -> None:
    async def run() -> None:
        async with FakeEngine({"g": Script.NEVER}) as engine, await connect(engine) as client:
            add_orders(engine, "a")
            waiting = asyncio.create_task(client.get_order("g"))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, g
            waiting.cancel()
            with pytest.raises(asyncio.CancelledError):
                await waiting
            assert (await client.get_order("a")).engine_order_id == 1
            assert not client._waiting and not client._session._pending

    asyncio.run(run())


def test_hello_refused(monkeypatch: pytest.MonkeyPatch) -> None:
    closes: list[int] = []
    original_abort = AsyncClient._abort

    async def spy_abort(self: AsyncClient) -> None:
        closes.append(1)
        await original_abort(self)

    async def run() -> None:
        async with FakeEngine() as engine:
            with pytest.raises(ProtocolIncompatible):
                await connect(engine)
            assert len(closes) == 2  # the old one (not open), then the refused connection
            await engine.until(lambda: engine.closed == 1)
            assert len(asyncio.all_tasks()) == 1  # the client's read task has ended too

    monkeypatch.setattr(session, "PROTOCOL_VERSION", ProtocolVersion(99, 0))
    monkeypatch.setattr(AsyncClient, "_abort", spy_abort)
    asyncio.run(run())


def test_connect_takes_a_snapshot() -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            add_orders(engine, "a", "b")
            finish(engine, "b")
            engine.positions.append(position_view(2, 10))
            async with await connect(engine) as client:
                bodies = [r.WhichOneof("body") for r in engine.requests]
                assert bodies == ["hello", "snapshot_request"]
                cache = client._session  # TODO(B3): public reads, if that costs no counted lines
                assert list(cache.orders) == [1] and len(cache.positions) == 1  # b is final
                event = bus_pb2.PositionEvent(position=position_view(3, 0))
                engine.push(session_pb2.Envelope(position_event=event))  # newer than the fake's
                snapshot = await client.snapshot()
                assert snapshot.orders == (await client.get_order("a"),) and not snapshot.swept
                bucket = Bucket("FAKE", INFY, Product.INTRADAY)
                cached = Position(bucket=bucket, revision=3, platform_net=0, broker_net=-5)
                assert snapshot.positions == (cached,)

    asyncio.run(run())


def test_reconnect_after_a_drop_keeps_and_sweeps_the_cache() -> None:
    async def run() -> None:
        async with FakeEngine() as engine, await connect(engine) as client:
            for key in ("a", "b", "c", "d"):
                await client.submit(key, INFY, Side.BUY, 10, Product.INTRADAY)
            await client.cancel(4)  # final in the cache: not swept
            finish(engine, "b")
            engine.orders["c"].filled_quantity, engine.orders["c"].revision = 4, 2
            engine.drop()
            with pytest.raises(ConnectionClosed):
                await client.get_order(1)
            sent = len(engine.requests)
            snapshot = await client.reconnect()
            bodies = [r.WhichOneof("body") for r in engine.requests[sent:]]
            assert bodies == ["hello", "snapshot_request", "get_order"]
            assert engine.requests[-1].get_order == orders_pb2.GetOrder(engine_order_id=2)
            listed = [(o.request_key, o.filled_quantity) for o in snapshot.orders]
            assert listed == [("a", 0), ("c", 4)]
            swept = [(o.engine_order_id, o.status) for o in snapshot.swept]
            assert swept == [(2, OrderStatus.FILLED)]
            statuses = [client._session.orders[i].status for i in (2, 4)]
            assert statuses == [OrderStatus.FILLED, OrderStatus.CANCELLED]

    asyncio.run(run())


def test_reconnect_an_open_or_closed_client() -> None:
    async def run() -> None:
        async with FakeEngine({"n": Script.NEVER}) as engine:
            client = await connect(engine)
            waiting = asyncio.create_task(client.submit("n", INFY, Side.BUY, 10, Product.NORMAL))
            await engine.until(lambda: len(engine.requests) == 3)  # Hello, snapshot, n
            assert [o.request_key for o in (await client.reconnect()).orders] == ["n"]
            with pytest.raises(OutcomeUnknown):
                await waiting  # failed as on connection loss
            await client.close()
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order("n")
            await asyncio.gather(client.reconnect(), client.reconnect())  # one after the other
            assert (await client.get_order("n")).engine_order_id == 1
            await client.close()
            await engine.until(lambda: engine.closed == 4)  # no connection left open
            assert engine.submits == {"n": 1}  # never resent

    asyncio.run(run())


def test_failed_sweep_closes_and_the_next_reconnect_sweeps_again() -> None:
    async def run() -> None:
        async with FakeEngine({("get", 2): Script.NEVER}) as engine:
            async with await connect(engine) as client:
                for key in ("a", "b"):
                    await client.submit(key, INFY, Side.BUY, 10, Product.INTRADAY)
                engine.instance = 8
                finish(engine, "b")
                reconnecting = asyncio.create_task(client.reconnect())
                await engine.until(lambda: engine.requests[-1].get_order.engine_order_id == 2)
                with pytest.raises(ConnectionClosed, match="not sent"):  # until the sweep is done
                    await client.cancel(1)
                engine.drop()
                with pytest.raises(ConnectionClosed):
                    await reconnecting  # the GetOrder for b was lost
                with pytest.raises(ConnectionClosed, match="not sent"):
                    await client.get_order(1)  # reconnect() closed the client
                engine.script = {}
                swept = (await client.reconnect()).swept
                assert [(o.engine_order_id, o.status) for o in swept] == [(2, OrderStatus.FILLED)]
            sweeps = [r for r in engine.requests if r.get_order.engine_order_id == 2]
            assert len(sweeps) == 2  # one per reconnect(), none resent by the SDK

    asyncio.run(run())


def test_close_while_reconnecting_sticks(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await connect(engine)

            async def close_then_open(path: str) -> object:
                await client.close()
                return await open_unix_connection(path)

            monkeypatch.setattr(asyncio, "open_unix_connection", close_then_open)
            sent = len(engine.requests)
            with pytest.raises(ConnectionClosed):
                await client.reconnect()
            await engine.until(lambda: engine.closed == 2)  # the new connection too
            assert len(engine.requests) == sent  # no Hello on it
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order(1)

    open_unix_connection = asyncio.open_unix_connection
    asyncio.run(run())


def test_close_stops_reconnects_in_progress_and_queued(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await connect(engine)
            opened, fail = list[str](), list[int]()

            async def spy_open(path: str) -> object:
                if fail:
                    raise OSError(fail.pop())
                opened.append(path)
                return await open_unix_connection(path)

            monkeypatch.setattr(asyncio, "open_unix_connection", spy_open)
            reconnecting = asyncio.create_task(client.reconnect())
            await asyncio.sleep(0)  # reconnect() is waiting for the old read task to end
            queued = asyncio.create_task(client.reconnect())
            await asyncio.sleep(0)  # waiting for the first reconnect()
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order(1)
            await client.close()
            for task in (reconnecting, queued):
                with pytest.raises(ConnectionClosed, match="closed while reconnecting"):
                    await task
            assert not opened  # neither opened a connection
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order(1)
            await client.reconnect()  # called after close(): connects
            await asyncio.gather(client.reconnect(), client.reconnect())  # take turns, both connect
            assert len(opened) == 3
            fail.append(1)  # one that fails does not stop the next
            twice = client.reconnect(), client.reconnect()
            done = await asyncio.gather(*twice, return_exceptions=True)
            assert isinstance(done[0], OSError) and not isinstance(done[1], BaseException)
            await client.close()

    open_unix_connection = asyncio.open_unix_connection
    asyncio.run(run())


def test_close_after_the_last_reply_stops_reconnect(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with FakeEngine() as engine:
            client = await connect(engine)
            replies, dispatch = list[bytes](), client._dispatch
            closing = list[asyncio.Task[None]]()

            def close_after_snapshot(payload: bytes) -> None:
                dispatch(payload)
                replies.append(payload)
                if len(replies) == 2:  # Hello, snapshot: before reconnect() resumes
                    closing.append(asyncio.create_task(client.close()))

            monkeypatch.setattr(client, "_dispatch", close_after_snapshot)
            with pytest.raises(ConnectionClosed, match="closed while reconnecting"):
                await client.reconnect()
            await closing[0]
            with pytest.raises(ConnectionClosed, match="not sent"):
                await client.get_order(1)

    asyncio.run(run())


@pytest.mark.parametrize("done", [False, True])
def test_snapshot_while_reconnecting_to_a_restarted_engine(
    monkeypatch: pytest.MonkeyPatch, done: bool
) -> None:
    async def run() -> None:
        async with FakeEngine() as engine, await connect(engine) as client:
            for key in ("a", "b", "c"):
                await client.submit(key, INFY, Side.BUY, 10, Product.INTRADAY)
            finish(engine, "b")
            finish(engine, "c")
            paused, resume, get_order = asyncio.Event(), asyncio.Event(), client.get_order

            async def pause_after_b(order: int | str) -> Order:
                read = await get_order(order)
                if order == 2:  # the user's snapshot(), part-way through its sweep
                    paused.set()
                    await resume.wait()
                return read

            monkeypatch.setattr(client, "get_order", pause_after_b)
            snapshotting = asyncio.create_task(client.snapshot())
            await paused.wait()
            engine.instance = 8
            finish(engine, "a")
            engine.script = {} if done else {("get", 1): Script.NEVER}
            reconnecting = asyncio.create_task(client.reconnect())
            if done:
                await reconnecting
            else:  # its own sweep is waiting
                await engine.until(lambda: engine.requests[-1].get_order.engine_order_id == 1)
            resume.set()
            with pytest.raises(ConnectionClosed, match="restarted" if done else "not sent"):
                await snapshotting  # never KeyError on the cleared caches
            if not done:
                await client.close()
                with pytest.raises(ConnectionClosed):
                    await reconnecting

    asyncio.run(run())


def test_wait_for_update() -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY, TCS)
            tick(engine, INFY, "100")
            tick(engine, TCS, "200")
            await client.subscribe(INFY)  # replied after the ticks: they have arrived
            assert await client.wait_for_update([INFY]) == {INFY}  # ticked before the call
            assert await client.wait_for_update(timeout=0.05) == {TCS}
            assert await client.wait_for_update(timeout=0.01) == frozenset()  # timed out
            waiting = asyncio.create_task(client.wait_for_update([TCS]))
            tick(engine, INFY, "101")  # not selected
            await client.subscribe(INFY)
            assert not waiting.done()
            tick(engine, TCS, "201")
            assert await waiting == {TCS}
            assert client.latest_tick(TCS) == Tick(TCS, Decimal("201"), 1)
            for drop in (True, False):  # a connection loss, then close()
                waiting = asyncio.create_task(client.wait_for_update([TCS]))
                await asyncio.sleep(0)  # waiting
                if drop:
                    engine.drop()
                else:
                    await client.close()
                with pytest.raises(ConnectionClosed, match="lost while waiting"):
                    await waiting
                with pytest.raises(ConnectionClosed, match="not connected"):
                    await client.wait_for_update()  # INFY's update is kept
                await client.reconnect()
            assert await client.wait_for_update() == {INFY}

    asyncio.run(run())


def test_reconnect_subscribes_again() -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(TCS, INFY)
            tick(engine, INFY, "100")
            engine.drop()
            with pytest.raises(ConnectionClosed):
                await client.get_order(1)
            sent = len(engine.requests)
            await client.reconnect()
            bodies = [r.WhichOneof("body") for r in engine.requests[sent:]]
            assert bodies == ["hello", "subscribe", "snapshot_request"]
            assert engine.requests[sent + 1].subscribe == session.subscribe([TCS, INFY])
            assert client.latest_tick(INFY) == Tick(INFY, Decimal("100"), 1)  # kept
            tick(engine, TCS, "200")
            assert await client.wait_for_update([TCS]) == {TCS}
            tick(engine, INFY, "101")  # an update not yet returned
            waiting = asyncio.create_task(client.wait_for_update([TCS]))
            await client.subscribe(INFY)  # INFY's tick has arrived; waiting
            engine.instance = 8
            await client.reconnect()
            assert client.latest_tick(INFY) is None  # a restarted engine: cleared
            with pytest.raises(ConnectionClosed, match="lost while waiting"):
                await waiting  # the reset is not an update
            assert await client.wait_for_update(timeout=0.01) == frozenset()  # INFY's dropped

    asyncio.run(run())


def test_reconnect_drops_refused_instruments() -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY, TCS)
            assert (await client.reconnect()).unsubscribed == ()
            engine.instance, engine.instruments = 8, {INFY.id}  # restarted without TCS
            sent = len(engine.requests)
            assert (await client.reconnect()).unsubscribed == (TCS,)
            subscribes = [r.subscribe for r in engine.requests[sent:] if r.HasField("subscribe")]
            assert subscribes == [session.subscribe(i) for i in ([INFY, TCS], [INFY], [TCS])]
            tick(engine, INFY, "100")
            assert await client.wait_for_update() == {INFY}
            assert client.latest_tick(TCS) is None
            sent = len(engine.requests)
            assert (await client.reconnect()).unsubscribed == ()
            assert engine.requests[sent + 1].subscribe == session.subscribe([INFY])  # TCS gone

    asyncio.run(run())


def test_failed_reconnect_keeps_refused_instruments() -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY, TCS)
            await client.submit("a", INFY, Side.BUY, 10, Product.INTRADAY)
            engine.instance, engine.instruments = 8, {INFY.id}  # restarted without TCS
            finish(engine, "a")
            engine.script = {("get", 1): Script.BUSY}
            with pytest.raises(NotAccepted):
                await client.reconnect()  # its sweep fails after the per-instrument subscribes
            engine.script = {}
            assert (await client.reconnect()).unsubscribed == (TCS,)
            sent = len(engine.requests)
            assert (await client.reconnect()).unsubscribed == ()
            assert engine.requests[sent + 1].subscribe == session.subscribe([INFY])  # TCS gone

    asyncio.run(run())


def test_events_across_reconnect(monkeypatch: pytest.MonkeyPatch) -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY)  # connection loss itself: test_equivalence
            events = client.events()
            tick(engine, INFY, "101")
            assert await anext(events) == Tick(INFY, Decimal("101"), 1)
            opening = asyncio.Event()

            async def held_open(path: str) -> object:
                await opening.wait()
                return await open_unix_connection(path)

            monkeypatch.setattr(asyncio, "open_unix_connection", held_open)
            reconnecting = asyncio.create_task(client.reconnect())
            with pytest.raises(ConnectionClosed, match="connection closed"):
                await anext(events)  # the reconnect closed the connection
            following = asyncio.ensure_future(anext(client.events()))
            for _ in range(5):
                await asyncio.sleep(0)
            assert not following.done()  # waits for the reconnect in progress, not "not connected"
            opening.set()
            await reconnecting
            tick(engine, INFY, "102")
            assert await following == Tick(INFY, Decimal("102"), 1)

    open_unix_connection = asyncio.open_unix_connection
    asyncio.run(run())


def test_events_pushed_during_a_reconnect_are_not_stranded() -> None:
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY)
            events, snapshot, opened = client.events(), client.snapshot, asyncio.Event()

            async def held_snapshot() -> Snapshot:  # a tick arrives during the reconnect
                await opened.wait()
                tick(engine, INFY, "102")
                await client.subscribe(INFY)  # so it has arrived
                return await snapshot()

            client.snapshot = held_snapshot  # type: ignore[method-assign]
            reconnecting = asyncio.create_task(client.reconnect())
            with pytest.raises(ConnectionClosed):
                await anext(events)
            following = asyncio.ensure_future(anext(client.events()))  # waits for the reconnect
            for _ in range(5):
                await asyncio.sleep(0)
            opened.set()
            await reconnecting
            assert await following == Tick(INFY, Decimal("102"), 1)

    asyncio.run(run())


def test_cancelled_events_anext_keeps_the_events_held() -> None:  # a Client's timeout: test_client
    async def run() -> None:
        async with asyncio.timeout(5), FakeEngine() as engine, await connect(engine) as client:
            await client.subscribe(INFY)
            events = client.events()
            tick(engine, INFY, "5")
            assert await anext(events) == Tick(INFY, Decimal("5"), 1)
            with pytest.raises(TimeoutError):
                async with asyncio.timeout(0.01):
                    await anext(events)  # cancelled: ends the iterator
            tick(engine, INFY, "6")
            await client.subscribe(INFY)
            assert await anext(client.events()) == Tick(INFY, Decimal("6"), 1)  # kept

    asyncio.run(run())
