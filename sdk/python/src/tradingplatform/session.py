"""Sans-IO strategy session shared by the sync and async clients: framing, correlation and caches.

It turns requests into frames and frames into replies and events; it does no I/O (ADR-0005).
"""

import collections
import enum
import struct
from collections.abc import Callable, Iterable
from dataclasses import dataclass
from decimal import Decimal

from google.protobuf.message import DecodeError, Message

from tradingplatform import errors, values
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2
from tradingplatform.errors import ErrorCode, NotAccepted, TradingError
from tradingplatform.protocol import PROTOCOL_VERSION

MAX_FRAME_PAYLOAD = 1_048_576
"""Largest payload, as tp::ipc::max_frame_payload. A frame is a 4-byte big-endian length, then
the payload."""
_HEADER = struct.Struct(">I")
_BODY_FIELD = {
    f.message_type.full_name: f.name
    for f in session_pb2.Envelope.DESCRIPTOR.oneofs_by_name["body"].fields
    if f.message_type is not None
}
_RESULT = dict(hello="hello_ack", subscribe="subscribe_result", snapshot_request="snapshot_result")
_REFUSALS: dict[ErrorCode, Callable[[str], NotAccepted]] = {
    ErrorCode.ALGO_STOPPED: errors.AlgoStopped,
    ErrorCode.NOT_STARTED: errors.NotStarted,
    ErrorCode.PROTOCOL_INCOMPATIBLE: errors.ProtocolIncompatible,
}


class WireError(ValueError):
    """A frame breaks the wire protocol: an incoming frame is oversize or not an Envelope (close
    the connection), or an outgoing payload is oversize (it is not sent). frames holds the payloads
    completed before the error in the same feed."""

    def __init__(self, message: str, frames: list[bytes] | None = None) -> None:
        super().__init__(message)
        self.frames = frames or []


def encode_frame(payload: bytes) -> bytes:
    if len(payload) > MAX_FRAME_PAYLOAD:
        raise WireError(f"payload of {len(payload)} bytes is above {MAX_FRAME_PAYLOAD}")
    return _HEADER.pack(len(payload)) + payload


class FrameBuffer:
    """Splits a byte stream fed in any chunks into payloads, as tp::ipc::FrameDecoder. An oversize
    length raises WireError before its payload is buffered; every later feed raises again."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self._error: str | None = None

    def feed(self, data: bytes) -> list[bytes]:
        if self._error is not None:
            raise WireError(self._error)
        buf, pos, frames = self._buf, 0, list[bytes]()
        buf += data
        while len(buf) - pos >= _HEADER.size:
            (size,) = _HEADER.unpack_from(buf, pos)
            if size > MAX_FRAME_PAYLOAD:
                self._error = f"frame of {size} bytes is above {MAX_FRAME_PAYLOAD}"
                raise WireError(self._error, frames)
            end = pos + _HEADER.size + size
            if len(buf) < end:
                break
            frames.append(bytes(buf[pos + _HEADER.size : end]))
            pos = end
        del buf[:pos]
        return frames

    @property
    def partial(self) -> bool:
        """Part of a frame is buffered; at end of stream that frame is truncated."""
        return bool(self._buf)


@dataclass(frozen=True, slots=True)
class ReplyReady:
    """The one reply to a request. error: not accepted; or, for a reply not understood (empty, not
    convertible, a modify reply without its action, or for another request), what fail() gives.
    order: the cached (highest revision) view for an OrderResult; action: a ModifyOrder reply's own
    modify action. stale_orders: cached non-final orders a Snapshot does not list (also those
    cached before a new engine_instance); GetOrder each one again."""

    correlation_id: int
    envelope: session_pb2.Envelope
    error: TradingError | None = None
    order: values.Order | None = None
    action: values.Modify | None = None
    stale_orders: tuple[int, ...] = ()


@dataclass(frozen=True, slots=True)
class TicksDropped:
    count: int


type EventValue = (
    values.Tick | values.Order | values.Fill | values.Position | TicksDropped | NotAccepted
)


@dataclass(frozen=True, slots=True)
class Event:
    """A bus event; seq is per connection and has a gap where ticks were dropped. NotAccepted is
    AlgoStopped (the deployment was stopped), or an Envelope.error without correlation (seq 0);
    the engine closes the connection after either."""

    seq: int
    value: EventValue


_FULL = "events() buffer full; reconnect() and use its snapshot"


class EventsHeld(collections.deque[EventValue | TradingError]):
    """Events a client holds for events() unread, bounded as aio.EVENTS_BUFFER says."""

    ticks_dropped = 0  # not yet reported

    def push(self, value: EventValue | TradingError, limit: int) -> None:
        """Holds value; raises WireError (close the connection) for an order, fill or position
        event that does not fit."""
        if isinstance(value, TradingError):  # held apart from the limit: one per kind
            for unread in [held for held in self if type(held) is type(value)]:
                self.remove(unread)
                value = unread if unread.args == (_FULL,) else value  # keep the news of a drop
            self.extend([*self._dropped_ticks(), value])
        elif len(self) < limit:
            self.append(value)
        elif isinstance(value, values.Tick | TicksDropped):
            self.ticks_dropped += 1 if isinstance(value, values.Tick) else value.count
        else:
            self.push(errors.ConnectionClosed(_FULL), limit)
            raise WireError(_FULL)

    def take(self) -> EventValue | TradingError:
        value = self.popleft()
        self.extend(self._dropped_ticks())  # space has returned
        return value

    def _dropped_ticks(self) -> tuple[TicksDropped, ...]:
        count, self.ticks_dropped = self.ticks_dropped, 0
        return (TicksDropped(count),) if count else ()


class Session:
    """One strategy's protocol state, kept across reconnects. The caches keep the highest revision
    per order and per bucket, and are cleared when HelloAck reports a new engine_instance; each
    Snapshot sweeps the cleared orders not yet read again (ids survive a restart). An event this
    SDK cannot convert (such as an enum value from a newer engine) is dropped, not fatal: it adds to
    dropped_events and sets last_drop, for the client to log; its seq is then missing. A Snapshot is
    all or nothing: one such value in any of its views fails the whole reply."""

    def __init__(self) -> None:
        self._next_id = 1
        self._pending: dict[int, tuple[str, TradingError, bool]] = {}  # reply, lost error, modify?
        self.engine_instance = 0
        self.ticks: dict[values.Instrument, values.Tick] = {}
        self.orders: dict[int, values.Order] = {}
        self._unswept: dict[int, values.Order] = {}  # orders cleared by a new engine_instance
        self.orders_by_key: dict[str, values.Order] = {}  # the strategy's own orders
        self.positions: dict[values.Bucket, values.Position] = {}
        self._evented: dict[object, int] = {}  # per order id and bucket: last event's revision
        self.dropped_events = 0
        self.last_drop: ValueError | None = None

    def hello(self, strategy_id: str, deployment_id: str) -> tuple[int, bytes]:
        role, version = session_pb2.ROLE_STRATEGY, PROTOCOL_VERSION.to_proto()
        hello = session_pb2.Hello(protocol_version=version, role=role, strategy_id=strategy_id)
        hello.deployment_id = deployment_id
        return self.new_request(hello)

    def new_request(self, body: Message) -> tuple[int, bytes]:
        """Frames body (an Envelope body) with a new correlation id; tracked until its reply."""
        field = _BODY_FIELD[body.DESCRIPTOR.full_name]
        envelope = session_pb2.Envelope(correlation_id=self._next_id)
        getattr(envelope, field).CopyFrom(body)
        frame = encode_frame(envelope.SerializeToString())
        lost: TradingError = errors.ConnectionClosed("no reply")
        if isinstance(body, orders_pb2.SubmitOrder):
            lost = errors.OutcomeUnknown(body.request_key)
        elif isinstance(body, orders_pb2.ModifyOrder):
            lost = errors.OutcomeUnknown(body.request_key, body.engine_order_id)
        elif isinstance(body, orders_pb2.CancelOrder):
            lost = errors.OutcomeUnknown("", body.engine_order_id)
        modify = isinstance(body, orders_pb2.ModifyOrder)
        self._pending[self._next_id] = (_RESULT.get(field, "order_result"), lost, modify)
        self._next_id += 1
        return envelope.correlation_id, frame

    def fail(self, correlation_id: int) -> TradingError | None:
        """Stops waiting for a request (such as on timeout): OutcomeUnknown for an order command,
        else ConnectionClosed; None if not waiting."""
        pending = self._pending.pop(correlation_id, None)
        return None if pending is None else pending[1]

    def forget(self, engine_order_id: int) -> values.Order | None:
        """Drops an order the engine does not know (a sweep's GetOrder answered UNKNOWN_ORDER) from
        the caches and the sweep, never marking it final; returns its last cached view."""
        unswept = self._unswept.pop(engine_order_id, None)
        order = self.orders.pop(engine_order_id, None) or unswept
        if order is not None and self.orders_by_key.get(order.request_key) is order:
            del self.orders_by_key[order.request_key]
        return order

    def snapshot(
        self, reply: ReplyReady, swept: Iterable[values.Order], unknown: Iterable[int]
    ) -> values.Snapshot:
        """The Snapshot for a SnapshotResult reply once each of its stale_orders was read again:
        swept, or answered UNKNOWN_ORDER (unknown: forgotten, reported as last cached)."""
        listed = reply.envelope.snapshot_result.snapshot
        return values.Snapshot(  # the arguments in order: forgotten last, once the rest are built
            tuple(self.orders[view.engine_order_id] for view in listed.orders),
            tuple(self.positions[position_from_proto(view).bucket] for view in listed.positions),
            tuple(swept),
            tuple(order for i in unknown if (order := self.forget(i)) is not None),
        )

    def fail_all_pending(self) -> dict[int, TradingError]:
        """On connection loss: fail for each request still waiting."""
        return {cid: error for cid in list(self._pending) if (error := self.fail(cid)) is not None}

    def on_frame(self, payload: bytes) -> ReplyReady | Event | None:
        """Decodes one payload and updates the caches. None for an event unused, unconvertible, or
        an order or position event not newer than the last event for it (replies do not count; a
        new engine_instance starts again). A reply for an id no longer waited on is still
        returned."""
        envelope = session_pb2.Envelope()
        try:
            envelope.ParseFromString(payload)
        except DecodeError as error:
            raise WireError("frame is not an Envelope") from error
        name = envelope.WhichOneof("body")
        if envelope.correlation_id:
            return self._reply(envelope, name)
        if name == "error":
            return Event(envelope.seq, error_from_proto(envelope.error))
        try:
            value = self._event(envelope, name)
        except ValueError as error:
            self.dropped_events, self.last_drop = self.dropped_events + 1, error
            return None
        return None if value is None else Event(envelope.seq, value)

    def _reply(self, envelope: session_pb2.Envelope, name: str | None) -> ReplyReady:
        cid = envelope.correlation_id
        expected, lost, modify = self._pending.pop(cid, None) or (name, None, False)
        body = envelope if name in (None, "error") else getattr(envelope, name)
        if name in ("error", expected) and hasattr(body, "error") and body.HasField("error"):
            return ReplyReady(cid, envelope, error_from_proto(body.error))
        try:
            armless = "result" in body.DESCRIPTOR.oneofs_by_name and not body.WhichOneof("result")
            if name is None or name != expected or armless:
                raise ValueError(f"{name or 'empty'} reply where {expected} was expected")
            return self._reply_value(cid, envelope, name, modify=modify)
        except ValueError as error:  # an order command's outcome is unknown, a read is INTERNAL
            internal = NotAccepted(ErrorCode.INTERNAL, f"reply not understood: {error}")
            return ReplyReady(
                cid, envelope, lost if isinstance(lost, errors.OutcomeUnknown) else internal
            )

    def _reply_value(
        self, cid: int, envelope: session_pb2.Envelope, name: str, *, modify: bool
    ) -> ReplyReady:
        if name == "hello_ack" and envelope.hello_ack.engine_instance != self.engine_instance:
            self.engine_instance = envelope.hello_ack.engine_instance
            self._unswept.update(self.orders)
            caches = self.ticks, self.orders, self.orders_by_key, self.positions, self._evented
            for cache in caches:
                cache.clear()
        elif name == "order_result":
            result = envelope.order_result
            if modify and not result.HasField("action"):
                raise ValueError("modify reply without its action")
            action = modify_from_proto(result.action) if modify else None
            order = self._put_order(order_from_proto(result.order))
            return ReplyReady(cid, envelope, order=order, action=action)
        elif name == "snapshot_result":
            snapshot = envelope.snapshot_result.snapshot
            orders = [order_from_proto(view) for view in snapshot.orders]
            positions = [position_from_proto(view) for view in snapshot.positions]
            listed = {order.engine_order_id for order in orders}
            cached = {**self._unswept, **self.orders}
            stale = [i for i, o in cached.items() if not (i in listed or o.status.is_terminal)]
            self._unswept = {i: self._unswept[i] for i in stale if i not in self.orders}
            for order in orders:
                self._put_order(order)
            for position in positions:
                _put(self.positions, position.bucket, position)
            return ReplyReady(cid, envelope, stale_orders=tuple(stale))
        return ReplyReady(cid, envelope)

    def _event(self, envelope: session_pb2.Envelope, name: str | None) -> EventValue | None:
        if name == "tick":
            tick = tick_from_proto(envelope.tick)
            self.ticks[tick.instrument] = tick
            return tick
        if name == "order_event":
            order = order_from_proto(envelope.order_event.order)
            self._put_order(order)
            return self._newer_event(order.engine_order_id, order)
        if name == "position_event":
            position = position_from_proto(envelope.position_event.position)
            _put(self.positions, position.bucket, position)
            return self._newer_event(position.bucket, position)
        if name == "fill_event":
            return fill_from_proto(envelope.fill_event.fill)
        if name == "ticks_dropped":
            return TicksDropped(envelope.ticks_dropped.count)
        if name == "algo_stopped":
            stop = envelope.algo_stopped
            try:
                reason = _name(stop, "reason")
            except ValueError:  # a reason from a newer engine: the stop itself must not be dropped
                reason = f"reason {stop.reason}"
            return errors.AlgoStopped(f"{stop.deployment_id} stopped: {reason}")
        return None

    def _newer_event[V: (values.Order, values.Position)](self, key: object, value: V) -> V | None:
        if self._evented.get(key, 0) >= value.revision:
            return None
        self._evented[key] = value.revision
        return value

    def _put_order(self, order: values.Order) -> values.Order:
        order = _put(self.orders, order.engine_order_id, order)
        if order.scope is values.OrderScope.STRATEGY:
            self.orders_by_key[order.request_key] = order
        return order


def _put[K, V: (values.Order, values.Position)](cache: dict[K, V], key: K, new: V) -> V:
    """Stores new unless the cache has the same or a higher revision; returns the cached value."""
    old = cache.get(key)
    if old is not None and old.revision >= new.revision:
        return old
    cache[key] = new
    return new


def _name(message: Message, field: str) -> str:
    """Enum value name without its prefix, in lower case: SIDE_BUY -> "buy". Enums are open
    (Edition 2023), so a number this SDK does not know (a newer engine) raises ValueError."""
    enum_type = message.DESCRIPTOR.fields_by_name[field].enum_type
    if enum_type is None:
        raise TypeError(f"{field} is not an enum field")
    number = getattr(message, field)
    value = enum_type.values_by_number.get(number)
    if value is None:
        raise ValueError(f"unknown {enum_type.name} {number}")
    prefix: str = enum_type.values_by_number[0].name.removesuffix("UNSPECIFIED")
    name: str = value.name
    return name.removeprefix(prefix).lower()


def _enum[E: enum.StrEnum](cls: type[E], message: Message, field: str) -> E:
    return cls(_name(message, field))  # UNSPECIFIED raises ValueError: an engine bug


def error_from_proto(error: common_pb2.Error) -> NotAccepted:
    """The exception for an engine Error; a code this SDK does not know becomes INTERNAL."""
    try:
        code = _enum(ErrorCode, error, "code")
    except ValueError:
        return NotAccepted(ErrorCode.INTERNAL, f"error code {error.code}: {error.message}")
    refusal = _REFUSALS.get(code)
    return refusal(error.message) if refusal else NotAccepted(code, error.message)


def _decimal(message: Message, field: str) -> Decimal | None:
    return values.parse_decimal(getattr(message, field).value) if message.HasField(field) else None


def _optional[T](message: Message, field: str, value: T) -> T | None:
    return value if message.HasField(field) else None


def _bucket(bucket: common_pb2.Bucket) -> values.Bucket:
    instrument = values.Instrument(bucket.instrument.value)
    return values.Bucket(bucket.account, instrument, _enum(values.Product, bucket, "product"))


def order_from_proto(view: orders_pb2.OrderView) -> values.Order:
    if view.engine_order_id == 0:
        raise ValueError("order without an engine_order_id")
    return values.Order(
        engine_order_id=view.engine_order_id,
        revision=view.revision,
        scope=_enum(values.OrderScope, view, "scope"),
        request_key=view.request_key,
        bucket=_bucket(view.bucket),
        side=_enum(values.Side, view, "side"),
        order_type=_enum(values.OrderType, view, "order_type"),
        purpose=_enum(values.Purpose, view, "purpose"),
        quantity=view.quantity,
        price=_decimal(view, "price"),
        trigger_price=_decimal(view, "trigger_price"),
        status=_enum(values.OrderStatus, view, "status"),
        filled_quantity=view.filled_quantity,
        broker_order_id=_optional(view, "broker_order_id", view.broker_order_id),
        reject_reason=_optional(view, "reject_reason", view.reject_reason),
        cancel_pending=view.cancel_pending,
        cancel_unconfirmed=view.cancel_unconfirmed,
        modify_pending=view.modify_pending,
        last_modify=modify_from_proto(view.last_modify) if view.HasField("last_modify") else None,
    )


def modify_from_proto(view: orders_pb2.ModifyView) -> values.Modify:
    return values.Modify(
        request_key=view.request_key,
        status=_enum(values.ModifyStatus, view, "status"),
        quantity=_optional(view, "quantity", view.quantity),
        price=_decimal(view, "price"),
        trigger_price=_decimal(view, "trigger_price"),
        reject_reason=_optional(view, "reject_reason", view.reject_reason),
    )


def position_from_proto(view: bus_pb2.PositionView) -> values.Position:
    present = view.HasField("ambiguity_reason")
    return values.Position(
        bucket=_bucket(view.bucket),
        revision=view.revision,
        platform_net=view.platform_net,
        broker_net=_optional(view, "broker_net", view.broker_net),
        ambiguous=view.ambiguous,
        reason=_enum(values.AmbiguityReason, view, "ambiguity_reason") if present else None,
    )


def fill_from_proto(fill: orders_pb2.FillView) -> values.Fill:
    return values.Fill(
        broker_fill_id=fill.broker_fill_id,
        engine_order_id=_optional(fill, "engine_order_id", fill.engine_order_id),
        bucket=_bucket(fill.bucket),
        side=_enum(values.Side, fill, "side"),
        quantity=fill.quantity,
        price=values.parse_decimal(fill.price.value),
        provider_ns=fill.provider_ns,
        overfill=fill.overfill,
    )


def tick_from_proto(tick: bus_pb2.Tick) -> values.Tick:
    price = values.parse_decimal(tick.last_price.value)
    return values.Tick(values.Instrument(tick.instrument.value), price, tick.provider_ns)


def _number(message: Message, field: str, value: enum.StrEnum) -> int:
    """The enum number for an SDK value: Side.BUY -> SIDE_BUY (the inverse of _name)."""
    enum_type = message.DESCRIPTOR.fields_by_name[field].enum_type
    if enum_type is None:
        raise TypeError(f"{field} is not an enum field")
    prefix: str = enum_type.values_by_number[0].name.removesuffix("UNSPECIFIED")
    number: int = enum_type.values_by_name[prefix + value.upper()].number
    return number


def submit_order(
    request_key: str,
    instrument: values.Instrument,
    side: values.Side,
    quantity: int | None,
    product: values.Product,
    order_type: values.OrderType = values.OrderType.MARKET,
    *,
    price: Decimal | None = None,
    trigger_price: Decimal | None = None,
    purpose: values.Purpose = values.Purpose.ORDER,
) -> orders_pb2.SubmitOrder:
    """The SubmitOrder for SDK values; quantity None (CLOSE, STOPLOSS and TARGET only) leaves it
    absent: the full platform position. A price that is not a Decimal raises TypeError."""
    submit = orders_pb2.SubmitOrder(request_key=request_key, quantity=quantity)
    submit.instrument.value = instrument.id
    enums = dict(side=side, product=product, order_type=order_type, purpose=purpose)
    for field, value in enums.items():
        setattr(submit, field, _number(submit, field, value))
    _set_prices(submit, price, trigger_price)
    return submit


def modify_order(
    engine_order_id: int,
    request_key: str,
    *,
    quantity: int | None = None,
    price: Decimal | None = None,
    trigger_price: Decimal | None = None,
) -> orders_pb2.ModifyOrder:
    """The ModifyOrder for SDK values; a value left None is absent: unchanged. request_key names
    this modify, in its own namespace apart from order keys."""
    modify = orders_pb2.ModifyOrder(request_key=request_key, quantity=quantity)
    modify.engine_order_id = engine_order_id
    _set_prices(modify, price, trigger_price)
    return modify


def cancel_order(engine_order_id: int) -> orders_pb2.CancelOrder:
    return orders_pb2.CancelOrder(engine_order_id=engine_order_id)


def _set_prices(message: Message, price: Decimal | None, trigger_price: Decimal | None) -> None:
    """Sets the ones not None; a price that is not a Decimal raises TypeError."""
    for field, price_value in (("price", price), ("trigger_price", trigger_price)):
        if price_value is not None:
            getattr(message, field).value = values.format_decimal(price_value)


def get_order(order: int | str) -> orders_pb2.GetOrder:
    """By engine order id (an int) or by the strategy's own request key (a str)."""
    if isinstance(order, str):
        return orders_pb2.GetOrder(request_key=order)
    return orders_pb2.GetOrder(engine_order_id=order)


def subscribe(instruments: Iterable[values.Instrument]) -> bus_pb2.Subscribe:
    return bus_pb2.Subscribe(instruments=[common_pb2.InstrumentId(value=i.id) for i in instruments])


def subscription_from_proto(subscription: bus_pb2.Subscribe) -> tuple[values.Instrument, ...]:
    return tuple(values.Instrument(instrument.value) for instrument in subscription.instruments)
