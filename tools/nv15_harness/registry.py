"""Typed access to the NV15 PGRAPH method and bit-field registry.

The JSON is an expanded view of Mesa's rules-ng-ng NV10 3D database.  The
current chip is NV15, which Mesa addresses with the NV11_3D (0x96) PGRAPH
object class.  Entries belonging exclusively to NV17 and later are omitted.
"""

from __future__ import annotations

from collections import defaultdict
from dataclasses import dataclass
from functools import lru_cache
import json
from pathlib import Path
from typing import Any, Mapping


@dataclass(frozen=True)
class Field:
    name: str
    low: int
    high: int
    type: str
    values: Mapping[str, int]

    @property
    def width(self) -> int:
        return self.high - self.low + 1

    @property
    def mask(self) -> int:
        return ((1 << self.width) - 1) << self.low

    def extract(self, word: int) -> int:
        return (word >> self.low) & ((1 << self.width) - 1)

    def insert(self, word: int, value: int) -> int:
        if not 0 <= value <= (1 << self.width) - 1:
            raise ValueError(f"{self.name}: {value} does not fit in {self.width} bits")
        return (word & ~self.mask) | (value << self.low)

    def name_of(self, value: int) -> str | None:
        raw = self.extract(value)
        return next((name for name, enum_value in self.values.items() if enum_value == raw), None)


@dataclass(frozen=True)
class Register:
    path: str
    offset: int
    type: str
    values: Mapping[str, int]
    fields: tuple[Field, ...]

    def field(self, name: str) -> Field:
        for item in self.fields:
            if item.name == name:
                return item
        raise KeyError(f"{self.path} has no field {name!r}")

    def enum_name(self, value: int) -> str | None:
        return next((name for name, enum_value in self.values.items() if enum_value == value), None)


class Registry:
    def __init__(self, document: Mapping[str, Any]):
        self.document = document
        self.by_offset: dict[int, Register] = {}
        self.by_name: dict[str, list[Register]] = defaultdict(list)
        for item in document["registers"]:
            fields = tuple(
                Field(
                    field["name"],
                    int(field["low"]),
                    int(field["high"]),
                    field.get("type", "int"),
                    {k: int(v) for k, v in field.get("values", {}).items()},
                )
                for field in item.get("fields", [])
            )
            register = Register(
                item["path"],
                int(item["offset"]),
                item.get("type", ""),
                {k: int(v) for k, v in item.get("values", {}).items()},
                fields,
            )
            if register.offset in self.by_offset:
                raise ValueError(f"duplicate method offset 0x{register.offset:x}")
            self.by_offset[register.offset] = register
            self.by_name[register.path].append(register)

    def register(self, path: str, index: int = 0) -> Register:
        """Return the index-th expanded register with a rules-ng-ng path."""

        if path in self.by_name:
            entries = self.by_name[path]
            if 0 <= index < len(entries):
                return entries[index]
            raise IndexError(f"{path} has {len(entries)} expanded entries, index {index}")
        # Convenient for a few names that are arrays in XML but unique in the
        # generated header.  Keep the fallback strict: exactly one match only.
        suffix = [r for name, entries in self.by_name.items() if name.endswith("_" + path) for r in entries]
        if len(suffix) == 1 and index == 0:
            return suffix[0]
        raise KeyError(f"unknown NV15 register path {path!r}")

    def offset(self, path: str, index: int = 0) -> int:
        return self.register(path, index).offset

    def at(self, offset: int) -> Register:
        try:
            return self.by_offset[offset]
        except KeyError as exc:
            raise KeyError(f"0x{offset:04x} is not an NV15 PGRAPH method") from exc

    def field(self, path: str, field_name: str, value: int, index: int = 0) -> int:
        return self.register(path, index).field(field_name).extract(value)

    def enum_value(self, path: str, name: str, index: int = 0) -> int:
        register = self.register(path, index)
        try:
            return register.values[name]
        except KeyError as exc:
            raise KeyError(f"{path} has no enum value {name!r}") from exc

    def field_enum_value(self, path: str, field_name: str, name: str, index: int = 0) -> int:
        field = self.register(path, index).field(field_name)
        try:
            return field.values[name]
        except KeyError as exc:
            raise KeyError(f"{path}.{field_name} has no enum value {name!r}") from exc

    def pack_fields(self, path: str, index: int = 0, **values: int | str) -> int:
        """Pack named bit fields into a 32-bit method value.

        Field values may be integers or symbolic names from the registry enum.
        """

        register = self.register(path, index)
        word = 0
        for field_name, value in values.items():
            field = register.field(field_name)
            if isinstance(value, str):
                try:
                    value = field.values[value]
                except KeyError as exc:
                    raise KeyError(
                        f"{path}.{field_name} has no enum value {value!r}"
                    ) from exc
            word = field.insert(word, int(value))
        return word

    def count(self) -> int:
        return len(self.by_offset)

    def field_count(self) -> int:
        return sum(len(register.fields) for register in self.by_offset.values())


@lru_cache(maxsize=1)
def default_registry() -> Registry:
    path = Path(__file__).resolve().parents[2] / "specs" / "nv15-3d-registry.json"
    with path.open(encoding="utf-8") as stream:
        return Registry(json.load(stream))
