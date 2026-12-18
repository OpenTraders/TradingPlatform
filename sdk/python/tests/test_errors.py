import copy
import pickle

import pytest

from tradingplatform import (
    AlgoStopped,
    ConnectionClosed,
    DecimalError,
    ErrorCode,
    NotAccepted,
    NotStarted,
    OutcomeUnknown,
    ProtocolIncompatible,
    TradingError,
)


def test_not_accepted_carries_code_and_message() -> None:
    error = NotAccepted(ErrorCode.ACTION_PENDING, "modify pending")
    assert error.code == ErrorCode.ACTION_PENDING
    assert error.message == "modify pending"
    assert str(error) == "action_pending: modify pending"


@pytest.mark.parametrize(
    ("error", "code"),
    [
        (AlgoStopped(), ErrorCode.ALGO_STOPPED),
        (NotStarted(), ErrorCode.NOT_STARTED),
        (ProtocolIncompatible(), ErrorCode.PROTOCOL_INCOMPATIBLE),
    ],
)
def test_refusals_are_not_accepted(error: NotAccepted, code: ErrorCode) -> None:
    assert isinstance(error, NotAccepted)
    assert error.code == code


def test_outcome_unknown_keeps_request_key() -> None:
    error = OutcomeUnknown("entry-1")
    assert error.request_key == "entry-1" and error.engine_order_id is None
    assert str(OutcomeUnknown("", 7)) == "outcome unknown for order 7"
    assert str(OutcomeUnknown("m", 7)) == "outcome unknown for order 7, request key 'm'"
    assert not isinstance(error, NotAccepted)


@pytest.mark.parametrize("cls", [NotAccepted, OutcomeUnknown, ConnectionClosed])
def test_all_errors_are_trading_errors(cls: type[Exception]) -> None:
    assert issubclass(cls, TradingError)


def test_decimal_error_is_input_validation() -> None:
    assert issubclass(DecimalError, ValueError)
    assert not issubclass(DecimalError, TradingError)


@pytest.mark.parametrize(
    "error",
    [
        NotAccepted(ErrorCode.BUSY, "x"),
        AlgoStopped("hi"),
        NotStarted(),
        ProtocolIncompatible("v2"),
        OutcomeUnknown("k"),
        OutcomeUnknown("", 7),
        ConnectionClosed("gone"),
    ],
)
def test_pickle_and_copy_keep_fields(error: TradingError) -> None:
    for clone in (pickle.loads(pickle.dumps(error)), copy.copy(error)):  # noqa: S301
        assert type(clone) is type(error)
        assert str(clone) == str(error)
        for field in ("code", "message", "request_key", "engine_order_id"):
            assert getattr(clone, field, None) == getattr(error, field, None)
