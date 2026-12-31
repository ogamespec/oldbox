"""Command-line front end for the NV15 research harness."""

from __future__ import annotations

import argparse
import json

from .registry import default_registry
from .scenarios import FEATURES, feature_report_lines


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("report", help="print the OpenGL/Direct3D feature coverage matrix")
    sub.add_parser("verify", help="validate the embedded NV15 method registry")
    args = parser.parse_args(argv)

    if args.command == "report":
        db = default_registry()
        print("NV15 harness coverage matrix")
        print(f"registry: {db.count()} expanded method dwords, {db.field_count()} bit fields")
        for status in ("functional", "register", "deferred"):
            print(f"{status}: {sum(item.status == status for item in FEATURES)}")
        print()
        for line in feature_report_lines():
            print(line)
        return 0

    db = default_registry()
    assert db.count() == 583
    assert db.field_count() == 313
    assert db.offset("RT_FORMAT") == 0x208
    assert db.offset("RC_FINAL0") == 0x288
    assert db.offset("VTXBUF_BATCH") == 0x1400
    assert not any(offset in db.by_offset for offset in (0x2BC, 0xD5C, 0x1658))
    assert all(offset % 4 == 0 for offset in db.by_offset)
    for register in db.by_offset.values():
        for field in register.fields:
            assert 0 <= field.low <= field.high < 32
            assert all(0 <= value <= (1 << field.width) - 1
                       for value in field.values.values())
    print(json.dumps({
        "methods": db.count(),
        "bitfields": db.field_count(),
        "feature_rows": len(FEATURES),
        "statuses": {s: sum(item.status == s for item in FEATURES)
                     for s in ("functional", "register", "deferred")},
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
