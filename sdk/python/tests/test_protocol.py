import pytest
from tsv_vectors import load_tsv

from tradingplatform import PROTOCOL_VERSION, CompatReason, ProtocolVersion, check_compat

COLUMNS = ["local_major", "local_minor", "peer_major", "peer_minor", "compatible", "reason"]
VECTOR_ROWS = load_tsv("protocol_compat.tsv", COLUMNS)


def test_vectors_present() -> None:
    assert len(VECTOR_ROWS) >= 5


@pytest.mark.parametrize(
    "row",
    VECTOR_ROWS,
    ids=lambda r: "{local_major}.{local_minor}-vs-{peer_major}.{peer_minor}".format(**r),
)
def test_shared_vector(row: dict[str, str]) -> None:
    local = ProtocolVersion(int(row["local_major"]), int(row["local_minor"]))
    peer = ProtocolVersion(int(row["peer_major"]), int(row["peer_minor"]))
    result = check_compat(local, peer)
    assert result.compatible is (row["compatible"] == "true")
    assert result.reason == CompatReason(row["reason"])


def test_proto_round_trip() -> None:
    original = ProtocolVersion(major=3, minor=7)
    wire = original.to_proto().SerializeToString()
    parsed = type(original.to_proto()).FromString(wire)
    assert ProtocolVersion.from_proto(parsed) == original


def test_current_version_is_self_compatible() -> None:
    assert check_compat(PROTOCOL_VERSION, PROTOCOL_VERSION).compatible


@pytest.mark.parametrize(("major", "minor"), [(-1, 0), (0, 2**32)])
def test_rejects_values_outside_uint32(major: int, minor: int) -> None:
    with pytest.raises(ValueError, match="uint32"):
        ProtocolVersion(major, minor)
