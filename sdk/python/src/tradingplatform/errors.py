"""SDK exceptions. A broker rejection is not one of them: it is an Order with status REJECTED."""

import enum


class ErrorCode(enum.StrEnum):
    """Why the engine did not accept a request (tp.v1.ErrorCode, lower case, no prefix)."""

    INVALID_ARGUMENT = "invalid_argument"
    CAP_QUANTITY = "cap_quantity"
    CAP_VALUE = "cap_value"
    NO_REFERENCE_PRICE = "no_reference_price"
    PURPOSE_WOULD_INCREASE = "purpose_would_increase"
    PURPOSE_WOULD_FLIP = "purpose_would_flip"
    NO_PLATFORM_POSITION = "no_platform_position"
    AMBIGUOUS_BUCKET = "ambiguous_bucket"
    AMBIGUOUS_EXCEEDS_BROKER_POSITION = "ambiguous_exceeds_broker_position"
    BROKER_POSITION_UNKNOWN = "broker_position_unknown"
    KEY_CONFLICT = "key_conflict"
    BUSY = "busy"
    ALGO_STOPPED = "algo_stopped"
    NOT_STARTED = "not_started"
    UNKNOWN_ORDER = "unknown_order"
    NOT_CANCELLABLE = "not_cancellable"
    ACTION_PENDING = "action_pending"
    PROTOCOL_INCOMPATIBLE = "protocol_incompatible"
    RATE_LIMITED = "rate_limited"
    INTERNAL = "internal"
    NOT_MODIFIABLE = "not_modifiable"
    DEPLOYMENT_ACTIVE = "deployment_active"
    SQUARE_OFF_RUNNING = "square_off_running"


class TradingError(Exception):
    """Base class of every SDK exception."""


class NotAccepted(TradingError):
    """The engine refused the request and recorded nothing, except possibly for code INTERNAL:
    check with get_order(request_key), for a modify or cancel get_order(engine_order_id), before
    sending that again."""

    def __init__(self, code: ErrorCode, message: str = "") -> None:
        super().__init__(code, message)  # args stay the constructor's, so pickle and copy work
        self.code = code
        self.message = message

    def __str__(self) -> str:
        return f"{self.code}: {self.message}" if self.message else str(self.code)


class AlgoStopped(NotAccepted):
    """The deployment was stopped; it stays stopped until the operator starts it again."""

    def __init__(self, message: str = "") -> None:
        super().__init__(ErrorCode.ALGO_STOPPED, message)
        self.args = (message,)


class NotStarted(NotAccepted):
    """The deployment is not ACTIVE: the operator has not started it."""

    def __init__(self, message: str = "") -> None:
        super().__init__(ErrorCode.NOT_STARTED, message)
        self.args = (message,)


class ProtocolIncompatible(NotAccepted):
    """The engine speaks a different major protocol version."""

    def __init__(self, message: str = "") -> None:
        super().__init__(ErrorCode.PROTOCOL_INCOMPATIBLE, message)
        self.args = (message,)


class OutcomeUnknown(TradingError):
    """No usable reply to an order command; the order or the change may exist. Never resent. For a
    submit, look it up with get_order(request_key); for a modify or cancel, engine_order_id is set:
    look it up with get_order(engine_order_id). request_key is "" for a cancel."""

    def __init__(self, request_key: str, engine_order_id: int | None = None) -> None:
        super().__init__(request_key, engine_order_id)
        self.request_key = request_key
        self.engine_order_id = engine_order_id

    def __str__(self) -> str:
        key = f"request key {self.request_key!r}" if self.request_key else ""
        order = "" if self.engine_order_id is None else f"order {self.engine_order_id}"
        return f"outcome unknown for {', '.join(filter(None, (order, key)))}"


class ConnectionClosed(TradingError):
    """No reply: the connection closed (reconnect to continue) or a read timed out. Nothing was
    recorded: the request was not sent, or it only reads (order commands: OutcomeUnknown)."""
