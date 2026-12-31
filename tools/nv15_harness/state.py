"""Last-write state of the NV15 PGRAPH method space."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Iterable, Mapping

from .packet import NV04_GRAPH_NOP, Write
from .registry import Registry, default_registry


@dataclass
class Nv15State:
    """A sparse map of PGRAPH method-space byte offsets to written values.

    Methods are not necessarily enabled or validated by the hardware on a
    write; this object therefore deliberately stores words and offers typed
    bit-field access rather than pretending that every field combination is
    legal.  Use ``apply`` for decoded guest/driver writes and the ``put_*``
    helpers when a test starts from a high-level scenario.
    """

    registry: Registry = field(default_factory=default_registry)
    values: dict[int, int] = field(default_factory=dict)

    def apply(self, write: Write) -> None:
        if write.method == NV04_GRAPH_NOP:
            return
        # Raises for NV17-only/unknown methods: a harness dispatch must not
        # silently accept a method the chosen ASIC cannot execute.
        self.registry.at(write.method)
        self.values[write.method] = write.value & 0xFFFFFFFF

    def apply_all(self, writes: Iterable[Write]) -> None:
        for write in writes:
            self.apply(write)

    def raw(self, path: str, index: int = 0) -> int:
        return self.values.get(self.registry.offset(path, index), 0)

    def has(self, path: str, index: int = 0) -> bool:
        return self.registry.offset(path, index) in self.values

    def field(self, path: str, field_name: str, index: int = 0) -> int:
        return self.registry.register(path, index).field(field_name).extract(
            self.raw(path, index)
        )

    def put(self, path: str, value: int, index: int = 0) -> None:
        self.registry.register(path, index)
        self.values[self.registry.offset(path, index)] = value & 0xFFFFFFFF

    def put_fields(self, path: str, index: int = 0, **fields: int | str) -> None:
        self.put(path, self.registry.pack_fields(path, index, **fields), index)

    def snapshot(self) -> Mapping[int, int]:
        return dict(self.values)

    def copy(self) -> "Nv15State":
        return Nv15State(self.registry, dict(self.values))

    # Frequently inspected state in a form convenient for scenario checks.
    @property
    def render_target(self) -> tuple[int, int, int, int]:
        """Return (width, height, format_word, pitch_word)."""

        horiz = self.raw("RT_HORIZ")
        vert = self.raw("RT_VERT")
        return (
            self.registry.field("RT_HORIZ", "W", horiz),
            self.registry.field("RT_VERT", "H", vert),
            self.raw("RT_FORMAT"),
            self.raw("RT_PITCH"),
        )

    @property
    def scissor(self) -> tuple[int, int, int, int]:
        horiz = self.raw("RT_HORIZ")
        vert = self.raw("RT_VERT")
        r = self.registry
        return (
            r.field("RT_HORIZ", "X", horiz),
            r.field("RT_VERT", "Y", vert),
            r.field("RT_HORIZ", "W", horiz),
            r.field("RT_VERT", "H", vert),
        )

    @property
    def color_format(self) -> int:
        return self.registry.field("RT_FORMAT", "COLOR", self.raw("RT_FORMAT"))

    @property
    def depth_format(self) -> int:
        return self.registry.field("RT_FORMAT", "DEPTH", self.raw("RT_FORMAT"))

    @property
    def surface_type(self) -> int:
        return self.registry.field("RT_FORMAT", "TYPE", self.raw("RT_FORMAT"))

    def tex_enabled(self, unit: int) -> bool:
        return bool(self.registry.field("TEX_ENABLE", "ENABLE", self.raw("TEX_ENABLE", unit)))

    def tex_format_name(self, unit: int) -> str:
        r = self.registry
        field = r.register("TEX_FORMAT", unit).field("FORMAT")
        value = field.extract(self.raw("TEX_FORMAT", unit))
        return next((name for name, n in field.values.items() if n == value), f"UNKNOWN({value})")

    def tex_wrap(self, unit: int, axis: str) -> str:
        r = self.registry
        field = r.register("TEX_FORMAT", unit).field("WRAP_" + axis.upper())
        value = field.extract(self.raw("TEX_FORMAT", unit))
        return next((name for name, n in field.values.items() if n == value), f"UNKNOWN({value})")
