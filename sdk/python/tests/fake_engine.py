"""In-test fake engine: an asyncio Unix-socket server with scripted replies (not tp-engine)."""

import asyncio
import collections
import enum
import shutil
import tempfile
from collections.abc import Callable, Mapping
from pathlib import Path
from typing import Any

from tradingplatform import PROTOCOL_VERSION
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2
from tradingplatform.session import FrameBuffer, encode_frame
from tradingplatform.values import Instrument, format_decimal, parse_decimal

_Envelope = session_pb2.Envelope
_FINAL = {common_pb2.ORDER_STATUS_FILLED, common_pb2.ORDER_STATUS_REJECTED}
_FINAL |= {common_pb2.ORDER_STATUS_CANCELLED, common_pb2.ORDER_STATUS_EXPIRED}
BIG = "k" * 250_000  # a request key; a few of these fill the write buffer


def _invalid(correlation_id: int = 0) -> _Envelope:
    invalid = common_pb2.Error(code=common_pb2.ERROR_CODE_INVALID_ARGUMENT)
    return _Envelope(correlation_id=correlation_id, error=invalid)


def _busy(correlation_id: int) -> _Envelope:  # as the engine: an Envelope error, not a result
    busy = common_pb2.Error(code=common_pb2.ERROR_CODE_BUSY)
    return _Envelope(correlation_id=correlation_id, error=busy)


def _canonical[M: (orders_pb2.SubmitOrder, orders_pb2.ModifyOrder)](command: M) -> M:
    copy = type(command)()  # as fingerprinted
    copy.CopyFrom(command)
    for name in ("price", "trigger_price"):
        if copy.HasField(name):
            getattr(copy, name).value = format_decimal(parse_decimal(getattr(copy, name).value))
    return copy


class Script(enum.Enum):
    """How an order command is answered, per script key: the request key of a SubmitOrder,
    ("modify", key) of a ModifyOrder, ("cancel", engine_order_id) of a CancelOrder. DEFER, STALL,
    and NEVER for a key without an order, also hold a GetOrder by that key, or ("get", id) by id;
    BUSY also refuses a GetOrder by that key or by ("get", id)."""

    REPLY = enum.auto()  # the key's order (WORKING); KEY_CONFLICT if its parameters differ
    NEVER = enum.auto()  # no reply (the order is still recorded)
    BUSY = enum.auto()  # error BUSY; nothing recorded
    DEFER = enum.auto()  # held until the next reply is sent, so replies arrive out of order
    STOP = enum.auto()  # AlgoStopped event, error ALGO_STOPPED, then this connection is closed
    STALL = enum.auto()  # no reply (the order is still recorded); the connection stops reading
    REJECT = enum.auto()  # (modify only) recorded as broker REJECTED, the order's values unchanged


type ScriptKey = str | tuple[str, str | int]


class FakeEngine:
    """script maps a ScriptKey (see Script) to a Script, or to a list of them used one per command
    (then REPLY). A bad frame or a bug in the fake is stored in error and raised from until() and on
    exit. The socket is in a short temporary directory (sun_path is 104 bytes on macOS); exit closes
    every connection, dropping held replies."""

    def __init__(self, script: Mapping[Any, Script | list[Script]] | None = None) -> None:
        self.script = {k: v.copy() if isinstance(v, list) else v for k, v in (script or {}).items()}
        self.submits: collections.Counter[str] = collections.Counter()
        self.requests: list[_Envelope] = []  # every frame received, in order
        self.orders: dict[str, orders_pb2.OrderView] = {}
        self.positions: list[bus_pb2.PositionView] = []  # sent in Snapshot
        self.instance = 7  # HelloAck.engine_instance; change it to act as a restarted engine
        self.instruments = {"NSE:INFY", "NSE:TCS"}  # known; Subscribe to another is refused
        self._subscribed: dict[asyncio.StreamWriter, dict[str, None]] = {}  # per connection
        self._first: dict[str, orders_pb2.SubmitOrder] = {}  # the submit that made each order
        self._modifies: dict[str, tuple[orders_pb2.ModifyOrder, orders_pb2.ModifyView]] = {}
        self.error: Exception | None = None
        self.closed = 0  # connections ended
        self.timeout = 5.0  # for until()
        self._seqs: dict[asyncio.StreamWriter, int] = {}  # connections past Hello -> last seq
        self._received = asyncio.Condition()
        self.resume = asyncio.Event()  # set: connections stalled (Script.STALL) read again

    async def __aenter__(self) -> FakeEngine:
        self._dir = tempfile.mkdtemp(prefix="tp-", dir="/tmp")
        self.path = str(Path(self._dir) / "engine.sock")
        try:
            self._server = await asyncio.start_unix_server(self._serve, self.path)
        except BaseException:
            shutil.rmtree(self._dir)
            raise
        return self

    async def __aexit__(self, kind: object, raised: BaseException | None, tb: object) -> None:
        self.resume.set()
        try:
            self._server.close()
            self._server.close_clients()
            await self._server.wait_closed()
        finally:
            shutil.rmtree(self._dir)
        if self.error is not None:
            if raised is None:
                raise self.error
            raised.add_note(f"fake engine error: {self.error!r}")  # keep the cause visible

    def push(self, event: _Envelope) -> None:
        """Sends a bus event to every connection past Hello, with that connection's next seq; a
        tick only to those subscribed to its instrument."""
        for writer in self._seqs:
            subscribed = self._subscribed[writer]
            if event.HasField("tick") and event.tick.instrument.value not in subscribed:
                continue
            self._seqs[writer] += 1
            event.seq = self._seqs[writer]
            writer.write(encode_frame(event.SerializeToString()))

    def drop(self) -> None:
        """Closes every connection, as a mid-session connection loss."""
        self._server.close_clients()

    async def until(self, check: Callable[[], bool]) -> None:
        """Waits until check() holds, checked again after every frame received; raises error, or
        TimeoutError after timeout seconds."""
        async with asyncio.timeout(self.timeout), self._received:
            await self._received.wait_for(lambda: self.error is not None or check())
        if self.error is not None:
            raise self.error

    async def _serve(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        frames, deferred = FrameBuffer(), list[bytes]()
        try:
            while data := await reader.read(65536):
                for payload in frames.feed(data):
                    script, reply = self._answer(_Envelope.FromString(payload), writer)
                    async with self._received:
                        self._received.notify_all()
                    if script is Script.STOP:
                        self.push(_Envelope(algo_stopped=bus_pb2.AlgoStopped(deployment_id="d1")))
                    if script is Script.STALL:
                        await self.resume.wait()
                        continue
                    frame = encode_frame(reply.SerializeToString())
                    if script is Script.DEFER:
                        deferred.append(frame)
                    elif script is not Script.NEVER:
                        writer.writelines([frame, *deferred])
                        deferred.clear()
                    if script is Script.STOP or writer not in self._seqs:
                        return
                await writer.drain()
        except ConnectionError:
            pass  # the client went away
        except Exception as error:  # a bad frame (WireError, DecodeError) or a bug in the fake
            self.error = error
            writer.write(encode_frame(_invalid().SerializeToString()))
        finally:
            self._seqs.pop(writer, None)
            self._subscribed.pop(writer, None)
            writer.close()
            self.closed += 1
            async with self._received:
                self._received.notify_all()

    def _answer(self, request: _Envelope, writer: asyncio.StreamWriter) -> tuple[Script, _Envelope]:
        self.requests.append(request)
        reply = _Envelope(correlation_id=request.correlation_id)
        body = request.WhichOneof("body")
        script = Script.REPLY
        if body == "hello" and writer not in self._seqs:
            hello, ack = request.hello, reply.hello_ack
            named = hello.strategy_id and hello.deployment_id
            ack.protocol_version.CopyFrom(PROTOCOL_VERSION.to_proto())
            if hello.protocol_version.major != PROTOCOL_VERSION.major:
                ack.error.code = common_pb2.ERROR_CODE_PROTOCOL_INCOMPATIBLE
            elif hello.role != session_pb2.ROLE_STRATEGY or not named:
                ack.error.code = common_pb2.ERROR_CODE_INVALID_ARGUMENT
            else:
                ack.engine_instance = self.instance
                self._seqs[writer] = 0
                self._subscribed[writer] = {}
        elif writer not in self._seqs:  # before a good Hello
            reply = _invalid(request.correlation_id)
        elif body in ("submit_order", "modify_order", "cancel_order"):
            command = getattr(request, body)
            if body == "submit_order":
                key: ScriptKey = command.request_key
                self.submits[command.request_key] += 1
            elif body == "modify_order":
                key = ("modify", command.request_key)
            else:
                key = ("cancel", command.engine_order_id)
            planned = self.script.get(key, Script.REPLY)
            if isinstance(planned, list):
                planned = planned.pop(0) if planned else Script.REPLY
            script = planned
            if script is Script.BUSY:
                reply = _busy(request.correlation_id)
            elif script is Script.STOP:
                reply.order_result.error.code = common_pb2.ERROR_CODE_ALGO_STOPPED
            elif body == "modify_order":
                self._modify(command, reply.order_result, rejected=script is Script.REJECT)
            elif body == "cancel_order":
                self._cancel(command.engine_order_id, reply.order_result)
            elif self._first.setdefault(command.request_key, sent := _canonical(command)) != sent:
                reply.order_result.error.code = common_pb2.ERROR_CODE_KEY_CONFLICT
            else:
                reply.order_result.order.CopyFrom(self._order(sent))
        elif body == "get_order":
            get = request.get_order
            held = self.script.get(get.request_key or ("get", get.engine_order_id))
            unknown = get.request_key not in self.orders  # always by id: NEVER holds
            if held in (Script.DEFER, Script.STALL) or (held is Script.NEVER and unknown):
                script = held
            selector = get.WhichOneof("selector") or ""  # none selects nothing
            found = self._find(selector, getattr(get, selector, None))
            if held is Script.BUSY:
                reply = _busy(request.correlation_id)
            elif found is None:
                reply.order_result.error.code = common_pb2.ERROR_CODE_UNKNOWN_ORDER
            else:
                reply.order_result.order.CopyFrom(found)
        elif body == "subscribe":
            ids = [instrument.value for instrument in request.subscribe.instruments]
            if not ids or not self.instruments.issuperset(ids):
                reply.subscribe_result.error.code = common_pb2.ERROR_CODE_INVALID_ARGUMENT
            else:
                self._subscribed[writer].update(dict.fromkeys(ids))
                for i in self._subscribed[writer]:
                    reply.subscribe_result.subscription.instruments.add(value=i)
        elif body == "snapshot_request":
            listed = [view for view in self.orders.values() if view.status not in _FINAL]
            reply.snapshot_result.snapshot.orders.extend(listed)
            reply.snapshot_result.snapshot.positions.extend(self.positions)
        else:  # including a second Hello
            reply = _invalid(request.correlation_id)
        return script, reply

    def _order(self, submit: orders_pb2.SubmitOrder) -> orders_pb2.OrderView:
        if submit.request_key not in self.orders:
            view = orders_pb2.OrderView(engine_order_id=len(self.orders) + 1, revision=1)
            view.scope = orders_pb2.ORDER_SCOPE_STRATEGY
            view.status = common_pb2.ORDER_STATUS_WORKING
            view.bucket.account, view.bucket.product = "FAKE", submit.product
            view.bucket.instrument.CopyFrom(submit.instrument)
            for name in ("request_key", "side", "order_type", "purpose", "quantity"):
                setattr(view, name, getattr(submit, name))
            for name in ("price", "trigger_price"):
                if submit.HasField(name):
                    getattr(view, name).CopyFrom(getattr(submit, name))
            self.orders[submit.request_key] = view
        return self.orders[submit.request_key]

    def _find(self, field: str, value: object) -> orders_pb2.OrderView | None:  # live, not a copy
        return next((v for v in self.orders.values() if getattr(v, field, 0) == value), None)

    def _modify(
        self, modify: orders_pb2.ModifyOrder, result: orders_pb2.OrderResult, *, rejected: bool
    ) -> None:
        """Applies the present values at once (CONFIRMED), or records a broker REJECTED; the same
        key and parameters again return that key's own action and the order as it is now."""
        modify, view = _canonical(modify), self._find("engine_order_id", modify.engine_order_id)
        names = [n for n in ("quantity", "price", "trigger_price") if modify.HasField(n)]
        first, action = self._modifies.get(modify.request_key, (modify, None))
        if not names:
            result.error.code = common_pb2.ERROR_CODE_INVALID_ARGUMENT
        elif first != modify:
            result.error.code = common_pb2.ERROR_CODE_KEY_CONFLICT
        elif view is None:
            result.error.code = common_pb2.ERROR_CODE_UNKNOWN_ORDER
        elif action is None and view.status in _FINAL:
            result.error.code = common_pb2.ERROR_CODE_NOT_MODIFIABLE
        if view is None or result.HasField("error"):
            return
        if action is None:  # a new key: recorded
            values = {name: getattr(modify, name) for name in names}
            action = orders_pb2.ModifyView(request_key=modify.request_key, **values)
            action.status = orders_pb2.MODIFY_STATUS_CONFIRMED
            if rejected:
                action.status = orders_pb2.MODIFY_STATUS_REJECTED
                action.reject_reason = "price out of range"
            else:
                view.MergeFrom(orders_pb2.OrderView(**values))
            view.last_modify.CopyFrom(action)
            view.revision += 1
            self._modifies[modify.request_key] = modify, action
        result.order.CopyFrom(view)
        result.action.CopyFrom(action)

    def _cancel(self, engine_order_id: int, result: orders_pb2.OrderResult) -> None:
        """Cancels at once; a final order is returned unchanged."""
        view = self._find("engine_order_id", engine_order_id)
        if view is None:
            result.error.code = common_pb2.ERROR_CODE_UNKNOWN_ORDER
            return
        if view.status not in _FINAL:
            view.status = common_pb2.ORDER_STATUS_CANCELLED
            view.revision += 1
        result.order.CopyFrom(view)


def finish(engine: FakeEngine, key: str) -> None:  # without telling the client
    engine.orders[key].status = common_pb2.ORDER_STATUS_FILLED
    engine.orders[key].revision += 1


def tick(engine: FakeEngine, instrument: Instrument, price: str, ns: int = 1) -> None:
    event = _Envelope(tick=bus_pb2.Tick(provider_ns=ns))
    event.tick.instrument.value, event.tick.last_price.value = instrument.id, price
    engine.push(event)


def order_event(engine: FakeEngine, key: str, revision: int) -> None:
    engine.orders[key].revision = revision
    engine.push(_Envelope(order_event=bus_pb2.OrderEvent(order=engine.orders[key])))


def position_view(revision: int, net: int) -> bus_pb2.PositionView:  # NSE:INFY, intraday
    position = bus_pb2.PositionView(revision=revision, platform_net=net, broker_net=-5)
    position.bucket.account, position.bucket.instrument.value = "FAKE", "NSE:INFY"
    position.bucket.product = common_pb2.PRODUCT_INTRADAY
    return position
