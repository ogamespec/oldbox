"""NV04-format push-buffer decoding and encoding used by NV10/NV15.

Mesa 7.11.2 (nv04_pushbuf.h) emits a command header as

    (subchannel << 13) | (count << 18) | method

and sets bit 30 for a non-incrementing method.  A subchannel binds an object
with method 0, count 1, and the object handle as its data word.  NV15 is
addressed through the NV11_3D class (0x96), not the older NV10_3D class (0x56).
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import IntEnum
from typing import Iterable, Sequence

from .registry import Registry


class Nv15Class(IntEnum):
    NV04_GRAPH_NOP = 0x0100
    NV10_3D = 0x0056
    NV11_3D = 0x0096  # GeForce2 MX/GTS/Pro/Ultra, including NV15
    NV17_3D = 0x0099


METHOD_MASK = 0x1FFF
SUBCHANNEL_SHIFT = 13
SUBCHANNEL_MASK = 0x7
COUNT_SHIFT = 18
COUNT_MASK = 0xFFF
NON_INCREMENTING = 1 << 30
NV04_GRAPH_NOP = Nv15Class.NV04_GRAPH_NOP


class DecodeError(ValueError):
    pass


@dataclass(frozen=True)
class BindObject:
    """A PGRAPH (or other object) bound to a PFIFO subchannel."""

    subchannel: int
    handle: int
    word_index: int


@dataclass(frozen=True)
class Write:
    """One decoded data word addressed to a PGRAPH method."""

    subchannel: int
    method: int
    value: int
    non_incrementing: bool
    word_index: int

def encode_header(
    method: int, count: int, subchannel: int = 0, non_incrementing: bool = False
) -> int:
    if not 0 <= method <= METHOD_MASK:
        raise ValueError(f"method 0x{method:x} does not fit in 13 bits")
    if not 1 <= count <= COUNT_MASK:
        raise ValueError(f"count {count} is outside 1..{COUNT_MASK}")
    if not 0 <= subchannel <= SUBCHANNEL_MASK:
        raise ValueError(f"subchannel {subchannel} is outside 0..7")
    header = (subchannel << SUBCHANNEL_SHIFT) | (count << COUNT_SHIFT) | method
    return header | (NON_INCREMENTING if non_incrementing else 0)


def decode_header(header: int) -> tuple[int, int, int, bool]:
    if header & 0x80000000:
        raise DecodeError(f"push word 0x{header:08x}: bit 31 is reserved")
    if header & 0x00030000:
        raise DecodeError(f"push word 0x{header:08x}: bits 16..17 are reserved")
    method = header & METHOD_MASK
    count = (header >> COUNT_SHIFT) & COUNT_MASK
    subchannel = (header >> SUBCHANNEL_SHIFT) & SUBCHANNEL_MASK
    if count == 0:
        raise DecodeError(f"push word 0x{header:08x}: zero data count")
    return method, count, subchannel, bool(header & NON_INCREMENTING)


class PushBuilder:
    """Small in-memory writer for synthetic GL/Direct3D captures."""

    def __init__(self) -> None:
        self.words: list[int] = []

    def bind(self, subchannel: int, handle: int) -> "PushBuilder":
        self.words += [encode_header(0, 1, subchannel), handle & 0xFFFFFFFF]
        return self

    def ring(
        self,
        subchannel: int,
        method: int,
        values: Iterable[int],
        *,
        non_incrementing: bool = False,
    ) -> "PushBuilder":
        data = [int(value) & 0xFFFFFFFF for value in values]
        if not data:
            raise ValueError("a ring packet needs at least one data word")
        if len(data) > COUNT_MASK:
            raise ValueError("a single packet cannot hold more than 4095 data words")
        self.words.append(encode_header(method, len(data), subchannel, non_incrementing))
        self.words.extend(data)
        return self


class CommandDecoder:
    """Decode a push-buffer into PGRAPH writes, tracking subchannel objects."""

    def __init__(self, registry: Registry, objects: dict[int, Nv15Class] | None = None):
        self.registry = registry
        self.objects: dict[int, Nv15Class] = dict(objects or {})
        self.bindings: list[BindObject] = []
        self.writes: list[Write] = []
        self._bound: dict[int, int] = {}

    def decode(self, words: Sequence[int], *, allow_unbound: bool = False) -> list[Write]:
        self.bindings = []
        self.writes = []
        index = 0
        data_end = len(words)
        while index < data_end:
            header_index = index
            header = int(words[index]) & 0xFFFFFFFF
            method, count, subchannel, non_incrementing = decode_header(header)
            index += 1
            if index + count > data_end:
                raise DecodeError(
                    f"word {header_index}: packet needs {count} data words, "
                    f"only {data_end - index} remain"
                )
            values = words[index : index + count]
            index += count
            if method == 0 and count == 1 and not non_incrementing:
                handle = int(values[0]) & 0xFFFFFFFF
                self._bound[subchannel] = handle
                self.bindings.append(BindObject(subchannel, handle, header_index))
                continue
            handle = self._bound.get(subchannel)
            object_class = self.objects.get(handle) if handle is not None else None
            if object_class is None and not allow_unbound:
                raise DecodeError(
                    f"word {header_index}: subchannel {subchannel} is not bound to a known object"
                )
            if object_class is not None and object_class != Nv15Class.NV11_3D:
                # The harness only interprets the NV15 3D object.  Other
                # engines (2D, DMA, video) are outside this decoder's scope.
                continue
            for word_offset, value in enumerate(values):
                data_method = method if non_incrementing else method + 4 * word_offset
                data_method &= 0xFFFF
                if data_method == NV04_GRAPH_NOP:
                    # NV04_GRAPH_NOP is a real FIFO fence/no-op, not a 3D
                    # register write; keep it out of the state write list.
                    continue
                if data_method not in self.registry.by_offset:
                    raise DecodeError(
                        f"word {header_index}: method 0x{data_method:04x} is not in the "
                        "NV15 PGRAPH registry (NV17-only or unknown)"
                    )
                self.writes.append(
                    Write(subchannel, data_method, int(value) & 0xFFFFFFFF, non_incrementing, header_index)
                )
        return list(self.writes)


def decode_with_registry(
    words: Sequence[int],
    registry: Registry,
    objects: dict[int, Nv15Class] | None = None,
) -> tuple[list[Write], list[BindObject]]:
    decoder = CommandDecoder(registry, objects)
    writes = decoder.decode(words)
    return writes, decoder.bindings
