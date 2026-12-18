import dataclasses
import enum
from collections.abc import Callable
from decimal import Decimal

import pytest

import tradingplatform
from tradingplatform import (
    Bucket,
    DecimalError,
    Fill,
    Instrument,
    Order,
    OrderScope,
    OrderStatus,
    OrderType,
    Position,
    Product,
    Purpose,
    Side,
    Tick,
)
from tradingplatform._proto.tp.v1 import bus_pb2, common_pb2, orders_pb2

INFY = Instrument("NSE:INFY")
BUCKET = Bucket("AB1234", INFY, Product.INTRADAY)
ENUMS = ["Side", "OrderType", "Product", "Purpose", "OrderStatus", "OrderScope"]
ENUMS += ["AmbiguityReason", "ErrorCode"]
MAX_ID = "NSE:" + "A" * 60
GOOD_IDS = ["NSE:INFY", "NFO:NIFTY26NOVFUT", "NSE:M&M", "NSE:BAJAJ-AUTO", MAX_ID]
BAD_IDS = [MAX_ID + "A", "nse:infy", "NSE:infy", "NSE", "NSE:", ":INFY", "NSE:INFY:EQ", ":"]
BAD_IDS += ["NSE:NIFTY 50", "NSE::INFY", "NSE:INÉ", "", "NSE:A\0B", "NSE:INFY\n"]
BAD_IDS += ["A" * 100_000 + ":"]  # long, so the length check must run first
ORDER = Order(
    engine_order_id=7,
    revision=1,
    scope=OrderScope.STRATEGY,
    request_key="entry-1",
    bucket=BUCKET,
    side=Side.BUY,
    order_type=OrderType.LIMIT,
    purpose=Purpose.ORDER,
    quantity=10,
    price=Decimal("1500.05"),
    status=OrderStatus.REJECTED,
    reject_reason="insufficient funds",
)


@pytest.mark.parametrize("name", ENUMS)
def test_enum_mirrors_proto(name: str) -> None:
    ours: type[enum.StrEnum] = getattr(tradingplatform, name)
    proto = next(getattr(pb, name) for pb in (common_pb2, orders_pb2, bus_pb2) if hasattr(pb, name))
    prefix = proto.Name(0).removesuffix("UNSPECIFIED")
    names = [key.removeprefix(prefix) for key in proto.keys()[1:]]
    assert [member.name for member in ours] == names
    assert [str(member) for member in ours] == [key.lower() for key in names]


def test_terminal_statuses() -> None:
    terminal = {status for status in OrderStatus if status.is_terminal}
    assert terminal == {"filled", "rejected", "cancelled", "expired"}


# Rows from native/domain/tests/instrument_test.cpp.
@pytest.mark.parametrize("text", GOOD_IDS)
def test_instrument_accepts(text: str) -> None:
    assert Instrument(text).id == text


@pytest.mark.parametrize("text", BAD_IDS)
def test_instrument_rejects(text: str) -> None:
    with pytest.raises(ValueError, match="invalid instrument id"):
        Instrument(text)


def test_values_are_frozen() -> None:
    assert ORDER.filled_quantity == 0
    assert ORDER.trigger_price is None
    fill = Fill(
        broker_fill_id="F1",
        engine_order_id=None,
        bucket=BUCKET,
        side=Side.SELL,
        quantity=10,
        price=Decimal("1500.05"),
        provider_ns=0,
    )
    assert not fill.overfill
    with pytest.raises(dataclasses.FrozenInstanceError):
        ORDER.quantity = 20  # type: ignore[misc]


@pytest.mark.parametrize(
    ("make", "error"),
    [
        (lambda: dataclasses.replace(ORDER, price=Decimal("1.00005")), DecimalError),
        (lambda: dataclasses.replace(ORDER, trigger_price=1.5), TypeError),  # type: ignore[arg-type]
        (lambda: Tick(INFY, Decimal("1E+15"), 0), DecimalError),
        (lambda: Tick(INFY, "100", 0), TypeError),  # type: ignore[arg-type]
    ],
)
def test_prices_follow_decimal_rules(make: Callable[[], object], error: type[Exception]) -> None:
    with pytest.raises(error):
        make()


def test_position_defaults() -> None:
    position = Position(bucket=BUCKET, revision=3, platform_net=100)
    assert position.broker_net is None
    assert not position.ambiguous
    assert position.reason is None
