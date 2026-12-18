"""Wire protocol version and the compatibility rule shared with native/domain (ADR-0002)."""

import enum
from dataclasses import dataclass

from tradingplatform._proto.tp.v1 import protocol_version_pb2 as _pb

_UINT32_MAX = 2**32 - 1


class CompatReason(enum.StrEnum):
    """Why two protocol versions are (in)compatible; names match tests/vectors."""

    OK = "ok"
    MINOR_DIFFERS = "minor_differs"
    MAJOR_MISMATCH = "major_mismatch"
    LOCAL_UNSET = "local_unset"
    PEER_UNSET = "peer_unset"


@dataclass(frozen=True, slots=True)
class ProtocolVersion:
    """Version of the tp.v<major> wire protocol. Major 0 means unset."""

    major: int
    minor: int

    def __post_init__(self) -> None:
        for name, value in (("major", self.major), ("minor", self.minor)):
            if not 0 <= value <= _UINT32_MAX:
                msg = f"{name} must be a uint32, got {value}"
                raise ValueError(msg)

    def to_proto(self) -> _pb.ProtocolVersion:
        return _pb.ProtocolVersion(major=self.major, minor=self.minor)

    @classmethod
    def from_proto(cls, message: _pb.ProtocolVersion) -> ProtocolVersion:
        return cls(major=message.major, minor=message.minor)


@dataclass(frozen=True, slots=True)
class CompatResult:
    compatible: bool
    reason: CompatReason


PROTOCOL_VERSION = ProtocolVersion(major=1, minor=0)
"""Wire protocol version spoken by this SDK build (same as tpctl)."""


def check_compat(local: ProtocolVersion, peer: ProtocolVersion) -> CompatResult:
    """Compatible iff both majors are equal and non-zero. Local is checked first."""
    if local.major == 0:
        return CompatResult(compatible=False, reason=CompatReason.LOCAL_UNSET)
    if peer.major == 0:
        return CompatResult(compatible=False, reason=CompatReason.PEER_UNSET)
    if local.major != peer.major:
        return CompatResult(compatible=False, reason=CompatReason.MAJOR_MISMATCH)
    if local.minor != peer.minor:
        return CompatResult(compatible=True, reason=CompatReason.MINOR_DIFFERS)
    return CompatResult(compatible=True, reason=CompatReason.OK)
