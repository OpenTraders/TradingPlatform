from dataclasses import replace
from decimal import Decimal

import pytest

from tradingplatform import (
    AlgoStopped,
    AmbiguityReason,
    Bucket,
    ConnectionClosed,
    ErrorCode,
    Fill,
    Instrument,
    Modify,
    ModifyStatus,
    NotAccepted,
    NotStarted,
    Order,
    OrderScope,
    OrderStatus,
    OrderType,
    OutcomeUnknown,
    Position,
    Product,
    ProtocolIncompatible,
    Purpose,
    Side,
    Tick,
)
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2, session_pb2
from tradingplatform.session import (
    MAX_FRAME_PAYLOAD,
    Event,
    FrameBuffer,
    ReplyReady,
    Session,
    TicksDropped,
    WireError,
    cancel_order,
    encode_frame,
    error_from_proto,
    fill_from_proto,
    get_order,
    modify_from_proto,
    modify_order,
    order_from_proto,
    position_from_proto,
    submit_order,
    tick_from_proto,
)

Envelope = session_pb2.Envelope
INFY = common_pb2.InstrumentId(value="NSE:INFY")
BUCKET = common_pb2.Bucket(account="acct-9", instrument=INFY, product=common_pb2.PRODUCT_DELIVERY)
VALUE_BUCKET = Bucket("acct-9", Instrument("NSE:INFY"), Product.DELIVERY)


def full_view() -> orders_pb2.OrderView:
    view = orders_pb2.OrderView(engine_order_id=7, revision=3, request_key="entry-1", bucket=BUCKET)
    view.scope, view.status = orders_pb2.ORDER_SCOPE_OPERATOR, common_pb2.ORDER_STATUS_REJECTED
    view.side, view.order_type = common_pb2.SIDE_SELL, common_pb2.ORDER_TYPE_SL
    view.purpose, view.quantity, view.filled_quantity = common_pb2.PURPOSE_STOPLOSS, 25, 5
    view.price.value, view.trigger_price.value = "100.0500", "99.5"
    view.broker_order_id, view.reject_reason = "B-1", "no margin"
    view.cancel_pending = view.modify_pending = True
    return view


FULL_ORDER = Order(
    engine_order_id=7,
    revision=3,
    scope=OrderScope.OPERATOR,
    request_key="entry-1",
    bucket=VALUE_BUCKET,
    side=Side.SELL,
    order_type=OrderType.SL,
    purpose=Purpose.STOPLOSS,
    quantity=25,
    price=Decimal("100.05"),
    trigger_price=Decimal("99.5"),
    status=OrderStatus.REJECTED,
    filled_quantity=5,
    broker_order_id="B-1",
    reject_reason="no margin",
    cancel_pending=True,
    modify_pending=True,
)


def test_frames_are_big_endian_split_and_merged() -> None:
    assert encode_frame(b"abc") == b"\0\0\0\3abc"
    assert encode_frame(b"p" * 200)[:4] == b"\0\0\0\xc8"  # high bit set: not sign-extended
    assert FrameBuffer().feed(b"\0\0\x01\x02" + b"y" * 258) == [b"y" * 258]
    stream = encode_frame(b"hello") + encode_frame(b"world") + encode_frame(b"")
    buffer = FrameBuffer()
    byte_by_byte = [f for i in range(len(stream)) for f in buffer.feed(stream[i : i + 1])]
    assert byte_by_byte == [b"hello", b"world", b""] and not buffer.partial
    assert FrameBuffer().feed(stream) == [b"hello", b"world", b""]
    assert buffer.feed(stream[:6]) == [] and buffer.partial
    header_only = FrameBuffer()  # EOF mid-header is a truncated frame too
    assert header_only.feed(stream[:2]) == [] and header_only.partial
    at_cap = b"x" * MAX_FRAME_PAYLOAD
    assert FrameBuffer().feed(encode_frame(at_cap)) == [at_cap]
    with pytest.raises(WireError):
        encode_frame(at_cap + b"x")


@pytest.mark.parametrize("header", [(MAX_FRAME_PAYLOAD + 1).to_bytes(4), b"\xff" * 4])
def test_oversize_frame_is_a_sticky_error(header: bytes) -> None:
    buffer = FrameBuffer()
    with pytest.raises(WireError) as raised:
        buffer.feed(encode_frame(b"ok") + header)
    assert raised.value.frames == [b"ok"]
    with pytest.raises(WireError):
        buffer.feed(encode_frame(b"later"))


CODES = [n for n in common_pb2.ErrorCode.keys() if n != "ERROR_CODE_UNSPECIFIED"]  # noqa: SIM118
REFUSALS = {
    "ALGO_STOPPED": AlgoStopped,
    "NOT_STARTED": NotStarted,
    "PROTOCOL_INCOMPATIBLE": ProtocolIncompatible,
}


@pytest.mark.parametrize("name", CODES)
def test_every_error_code_maps_to_its_exception(name: str) -> None:
    error = error_from_proto(common_pb2.Error(code=name, message="why"))
    code = ErrorCode(name.removeprefix("ERROR_CODE_").lower())  # every proto code is known
    assert error.code is code and error.message == "why"
    assert type(error) is REFUSALS.get(code.name, NotAccepted)


@pytest.mark.parametrize("code", [0, 999])
def test_unknown_error_code_is_internal(code: int) -> None:
    error = error_from_proto(common_pb2.Error(code=code, message="why"))  # type: ignore[arg-type]
    assert error.code is ErrorCode.INTERNAL and error.message == f"error code {code}: why"


def test_order_views_become_orders() -> None:
    assert order_from_proto(full_view()) == FULL_ORDER
    minimal = full_view()  # every optional field absent
    for field in ("price", "trigger_price", "broker_order_id", "reject_reason", "cancel_pending"):
        minimal.ClearField(field)
    minimal.cancel_unconfirmed = True  # flags (F,T,T) here, (T,F,T) in full: any swap fails
    expected = replace(FULL_ORDER, price=None, trigger_price=None, broker_order_id=None)
    expected = replace(expected, reject_reason=None, cancel_pending=False, cancel_unconfirmed=True)
    assert order_from_proto(minimal) == expected


def test_modify_views_become_modifies() -> None:
    rejected = orders_pb2.ModifyView(request_key="move-1", quantity=20, reject_reason="no margin")
    rejected.status, rejected.price.value = orders_pb2.MODIFY_STATUS_REJECTED, "101.50"
    expected = Modify(request_key="move-1", status=ModifyStatus.REJECTED, quantity=20)
    expected = replace(expected, price=Decimal("101.5"), reject_reason="no margin")
    assert modify_from_proto(rejected) == expected
    pending = orders_pb2.ModifyView(request_key="move-2", status=orders_pb2.MODIFY_STATUS_PENDING)
    pending.trigger_price.value = "99"
    only = Modify(request_key="move-2", status=ModifyStatus.PENDING, trigger_price=Decimal("99"))
    assert modify_from_proto(pending) == only  # absent values are None: not changed
    modified = full_view()
    modified.last_modify.CopyFrom(rejected)
    assert order_from_proto(modified) == replace(FULL_ORDER, last_modify=expected)
    with pytest.raises(ValueError, match="unspecified"):
        modify_from_proto(orders_pb2.ModifyView(request_key="move-3"))
    modified.last_modify.status = 999  # type: ignore[assignment]
    with pytest.raises(ValueError, match="unknown ModifyStatus 999"):
        order_from_proto(modified)


def test_modify_replies_carry_their_own_action() -> None:
    session = Session()
    latest = view(1, 3, "a")  # its last modify is another key's
    latest.last_modify.request_key = "move-2"
    latest.last_modify.status = orders_pb2.MODIFY_STATUS_CONFIRMED
    own = {"request_key": "move-1", "status": orders_pb2.MODIFY_STATUS_UNKNOWN, "quantity": 5}
    cid, _ = session.new_request(modify_order(1, "move-1", quantity=5))
    replied = {"order": latest, "action": own}
    ready = session.on_frame(frame(correlation_id=cid, order_result=replied))
    assert isinstance(ready, ReplyReady) and ready.error is None and ready.order is not None
    assert ready.action == Modify(request_key="move-1", status=ModifyStatus.UNKNOWN, quantity=5)
    assert ready.order.last_modify is not None and ready.order.last_modify.request_key == "move-2"
    unspecified = {**own, "status": orders_pb2.MODIFY_STATUS_UNSPECIFIED}
    for result in ({"order": view(1, 4, "a")}, {"order": view(1, 4, "a"), "action": unspecified}):
        cid, _ = session.new_request(modify_order(1, "move-3", quantity=5))
        ready = session.on_frame(frame(correlation_id=cid, order_result=result))
        assert isinstance(ready, ReplyReady) and isinstance(ready.error, OutcomeUnknown)
        assert (ready.error.request_key, ready.error.engine_order_id) == ("move-3", 1)
        assert session.orders[1].revision == 3  # not understood: the cache is unchanged
    cid, _ = session.new_request(get_order(1))  # an action is only read from a modify reply
    ready = session.on_frame(frame(correlation_id=cid, order_result={"order": view(1, 4, "a")}))
    assert isinstance(ready, ReplyReady) and ready.error is None and ready.action is None


def test_bad_order_views_raise() -> None:
    unset, unknown, no_id = full_view(), full_view(), full_view()
    unset.ClearField("side")
    with pytest.raises(ValueError, match="unspecified"):
        order_from_proto(unset)
    unknown.status = 999  # type: ignore[assignment]  # open enum: from a newer engine
    with pytest.raises(ValueError, match="unknown OrderStatus 999"):
        order_from_proto(unknown)
    no_id.engine_order_id = 0
    with pytest.raises(ValueError, match="engine_order_id"):
        order_from_proto(no_id)


def test_fills_positions_and_ticks_become_values() -> None:
    fill = orders_pb2.FillView(broker_fill_id="f1", engine_order_id=7, bucket=BUCKET, overfill=True)
    fill.side, fill.quantity, fill.price.value, fill.provider_ns = common_pb2.SIDE_SELL, 4, "9", 55
    expected = Fill(
        broker_fill_id="f1",
        engine_order_id=7,
        bucket=VALUE_BUCKET,
        side=Side.SELL,
        quantity=4,
        price=Decimal(9),
        provider_ns=55,
        overfill=True,
    )
    assert fill_from_proto(fill) == expected
    fill.ClearField("engine_order_id")  # an external fill
    assert fill_from_proto(fill) == replace(expected, engine_order_id=None)
    position = bus_pb2.PositionView(bucket=BUCKET, revision=4, platform_net=-6)
    unknown = Position(bucket=VALUE_BUCKET, revision=4, platform_net=-6)
    assert position_from_proto(position) == unknown
    position.broker_net = 0
    assert position_from_proto(position) == replace(unknown, broker_net=0)  # zero is not unknown
    position.broker_net, position.ambiguous = 2, True
    position.ambiguity_reason = bus_pb2.AMBIGUITY_REASON_POSITION_MISMATCH
    reason = AmbiguityReason.POSITION_MISMATCH
    mismatch = replace(unknown, broker_net=2, ambiguous=True, reason=reason)
    assert position_from_proto(position) == mismatch
    tick = bus_pb2.Tick(instrument=INFY, last_price=common_pb2.Decimal(value="1.10"), provider_ns=3)
    assert tick_from_proto(tick) == Tick(Instrument("NSE:INFY"), Decimal("1.1"), 3)


def view(engine_order_id: int, revision: int, key: str) -> orders_pb2.OrderView:
    order = full_view()
    order.engine_order_id, order.revision, order.request_key = engine_order_id, revision, key
    order.scope, order.status = orders_pb2.ORDER_SCOPE_STRATEGY, common_pb2.ORDER_STATUS_WORKING
    return order


def submit(key: str) -> orders_pb2.SubmitOrder:
    return orders_pb2.SubmitOrder(request_key=key, instrument=INFY, quantity=10)


def frame(**body: object) -> bytes:
    return Envelope(**body).SerializeToString()  # type: ignore[arg-type]


def reply(cid: int, order: orders_pb2.OrderView) -> bytes:
    return frame(correlation_id=cid, order_result={"order": order})


def position(revision: int, net: int) -> dict[str, object]:
    return {"bucket": BUCKET, "revision": revision, "platform_net": net}


def test_replies_correlate_out_of_order_and_caches_keep_highest_revision() -> None:
    session = Session()
    (a, sent), (b, _) = session.new_request(submit("a")), session.new_request(submit("b"))
    assert (a, b) == (1, 2)  # 0 is a bus event
    assert Envelope.FromString(FrameBuffer().feed(sent)[0]).submit_order.request_key == "a"
    for cid, engine_id, key in ((b, 2, "b"), (a, 1, "a")):
        ready = session.on_frame(reply(cid, view(engine_id, 2, key)))
        assert isinstance(ready, ReplyReady) and ready.correlation_id == cid
        assert ready.order is session.orders[engine_id] is session.orders_by_key[key]
    stale = session.on_frame(reply(a, view(1, 1, "a")))  # a late reply gets the cached view
    assert isinstance(stale, ReplyReady) and stale.order is session.orders[1]
    newer = frame(order_event={"order": view(1, 3, "a")})
    assert isinstance(session.on_frame(newer), Event)
    assert session.on_frame(newer) is None  # a duplicate or older event is dropped
    assert session.orders_by_key["a"].revision == 3
    operator = view(9, 1, "op")
    operator.scope = orders_pb2.ORDER_SCOPE_OPERATOR
    assert isinstance(session.on_frame(frame(order_event={"order": operator})), Event)
    assert 9 in session.orders and "op" not in session.orders_by_key
    tick = frame(seq=3, tick={"instrument": INFY, "last_price": {"value": "101.10"}})
    assert session.on_frame(tick) == Event(3, *session.ticks.values())
    assert session.on_frame(frame(seq=5, ticks_dropped={"count": 4})) == Event(5, TicksDropped(4))
    for revision, net, used in ((2, 6, True), (2, 7, False), (1, 8, False)):
        event = session.on_frame(frame(position_event={"position": position(revision, net)}))
        assert isinstance(event, Event) is used
    assert session.positions[VALUE_BUCKET].platform_net == 6


def test_hello_ack_clears_caches_only_for_a_new_engine_instance() -> None:
    session = Session()
    session.on_frame(frame(order_event={"order": view(1, 1, "a")}))
    session.on_frame(frame(position_event={"position": position(2, 6)}))
    refused = {"engine_instance": 5, "error": {"code": "ERROR_CODE_PROTOCOL_INCOMPATIBLE"}}
    ready = session.on_frame(frame(correlation_id=session.hello("s", "d")[0], hello_ack=refused))
    assert isinstance(ready, ReplyReady) and isinstance(ready.error, ProtocolIncompatible)
    assert session.engine_instance == 0 and session.orders
    ack = session.on_frame(frame(correlation_id=session.hello("s", "d")[0], hello_ack={}))
    assert isinstance(ack, ReplyReady) and ack.error is None
    assert session.orders and session.positions  # the same instance: revisions still compare
    hello, _ = session.hello("s", "d")
    new = session.on_frame(frame(correlation_id=hello, hello_ack={"engine_instance": 5}))
    assert isinstance(new, ReplyReady) and new.error is None and session.engine_instance == 5
    assert not (session.orders or session.orders_by_key or session.positions or session.ticks)

    def sweep() -> tuple[int, ...]:
        cid, _ = session.new_request(bus_pb2.SnapshotRequest())
        ready = session.on_frame(frame(correlation_id=cid, snapshot_result={"snapshot": {}}))
        assert isinstance(ready, ReplyReady)
        return ready.stale_orders

    assert sweep() == sweep() == (1,)  # engine order ids survive a restart; swept until read
    filled = view(1, 1, "a")
    filled.status = common_pb2.ORDER_STATUS_FILLED
    session.on_frame(reply(session.new_request(orders_pb2.GetOrder(engine_order_id=1))[0], filled))
    assert sweep() == () and session.orders[1].status.is_terminal and not session._unswept


def test_forget_drops_an_order_from_the_caches_and_the_sweep() -> None:
    session = Session()
    for order in (view(1, 1, "a"), view(2, 1, "b")):
        session.on_frame(frame(order_event={"order": order}))
    a = session.orders[1]
    assert session.forget(1) == a and session.forget(1) is None
    assert list(session.orders) == [2] and list(session.orders_by_key) == ["b"]
    b = session.orders[2]
    hello, _ = session.hello("s", "d")
    session.on_frame(frame(correlation_id=hello, hello_ack={"engine_instance": 5}))
    assert session.forget(2) == b and not session._unswept  # cleared by the new instance, unswept
    cid, _ = session.new_request(bus_pb2.SnapshotRequest())
    ready = session.on_frame(frame(correlation_id=cid, snapshot_result={"snapshot": {}}))
    assert isinstance(ready, ReplyReady) and ready.stale_orders == ()


def test_snapshot_merges_by_revision_and_lists_stale_orders() -> None:
    session = Session()
    done = view(3, 1, "c")
    done.status = common_pb2.ORDER_STATUS_FILLED
    for order in (view(1, 2, "a"), view(2, 1, "b"), done, view(5, 1, "e")):
        session.on_frame(frame(order_event={"order": order}))
    session.on_frame(frame(position_event={"position": position(2, 6)}))
    cid, _ = session.new_request(bus_pb2.SnapshotRequest())
    listed = {"orders": [view(1, 1, "a"), view(2, 4, "b")], "positions": [position(3, 9)]}
    ready = session.on_frame(frame(correlation_id=cid, snapshot_result={"snapshot": listed}))
    assert isinstance(ready, ReplyReady) and ready.error is None
    assert ready.stale_orders == (5,)  # 3 is final: not stale
    assert session.orders[1].revision == 2 and session.orders_by_key["b"].revision == 4
    assert session.positions[VALUE_BUCKET].platform_net == 9


def test_error_replies_and_connection_errors() -> None:
    session = Session()
    cid, _ = session.new_request(submit("k"))
    busy = {"code": common_pb2.ERROR_CODE_BUSY}
    for body in (Envelope(order_result={"error": busy}), Envelope(error=busy)):  # result or reply
        body.correlation_id = cid
        ready = session.on_frame(body.SerializeToString())
        assert isinstance(ready, ReplyReady) and isinstance(ready.error, NotAccepted)
        assert ready.error.code is ErrorCode.BUSY and ready.order is None
    fatal = session.on_frame(frame(error={"code": "ERROR_CODE_INTERNAL"}))
    assert isinstance(fatal, Event) and isinstance(fatal.value, NotAccepted) and fatal.seq == 0
    with pytest.raises(WireError):
        session.on_frame(b"\xff")


def test_fail_gives_outcome_unknown_for_order_commands_once() -> None:
    session = Session()
    submitted, _ = session.new_request(submit("entry-1"))
    modify, _ = session.new_request(orders_pb2.ModifyOrder(engine_order_id=4, request_key="m"))
    cancel, _ = session.new_request(orders_pb2.CancelOrder(engine_order_id=5))
    reads = [session.hello("s", "d")[0], session.new_request(orders_pb2.GetOrder())[0]]
    reads += [session.new_request(m)[0] for m in (bus_pb2.Subscribe(), bus_pb2.SnapshotRequest())]
    assert str(session.fail(submitted)) == "outcome unknown for request key 'entry-1'"
    assert session.fail(submitted) is None  # once only
    failed = session.fail_all_pending()
    assert set(failed) == {modify, cancel, *reads} and not session.fail_all_pending()
    unknown = [e for e in (failed[modify], failed[cancel]) if isinstance(e, OutcomeUnknown)]
    assert [(e.request_key, e.engine_order_id) for e in unknown] == [("m", 4), ("", 5)]
    assert all(isinstance(failed[c], ConnectionClosed) for c in reads)


def test_unconvertible_events_are_dropped_and_replies_are_not_understood() -> None:
    session = Session()
    newer = view(1, 1, "a")
    newer.status = 999  # type: ignore[assignment]  # open enum: from a newer engine
    assert session.on_frame(frame(seq=1, order_event={"order": newer})) is None
    assert session.dropped_events == 1 and "unknown OrderStatus 999" in str(session.last_drop)
    stop = frame(seq=2, algo_stopped={"deployment_id": "d1", "reason": 999})
    stopped = session.on_frame(stop)  # a stop is never dropped
    assert isinstance(stopped, Event) and isinstance(stopped.value, AlgoStopped)
    assert stopped.value.message == "d1 stopped: reason 999" and session.dropped_events == 1
    for body in [
        Envelope(order_result={"order": newer}),
        Envelope(),
        Envelope(order_result={}),
        Envelope(subscribe_result={"subscription": {}}),  # the wrong type
        Envelope(subscribe_result={"error": {"code": common_pb2.ERROR_CODE_BUSY}}),  # even so
    ]:
        body.correlation_id, _ = session.new_request(submit("k"))
        ready = session.on_frame(body.SerializeToString())
        assert isinstance(ready, ReplyReady) and isinstance(ready.error, OutcomeUnknown)
        assert ready.error.request_key == "k" and session.fail(body.correlation_id) is None
    cid, _ = session.new_request(bus_pb2.SnapshotRequest())
    bad = view(2, 1, "b")
    bad.side = 999  # type: ignore[assignment]
    listed = {"snapshot": {"orders": [view(3, 1, "c"), bad]}}
    ready = session.on_frame(frame(correlation_id=cid, snapshot_result=listed))
    assert isinstance(ready, ReplyReady) and isinstance(ready.error, NotAccepted)
    assert ready.error.code is ErrorCode.INTERNAL and "unknown Side 999" in ready.error.message
    assert not session.orders and session.dropped_events == 1
    session.on_frame(frame(order_event={"order": view(4, 1, "d")}))
    cid, _ = session.new_request(bus_pb2.SnapshotRequest())
    ready = session.on_frame(frame(correlation_id=cid, snapshot_result={}))  # no arm set
    assert isinstance(ready, ReplyReady) and isinstance(ready.error, NotAccepted)
    assert ready.error.code is ErrorCode.INTERNAL and not ready.stale_orders
    cid, _ = session.new_request(bus_pb2.Subscribe())
    ready = session.on_frame(frame(correlation_id=cid, subscribe_result={"subscription": {}}))
    assert isinstance(ready, ReplyReady) and ready.error is None


def test_request_builders() -> None:
    args = "sl-1", Instrument("NSE:INFY"), Side.SELL, 25, Product.DELIVERY, OrderType.SL_M
    stop = submit_order(*args, trigger_price=Decimal("99.50"), purpose=Purpose.STOPLOSS)
    assert (stop.side, stop.order_type) == (common_pb2.SIDE_SELL, common_pb2.ORDER_TYPE_SL_M)
    assert stop.purpose == common_pb2.PURPOSE_STOPLOSS
    assert stop.product == common_pb2.PRODUCT_DELIVERY
    assert (stop.request_key, stop.instrument, stop.quantity) == ("sl-1", INFY, 25)
    assert stop.trigger_price.value == "99.5" and not stop.HasField("price")
    with pytest.raises(TypeError):
        submit_order(*args, price=100.05)  # type: ignore[arg-type]
    assert get_order(7) == orders_pb2.GetOrder(engine_order_id=7)
    assert get_order("sl-1") == orders_pb2.GetOrder(request_key="sl-1")
    move = modify_order(7, "move-1", quantity=20)
    assert move == orders_pb2.ModifyOrder(engine_order_id=7, request_key="move-1", quantity=20)
    assert not move.HasField("price") and not move.HasField("trigger_price")
    move = modify_order(7, "move-2", trigger_price=Decimal("99.50"))
    assert move.trigger_price.value == "99.5" and not move.HasField("quantity")
    with pytest.raises(TypeError):
        modify_order(7, "move-3", price=100.05)  # type: ignore[arg-type]
    assert cancel_order(7) == orders_pb2.CancelOrder(engine_order_id=7)
