"""Exact decimals (as tp::domain::Decimal, on decimal.Decimal), enums and value types (ADR-0005)."""

import decimal
import enum
import re
from dataclasses import dataclass
from typing import Literal

_PLACES = 4
_SCALE = 10**_PLACES
_INT64_MIN, _INT64_MAX = -(2**63), 2**63 - 1
_MAX_WHOLE_DIGITS = 15  # 922337203685477
_DECIMAL_TEXT = re.compile(r"(-?)([0-9]+)(?:\.([0-9]{1,4}))?")
# Disjoint classes around one ":", so matching is linear; the length is checked first.
_INSTRUMENT_ID = re.compile(r"[A-Z]+:[A-Z0-9&._-]+")
_MAX_ID_LENGTH = 64


class DecimalError(ValueError):
    """kind is "syntax" (malformed, or more than 4 places) or "overflow" (outside int64 / 10^4)."""

    def __init__(self, kind: Literal["syntax", "overflow"], value: object) -> None:
        super().__init__(f"decimal {kind} error: {value!r}")
        self.kind = kind


def _checked(scaled: int, value: object) -> int:
    if not _INT64_MIN <= scaled <= _INT64_MAX:
        raise DecimalError("overflow", value)
    return scaled


def _parse_scaled(text: str) -> int:
    match = _DECIMAL_TEXT.fullmatch(text)
    if match is None:
        raise DecimalError("syntax", text)
    sign, whole, frac = match.groups()
    if len(whole.lstrip("0")) > _MAX_WHOLE_DIGITS:
        raise DecimalError("overflow", text)
    magnitude = int(whole.lstrip("0") or "0") * _SCALE + int((frac or "").ljust(_PLACES, "0"))
    return _checked(-magnitude if sign else magnitude, text)


def _scaled(value: decimal.Decimal) -> int:
    if not isinstance(value, decimal.Decimal):
        raise TypeError(f"expected decimal.Decimal, got {type(value).__name__}")
    if not value.is_finite():
        raise DecimalError("syntax", value)
    if value.is_zero():
        return 0
    sign, digits, raw_exponent = value.as_tuple()
    exponent = int(raw_exponent)  # finite, so an int
    drop = max(0, -_PLACES - exponent)  # digits beyond 4 places; they must all be zero
    kept = len(digits) - drop
    if any(digits[max(0, kept) :]):
        raise DecimalError("syntax", value)
    if value.adjusted() >= _MAX_WHOLE_DIGITS:
        raise DecimalError("overflow", value)
    magnitude = int("".join(map(str, digits[:kept]))) * 10 ** (exponent + drop + _PLACES)
    return _checked(-magnitude if sign else magnitude, value)


def _format_scaled(scaled: int) -> str:
    whole, frac = divmod(abs(scaled), _SCALE)
    sign = "-" if scaled < 0 else ""
    return f"{sign}{whole}.{frac:04d}".rstrip("0") if frac else f"{sign}{whole}"


def _from_scaled(scaled: int) -> decimal.Decimal:
    return decimal.Decimal(_format_scaled(scaled))


def parse_decimal(text: str) -> decimal.Decimal:
    """Strict -?\\d+(\\.\\d{1,4})?, never rounded; the result is canonical."""
    return _from_scaled(_parse_scaled(text))


def format_decimal(value: decimal.Decimal) -> str:
    """Canonical text: trailing zeros dropped, never "-0"."""
    return _format_scaled(_scaled(value))


def add_decimal(a: decimal.Decimal, b: decimal.Decimal) -> decimal.Decimal:
    return _from_scaled(_checked(_scaled(a) + _scaled(b), (a, b)))


def sub_decimal(a: decimal.Decimal, b: decimal.Decimal) -> decimal.Decimal:
    return _from_scaled(_checked(_scaled(a) - _scaled(b), (a, b)))


def mul_decimal(a: decimal.Decimal, factor: int) -> decimal.Decimal:
    if type(factor) is not int:
        raise TypeError(f"factor must be an int, got {type(factor).__name__}")
    return _from_scaled(_checked(_scaled(a) * _checked(factor, factor), (a, factor)))


def is_multiple_of(value: decimal.Decimal, step: decimal.Decimal) -> bool:
    """A step <= 0 is never satisfied."""
    step_scaled = _scaled(step)
    return step_scaled > 0 and _scaled(value) % step_scaled == 0


# Enum values are the proto names without the prefix, in lower case (as in native/domain).
Side = enum.StrEnum("Side", "BUY SELL")
OrderType = enum.StrEnum("OrderType", "MARKET LIMIT SL SL_M")
Product = enum.StrEnum("Product", "INTRADAY DELIVERY NORMAL")
Purpose = enum.StrEnum("Purpose", "ORDER CLOSE STOPLOSS TARGET")


class OrderStatus(enum.StrEnum):
    PENDING_SUBMIT = "pending_submit"
    WORKING = "working"
    PARTIALLY_FILLED = "partially_filled"
    FILLED = "filled"
    REJECTED = "rejected"
    CANCELLED = "cancelled"
    EXPIRED = "expired"
    UNKNOWN = "unknown"

    @property
    def is_terminal(self) -> bool:
        """FILLED, REJECTED, CANCELLED and EXPIRED are final; UNKNOWN is not."""
        return self in _TERMINAL


_TERMINAL = frozenset(OrderStatus[n] for n in ("FILLED", "REJECTED", "CANCELLED", "EXPIRED"))


OrderScope = enum.StrEnum("OrderScope", "STRATEGY OPERATOR")
AmbiguityReason = enum.StrEnum("AmbiguityReason", "EXTERNAL_FILL POSITION_MISMATCH OVERFILL")
ModifyStatus = enum.StrEnum("ModifyStatus", "PENDING CONFIRMED REJECTED UNKNOWN")


@dataclass(frozen=True, slots=True)
class Instrument:
    """Exact id "EXCHANGE:SYMBOL", e.g. "NSE:INFY"; never rewritten."""

    id: str

    def __post_init__(self) -> None:
        if len(self.id) > _MAX_ID_LENGTH or _INSTRUMENT_ID.fullmatch(self.id) is None:
            raise ValueError(f"invalid instrument id {self.id!r}")


def _check_prices(*prices: decimal.Decimal | None) -> None:
    for price in prices:
        if price is not None:
            _scaled(price)  # DecimalError or TypeError if it breaks the price rules


@dataclass(frozen=True, slots=True)
class Bucket:
    account: str
    instrument: Instrument
    product: Product


@dataclass(frozen=True, slots=True, kw_only=True)
class Modify:
    """ModifyView: one modify action. The values are as requested, None if not changed; a broker
    rejection is status REJECTED with reject_reason, and UNKNOWN keeps the order's values."""

    request_key: str
    status: ModifyStatus
    quantity: int | None = None
    price: decimal.Decimal | None = None
    trigger_price: decimal.Decimal | None = None
    reject_reason: str | None = None

    def __post_init__(self) -> None:
        _check_prices(self.price, self.trigger_price)


@dataclass(frozen=True, slots=True, kw_only=True)
class Order:
    """OrderView: last confirmed values. A broker rejection is an Order with status REJECTED."""

    engine_order_id: int
    revision: int
    scope: OrderScope
    request_key: str
    bucket: Bucket
    side: Side
    order_type: OrderType
    purpose: Purpose
    quantity: int
    price: decimal.Decimal | None = None
    trigger_price: decimal.Decimal | None = None
    status: OrderStatus
    filled_quantity: int = 0
    broker_order_id: str | None = None
    reject_reason: str | None = None
    cancel_pending: bool = False
    cancel_unconfirmed: bool = False
    modify_pending: bool = False
    last_modify: Modify | None = None  # the latest modify action; None if never modified

    def __post_init__(self) -> None:
        _check_prices(self.price, self.trigger_price)


@dataclass(frozen=True, slots=True)
class Modified:
    """A modify reply: the order, and action, that modify key's own outcome (also when replayed;
    order.last_modify is the order's latest modify, perhaps another key's)."""

    order: Order
    action: Modify


@dataclass(frozen=True, slots=True, kw_only=True)
class Fill:
    broker_fill_id: str
    engine_order_id: int | None  # None for an external fill
    bucket: Bucket
    side: Side
    quantity: int
    price: decimal.Decimal
    provider_ns: int
    overfill: bool = False

    def __post_init__(self) -> None:
        _scaled(self.price)


@dataclass(frozen=True, slots=True)
class Tick:
    instrument: Instrument
    last_price: decimal.Decimal
    provider_ns: int

    def __post_init__(self) -> None:
        _scaled(self.last_price)


@dataclass(frozen=True, slots=True, kw_only=True)
class Position:
    """Signed nets; broker_net is None until a broker report arrives. reason is set if ambiguous."""

    bucket: Bucket
    revision: int
    platform_net: int
    broker_net: int | None = None
    ambiguous: bool = False
    reason: AmbiguityReason | None = None


@dataclass(frozen=True, slots=True)
class Snapshot:
    """AsyncClient.snapshot()'s result, as cached (highest revisions)."""

    orders: tuple[Order, ...]
    positions: tuple[Position, ...]
    swept: tuple[Order, ...]
    unknown: tuple[Order, ...]  # swept orders the engine did not know (UNKNOWN_ORDER), as cached
    unsubscribed: tuple[Instrument, ...] = ()  # dropped by reconnect(): unknown to the engine
