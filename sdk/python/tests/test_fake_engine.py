import asyncio
import os
from decimal import Decimal

import pytest
from fake_engine import FakeEngine, Script
from google.protobuf.message import DecodeError, Message

from tradingplatform import AlgoStopped, ErrorCode, NotAccepted, OrderStatus, OutcomeUnknown, Tick
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2
from tradingplatform.protocol import PROTOCOL_VERSION
from tradingplatform.session import Event, FrameBuffer, ReplyReady, Session, encode_frame

type Result = ReplyReady | Event | None
INFY = common_pb2.InstrumentId(value="NSE:INFY")


def submit(key: str, quantity: int = 10, price: str = "100.0500") -> orders_pb2.SubmitOrder:
    order = orders_pb2.SubmitOrder(request_key=key, quantity=quantity, instrument=INFY)
    order.price.value, order.product = price, common_pb2.PRODUCT_NORMAL
    order.side, order.order_type = common_pb2.SIDE_BUY, common_pb2.ORDER_TYPE_LIMIT
    order.purpose = common_pb2.PURPOSE_ORDER
    return order


def hello(
    role: session_pb2.Role = session_pb2.ROLE_STRATEGY, deployment_id: str = "d", major: int = 0
) -> session_pb2.Hello:
    message = session_pb2.Hello(role=role, strategy_id="s", deployment_id=deployment_id)
    message.protocol_version.CopyFrom(PROTOCOL_VERSION.to_proto())
    message.protocol_version.major += major
    return message


def code(result: Result) -> ErrorCode | None:
    assert isinstance(result, ReplyReady)
    return result.error.code if isinstance(result.error, NotAccepted) else None


class Client:
    """The real Session and FrameBuffer over a real Unix socket."""

    def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        self.reader, self.writer = reader, writer
        self.session, self.frames, self.queue = Session(), FrameBuffer(), list[Result]()
        self.hello_id = 0

    @classmethod
    async def connect(cls, engine: FakeEngine, hello: bool = True) -> Client:
        client = cls(*await asyncio.open_unix_connection(engine.path))
        if hello:
            client.hello_id, frame = client.session.hello("s1", "d1")
            client.writer.write(frame)
        return client

    def send(self, *bodies: Message) -> list[int]:
        sent = [self.session.new_request(body) for body in bodies]
        self.writer.writelines(frame for _, frame in sent)
        return [cid for cid, _ in sent]

    async def recv(self, count: int | None = None) -> list[Result]:
        """The next count results; None: every result until the engine closes the connection."""
        async with asyncio.timeout(5):  # a broken fake fails fast instead of hanging
            while count is None or len(self.queue) < count:
                if not (data := await self.reader.read(65536)):
                    assert count is None, "engine closed the connection"
                    break
                self.queue += [self.session.on_frame(p) for p in self.frames.feed(data)]
        n = len(self.queue) if count is None else count
        got, self.queue = self.queue[:n], self.queue[n:]
        return got


def replies(results: list[Result]) -> dict[int, ReplyReady]:
    return {r.correlation_id: r for r in results if isinstance(r, ReplyReady)}


def test_scripted_replies_and_submit_counts() -> None:
    async def run() -> None:
        script = {"a": Script.DEFER, "c": Script.BUSY, "d": Script.NEVER, "e": Script.STOP}
        async with FakeEngine(script) as engine:
            client = await Client.connect(engine)
            ids = client.send(*(submit(key) for key in "abcbde"))  # b is sent twice
            got = await client.recv()  # the engine closes after STOP
            by_id = replies(got)  # a is deferred
            assert list(by_id) == [client.hello_id, ids[1], ids[0], ids[2], ids[3], ids[5]]
            assert client.session.engine_instance == 7
            assert by_id[ids[1]].order == by_id[ids[3]].order  # same key, same order
            assert code(by_id[ids[2]]) is ErrorCode.BUSY
            stopped, refused = got[-2:]  # the event comes first
            assert isinstance(stopped, Event) and isinstance(stopped.value, AlgoStopped)
            assert refused is by_id[ids[5]] and isinstance(refused.error, AlgoStopped)
            (lost,) = client.session.fail_all_pending().values()
            assert isinstance(lost, OutcomeUnknown) and lost.request_key == "d"
            assert client.session.orders_by_key["b"].status is OrderStatus.WORKING
            assert client.session.orders_by_key["a"].price == Decimal("100.05")
            assert engine.submits == {"a": 1, "b": 2, "c": 1, "d": 1, "e": 1}
            client.writer.close()

    asyncio.run(run())


def test_retries_reads_and_events() -> None:
    async def run() -> None:
        plan = [Script.BUSY, Script.REPLY]
        async with FakeEngine({"r": plan}) as engine:
            client = await Client.connect(engine)
            get_r, k = orders_pb2.GetOrder(request_key="r"), submit("k")
            client.send(hello(), submit("r", 5), get_r, submit("r"), k, submit("k", price="100.05"))
            client.send(submit("k", 20))
            _, again, busy, unknown, placed, k1, k2, conflict = await client.recv(8)
            assert code(again) is ErrorCode.INVALID_ARGUMENT  # a second Hello; still usable
            assert code(busy) is ErrorCode.BUSY and code(conflict) is ErrorCode.KEY_CONFLICT
            assert code(unknown) is ErrorCode.UNKNOWN_ORDER  # BUSY recorded nothing
            assert isinstance(k1, ReplyReady) and isinstance(k2, ReplyReady)
            assert k1.order == k2.order is not None  # "100.0500" and "100.05" are the same
            assert engine.submits == {"r": 2, "k": 3}
            assert isinstance(placed, ReplyReady) and placed.order is not None  # r's params differ
            by_id = orders_pb2.GetOrder(engine_order_id=placed.order.engine_order_id)
            subscribe = bus_pb2.Subscribe(instruments=[INFY])
            ids = client.send(get_r, by_id, subscribe, bus_pb2.SnapshotRequest())
            got = replies(await client.recv(4))
            assert got[ids[0]].order == got[ids[1]].order == placed.order
            assert got[ids[2]].envelope.subscribe_result.subscription == subscribe
            assert got[ids[3]].error is None and got[ids[3]].stale_orders == ()
            second = await Client.connect(engine)
            second.send(subscribe)  # ticks only to subscribed connections
            await second.recv(2)
            tick = bus_pb2.Tick(instrument=INFY, last_price=common_pb2.Decimal(value="1.0000"))
            engine.push(session_pb2.Envelope(tick=tick))
            engine.push(session_pb2.Envelope(tick=tick))
            events = await client.recv(2) + await second.recv(2)
            assert [e.seq for e in events if isinstance(e, Event)] == [1, 2, 1, 2]  # per connection
            assert isinstance(events[0], Event) and isinstance(events[0].value, Tick)
            client.writer.close()
            second.writer.close()
        assert plan == [Script.BUSY, Script.REPLY]  # the caller's list is not consumed

    asyncio.run(run())


def test_hello_is_checked_first() -> None:
    invalid, operator = ErrorCode.INVALID_ARGUMENT, hello(session_pb2.ROLE_OPERATOR)
    cases = [(orders_pb2.GetOrder(), invalid), (hello(major=1), ErrorCode.PROTOCOL_INCOMPATIBLE)]
    cases += [(operator, invalid), (hello(deployment_id=""), invalid)]  # only strategy_id

    async def run() -> None:
        async with FakeEngine() as engine:
            for first, error in cases:
                client = await Client.connect(engine, hello=False)
                client.send(first)
                (refused,) = await client.recv()  # then it closes
                assert code(refused) is error and isinstance(refused, ReplyReady)
                assert refused.envelope.hello_ack.engine_instance == 0
                client.writer.close()

    asyncio.run(run())


def test_bad_frame_is_raised() -> None:
    async def run(body_raises: bool) -> None:
        async with FakeEngine() as engine:
            client = await Client.connect(engine, hello=False)
            client.writer.write(encode_frame(b"\xff\xff\xff"))
            with pytest.raises(DecodeError):
                await engine.until(lambda: False)
            (error,) = await client.recv()
            assert isinstance(error, Event) and isinstance(error.value, NotAccepted)
            client.writer.close()
            if body_raises:
                raise KeyError("body")

    with pytest.raises(DecodeError):  # on exit as well
        asyncio.run(run(False))
    with pytest.raises(KeyError) as raised:  # the body's own error wins, with a note
        asyncio.run(run(True))
    assert raised.value.__notes__[0].startswith("fake engine error: DecodeError(")


def test_exit_closes_with_requests_outstanding() -> None:
    async def run() -> tuple[Client, FakeEngine]:
        async with FakeEngine({"d": Script.DEFER, "n": Script.NEVER}) as engine:
            client = await Client.connect(engine)
            client.send(submit("d"), submit("n"))
            await engine.until(lambda: engine.submits.total() == 2)
            engine.timeout = 0.01
            async with asyncio.timeout(1):  # bounds a fake that never times out
                with pytest.raises(TimeoutError):  # the condition never holds
                    await engine.until(lambda: False)
        (ack,) = await client.recv()  # the held reply is dropped, not sent
        assert isinstance(ack, ReplyReady) and ack.error is None
        client.writer.close()
        return client, engine

    client, engine = asyncio.run(run())
    lost = client.session.fail_all_pending().values()
    assert {e.request_key for e in lost if isinstance(e, OutcomeUnknown)} == {"d", "n"}
    assert not os.path.exists(engine.path)
