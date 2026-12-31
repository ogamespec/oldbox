"""Host-side NV15 research harness tests (OpenGL and Direct3D mechanisms)."""

from __future__ import annotations

import hashlib
import math
from pathlib import Path
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from tools.nv15_harness import (  # noqa: E402
    BindObject,
    CommandDecoder,
    DecodeError,
    Nv15Class,
    Nv15State,
    PushBuilder,
    Registry,
    Write,
    default_registry,
    encode_header,
)
from tools.nv15_harness import packet, pipeline  # noqa: E402
from tools.nv15_harness.pipeline import (  # noqa: E402
    BLEND_CONSTANT_ALPHA,
    BLEND_CONSTANT_COLOR,
    BLEND_DST_ALPHA,
    BLEND_DST_COLOR,
    BLEND_ONE,
    BLEND_ONE_MINUS_CONSTANT_ALPHA,
    BLEND_ONE_MINUS_CONSTANT_COLOR,
    BLEND_ONE_MINUS_DST_ALPHA,
    BLEND_ONE_MINUS_DST_COLOR,
    BLEND_ONE_MINUS_SRC_ALPHA,
    BLEND_ONE_MINUS_SRC_COLOR,
    BLEND_SRC_ALPHA,
    BLEND_SRC_ALPHA_SATURATE,
    BLEND_SRC_COLOR,
    BLEND_ZERO,
    CULL_BACK,
    CULL_FRONT,
    CULL_FRONT_AND_BACK,
    EQ_ADD,
    EQ_MAX,
    EQ_MIN,
    EQ_REVERSE_SUBTRACT,
    EQ_SUBTRACT,
    FRONT_FACE_CCW,
    FRONT_FACE_CW,
    RC_MAPPING,
    RC_USAGE,
    RC_VARIABLES,
    STENCIL_DECR,
    STENCIL_DECR_WRAP,
    STENCIL_INCR,
    STENCIL_INCR_WRAP,
    STENCIL_INVERT,
    STENCIL_KEEP,
    STENCIL_REPLACE,
    STENCIL_ZERO,
)
from tools.nv15_harness.scenarios import (  # noqa: E402
    D3D_SUBCHANNEL,
    FEATURES,
    GL_SUBCHANNEL,
    OBJECT_HANDLE,
    bind_objects,
    capabilities_for,
    feature_report_lines,
    start_stream,
    subchannel_for,
)


def fbits(value: float) -> int:
    return struct.unpack("<I", struct.pack("<f", value))[0]


def fvalue(bits: int) -> float:
    return struct.unpack("<f", struct.pack("<I", bits))[0]


def decode_builder(builder: PushBuilder, db: Registry) -> list[Write]:
    return CommandDecoder(db, bind_objects()).decode(builder.words)


def rc_in(entries: dict[str, tuple[str, str, str]]) -> int:
    """Build an RC_IN_x/FINAL word from A/B/C/D entries (source, usage, map)."""

    shifts = {"A": 24, "B": 16, "C": 8, "D": 0}
    word = 0
    for slot, (source, usage, mapping) in entries.items():
        if isinstance(source, str):
            source = RC_VARIABLES[source]
        if isinstance(usage, str):
            usage = RC_USAGE[usage]
        if isinstance(mapping, str):
            mapping = RC_MAPPING[mapping]
        shift = shifts[slot]
        word |= source << shift
        word |= usage << (shift + 4)
        word |= mapping << (shift + 5)
    return word


def rc_out(
    db: Registry,
    path: str = "RC_OUT_RGB",
    *,
    route: str = "AB",
    scale: str = "NONE",
    bias: bool = False,
    dot_ab: bool = False,
) -> int:
    fields: dict[str, int | str] = {
        "CD_OUTPUT": "ZERO", "AB_OUTPUT": "ZERO", "SUM_OUTPUT": "ZERO",
        "BIAS": "BIAS_BY_NEGATIVE_ONE_HALF" if bias else "NONE",
        "SCALE": scale,
    }
    fields[route + "_OUTPUT"] = "SPARE0"
    if dot_ab:
        fields["AB_DOT_PRODUCT"] = 1
    return db.pack_fields(path, **fields)


def final1_word(entries: dict[str, tuple[str, str, str]]) -> int:
    shifts = {"E": 24, "F": 16, "G": 8}
    word = 0
    for slot, (source, usage, mapping) in entries.items():
        if isinstance(source, str):
            source = RC_VARIABLES[source]
        if isinstance(usage, str):
            usage = RC_USAGE[usage]
        if isinstance(mapping, str):
            mapping = RC_MAPPING[mapping]
        shift = shifts[slot]
        word |= source << shift
        word |= usage << (shift + 4)
        word |= mapping << (shift + 5)
    return word


class Nv15RegistryAndBusTests(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.db = default_registry()

    def test_registry_shape(self) -> None:
        db = self.db
        self.assertEqual(db.count(), 583)
        self.assertEqual(db.field_count(), 313)
        self.assertEqual(db.count(), len(db.by_offset))
        self.assertEqual(max(db.by_offset), 0x1800)
        for offset, reg in db.by_offset.items():
            self.assertEqual(offset & 3, 0, f"unaligned method 0x{offset:x}")
            for field in reg.fields:
                self.assertLessEqual(0, field.low, reg.path)
                self.assertLessEqual(field.low, field.high, reg.path)
                self.assertLessEqual(field.high, 31, reg.path)
                self.assertLessEqual(field.mask, 0xFFFFFFFF, reg.path)
                for name, value in field.values.items():
                    self.assertGreaterEqual(value, 0, f"{reg.path}.{field.name}.{name}")
                    self.assertLessEqual(
                        value, (1 << field.width) - 1, f"{reg.path}.{field.name}.{name}"
                    )
        # The included headers and registry are the only normative table used
        # by the harness; changing the vendored Mesa header is a conscious act.
        header = ROOT / "third_party" / "mesa" / "nv10_3d.xml.h"
        # core.autocrlf=true gives a CRLF work tree on Windows; the vendored
        # blob and its recorded digest are LF-normalized.
        header_bytes = header.read_bytes().replace(b"\r\n", b"\n")
        self.assertEqual(
            hashlib.sha256(header_bytes).hexdigest(),
            "032f1427ae2a572ff958569c216af2ecb47cdc8f6fcafc387a47265aa07501b4",
        )
        self.assertIn(b"#define NV10_3D_RT_FORMAT", header_bytes)

    def test_offsets_pin_mesa_names(self) -> None:
        db = self.db
        expected = {
            "DMA_NOTIFY": 0x180,
            "RT_HORIZ": 0x200,
            "RT_FORMAT": 0x208,
            "TEX_FORMAT": 0x220,
            "TEX_ENABLE": 0x228,
            "RC_IN_ALPHA": 0x260,
            "RC_IN_RGB": 0x268,
            "RC_FINAL0": 0x288,
            "BLEND_FUNC_ENABLE": 0x304,
            "BLEND_FACTOR_SRC": 0x344,
            "DEPTH_FUNC": 0x354,
            "COLOR_MASK": 0x358,
            "ENABLED_LIGHTS": 0x3BC,
            "COLOR_LOGIC_OP_ENABLE": 0xD40,
            "VTXBUF_BEGIN_END": 0x13FC,
            "VTXBUF_BATCH": 0x1400,
        }
        for path, offset in expected.items():
            self.assertEqual(db.offset(path), offset, path)
        self.assertEqual(db.offset("TEX_ENABLE", 1), 0x22C)
        self.assertEqual(db.offset("RC_IN_RGB", 1), 0x26C)
        self.assertEqual(db.offset("VTXBUF_FMT", 7), 0xD3C)
        self.assertEqual(db.offset("MODELVIEW_MATRIX", 16), 0x440)
        self.assertEqual(db.offset("LIGHT_AMBIENT_R", 7), 0xB80)
        self.assertEqual(db.offset("LIGHT_SPOT_CUTOFF", 7 * 7), 0x840 + 7 * 0x80)

    def test_constant_table_matches_registry(self) -> None:
        db = self.db
        for name, value in {
            "ZERO": BLEND_ZERO,
            "ONE": BLEND_ONE,
            "SRC_COLOR": BLEND_SRC_COLOR,
            "ONE_MINUS_SRC_COLOR": BLEND_ONE_MINUS_SRC_COLOR,
            "SRC_ALPHA": BLEND_SRC_ALPHA,
            "ONE_MINUS_SRC_ALPHA": BLEND_ONE_MINUS_SRC_ALPHA,
            "DST_ALPHA": BLEND_DST_ALPHA,
            "ONE_MINUS_DST_ALPHA": BLEND_ONE_MINUS_DST_ALPHA,
            "DST_COLOR": BLEND_DST_COLOR,
            "ONE_MINUS_DST_COLOR": BLEND_ONE_MINUS_DST_COLOR,
            "SRC_ALPHA_SATURATE": BLEND_SRC_ALPHA_SATURATE,
            "CONSTANT_COLOR": BLEND_CONSTANT_COLOR,
            "ONE_MINUS_CONSTANT_COLOR": BLEND_ONE_MINUS_CONSTANT_COLOR,
            "CONSTANT_ALPHA": BLEND_CONSTANT_ALPHA,
            "ONE_MINUS_CONSTANT_ALPHA": BLEND_ONE_MINUS_CONSTANT_ALPHA,
        }.items():
            self.assertEqual(db.enum_value("BLEND_FACTOR_SRC", name), value)
        for name, value in {
            "FUNC_ADD": EQ_ADD,
            "MIN": EQ_MIN,
            "MAX": EQ_MAX,
            "FUNC_SUBTRACT": EQ_SUBTRACT,
            "FUNC_REVERSE_SUBTRACT": EQ_REVERSE_SUBTRACT,
        }.items():
            self.assertEqual(db.enum_value("BLEND_EQUATION", name), value)
        for name, value in {"FRONT": CULL_FRONT, "BACK": CULL_BACK, "FRONT_AND_BACK": CULL_FRONT_AND_BACK}.items():
            self.assertEqual(db.enum_value("CULL_FACE", name), value)
        self.assertEqual(db.enum_value("FRONT_FACE", "CW"), FRONT_FACE_CW)
        self.assertEqual(db.enum_value("FRONT_FACE", "CCW"), FRONT_FACE_CCW)
        for name, value in {
            "ZERO": STENCIL_ZERO, "INVERT": STENCIL_INVERT, "KEEP": STENCIL_KEEP,
            "REPLACE": STENCIL_REPLACE, "INCR": STENCIL_INCR, "DECR": STENCIL_DECR,
            "INCR_WRAP": STENCIL_INCR_WRAP, "DECR_WRAP": STENCIL_DECR_WRAP,
        }.items():
            self.assertEqual(db.enum_value("STENCIL_OP_FAIL", name), value)

    def test_push_header_format(self) -> None:
        self.assertEqual(encode_header(0x200, 1, 0), 0x00040200)
        self.assertEqual(encode_header(0x304, 1, 0), 0x00040304)
        self.assertEqual(encode_header(0xDFC, 1, 6), 0x0004CDFC)
        self.assertEqual(encode_header(0x1400, 3, 1, True), 0x400C3400)
        # Literal header words found in the official 6.50 driver code.
        self.assertEqual(packet.decode_header(0x00042354), (0x354, 1, 1, False))
        self.assertEqual(packet.decode_header(0x00040304), (0x304, 1, 0, False))
        self.assertEqual(packet.decode_header(0x0004CDFC), (0xDFC, 1, 6, False))
        for bad in (-1, 0x2000):
            with self.assertRaises(ValueError):
                encode_header(bad, 1)
        for count in (0, 4096):
            with self.assertRaises(ValueError):
                encode_header(0x200, count)
        with self.assertRaises(ValueError):
            encode_header(0x200, 1, 8)
        for bad in (0, 1 << 31, 1 << 16, 1 << 17):
            with self.assertRaises(DecodeError):
                packet.decode_header(bad)

        b = PushBuilder().bind(0, OBJECT_HANDLE)
        b.ring(0, self.db.offset("RT_HORIZ"), [0x00A00050])
        b.ring(0, self.db.offset("RT_VERT"), [0x00F00020])
        writes = decode_builder(b, self.db)
        self.assertEqual([(w.method, w.value) for w in writes],
                         [(0x200, 0x00A00050), (0x204, 0x00F00020)])
        self.assertTrue(all(w.subchannel == 0 for w in writes))

        # Incrementing multiword packet.
        b = start_stream("GL").ring(0, 0x200, [0x00A00050, 0x00F00020])
        writes = decode_builder(b, self.db)
        self.assertEqual([(w.method, w.value) for w in writes],
                         [(0x200, 0x00A00050), (0x204, 0x00F00020)])

        # Non-incrementing packet repeats the same method slot.
        b = start_stream("GL").ring(0, 0x1400, [0x00000000, 0x00010001], non_incrementing=True)
        writes = decode_builder(b, self.db)
        self.assertEqual([(w.method, w.non_incrementing) for w in writes],
                         [(0x1400, True), (0x1400, True)])
        b = start_stream("GL").ring(0, 0x1100, [7, 8], non_incrementing=True)
        writes = decode_builder(b, self.db)
        self.assertEqual([w.value for w in writes], [7, 8])

        with self.assertRaises(DecodeError):
            CommandDecoder(self.db, bind_objects()).decode(b.words[:-1])
        with self.assertRaises(DecodeError):
            CommandDecoder(self.db, {}).decode([encode_header(0x200, 1, 0), 0])

    def test_subchannel_bind_and_class_gate(self) -> None:
        db = self.db
        for api, subchannel in (("GL", GL_SUBCHANNEL), ("D3D7", D3D_SUBCHANNEL)):
            b = start_stream(api).ring(subchannel, 0x358, [0x01010101])
            decoder = CommandDecoder(db, bind_objects())
            writes = decoder.decode(b.words)
            self.assertEqual(decoder.bindings, [BindObject(subchannel, OBJECT_HANDLE, 0)])
            self.assertEqual(len(writes), 1)
            self.assertEqual((writes[0].subchannel, writes[0].method), (subchannel, 0x358))
            self.assertNotEqual(GL_SUBCHANNEL, D3D_SUBCHANNEL)
            self.assertEqual(db.offset("COLOR_MASK"), 0x358)

        # Class 0x56 is NV10 only.  GeForce2/GTS/Pro/Ultra use 0x96.
        b = PushBuilder().bind(0, 0x56).ring(0, 0x200, [0])
        decoder = CommandDecoder(db, {0x56: Nv15Class.NV10_3D})
        self.assertEqual(decoder.decode(b.words), [])
        b = PushBuilder().bind(0, 0x99).ring(0, 0x200, [0])
        decoder = CommandDecoder(db, {0x99: Nv15Class.NV17_3D})
        self.assertEqual(decoder.decode(b.words), [])

    def test_nv17_only_methods_rejected(self) -> None:
        db = self.db
        for offset in (0x1AC, 0x2BC, 0x3F8, 0x3FC, 0xD5C, 0xD60, 0xD68, 0xD6C,
                       0xD74, 0xD84, 0x1638, 0x1658):
            self.assertNotIn(offset, db.by_offset, f"NV17 method leaked into registry: 0x{offset:x}")
        # The accepted color-mask method is the GL mask, not NV17's enable.
        self.assertEqual(db.offset("COLOR_MASK"), 0x358)
        b = start_stream("GL").ring(0, 0xD5C, [640])
        with self.assertRaises(DecodeError):
            decode_builder(b, db)
        # The NOP method is deliberately accepted without a 3D-register entry.
        b = start_stream("GL").ring(0, 0x100, [0])
        self.assertEqual(decode_builder(b, db), [])

    def test_surface_and_viewport_programming(self) -> None:
        db = self.db
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            rt_format = db.pack_fields(
                "RT_FORMAT",
                TYPE="LINEAR", DEPTH="Z24S8", COLOR="A8R8G8B8",
            )
            pitch = db.pack_fields("RT_PITCH", COLOR_PITCH=1280, ZETA_PITCH=1280)
            b.ring(sub, db.offset("RT_HORIZ"), [db.pack_fields("RT_HORIZ", X=16, W=320)])
            b.ring(sub, db.offset("RT_VERT"), [db.pack_fields("RT_VERT", Y=8, H=200)])
            b.ring(sub, db.offset("RT_FORMAT"), [rt_format, pitch])
            b.ring(sub, db.offset("COLOR_OFFSET"), [0x00100000])
            b.ring(sub, db.offset("ZETA_OFFSET"), [0x00200000])
            b.ring(sub, db.offset("VIEWPORT_TRANSLATE_X"), [fbits(160.0), fbits(100.0), fbits(0.5), fbits(0.5)])
            clip_h = db.pack_fields("VIEWPORT_CLIP_HORIZ", CLIP_L=0, CLIP_LEFT_ENABLE=1,
                                    CLIP_R=319, CLIP_RIGHT_ENABLE=1)
            clip_v = db.pack_fields("VIEWPORT_CLIP_VERT", CLIP_T=0, CLIP_TOP_ENABLE=1,
                                    CLIP_B=199, CLIP_BOTTOM_ENABLE=1)
            b.ring(sub, db.offset("VIEWPORT_CLIP_HORIZ"), [clip_h])
            b.ring(sub, db.offset("VIEWPORT_CLIP_VERT"), [clip_v])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.render_target, (320, 200, rt_format, pitch))
            self.assertEqual(state.scissor, (16, 8, 320, 200))
            self.assertEqual(state.color_format, db.field_enum_value("RT_FORMAT", "COLOR", "A8R8G8B8"))
            self.assertEqual(state.depth_format, db.field_enum_value("RT_FORMAT", "DEPTH", "Z24S8"))
            self.assertEqual(state.surface_type, db.field_enum_value("RT_FORMAT", "TYPE", "LINEAR"))
            self.assertEqual(state.field("RT_PITCH", "COLOR_PITCH"), 1280)
            self.assertEqual(state.field("RT_PITCH", "ZETA_PITCH"), 1280)
            self.assertEqual(state.raw("COLOR_OFFSET"), 0x00100000)
            self.assertEqual(state.raw("ZETA_OFFSET"), 0x00200000)
            self.assertAlmostEqual(fvalue(state.raw("VIEWPORT_TRANSLATE_X")), 160.0)
            self.assertAlmostEqual(fvalue(state.raw("VIEWPORT_TRANSLATE_W")), 0.5)
            self.assertEqual(state.field("VIEWPORT_CLIP_HORIZ", "CLIP_R"), 319)
            self.assertEqual(state.field("VIEWPORT_CLIP_HORIZ", "CLIP_RIGHT_ENABLE"), 1)
            self.assertEqual(state.field("VIEWPORT_CLIP_VERT", "CLIP_B"), 199)

    def test_flip_methods_and_offsets(self) -> None:
        db = self.db
        expected = {
            "FLIP_SET_READ": 0x120, "FLIP_SET_WRITE": 0x124, "FLIP_MAX": 0x128,
            "FLIP_INCR_WRITE": 0x12C, "FLIP_WAIT": 0x130,
        }
        b = start_stream("GL")
        for name, offset in expected.items():
            self.assertEqual(db.offset(name), offset)
            b.ring(0, offset, [offset])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        for name, offset in expected.items():
            self.assertEqual(state.raw(name), offset)


class Nv15VertexTnlTextureTests(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.db = default_registry()

    def test_vertex_submission_modes(self) -> None:
        db = self.db
        b = start_stream("GL")
        streams = [
            ("VERTEX_POS_4F_X", [1.0, 2.0, 3.0, 1.0]),
            ("VERTEX_POS_3F_X", [4.0, 5.0, 6.0]),
            ("VERTEX_COL_4F_R", [0.25, 0.5, 0.75, 1.0]),
            ("VERTEX_COL2_3F_R", [0.5, 0.25, 0.125]),
            ("VERTEX_TX0_4F_S", [0.0, 0.25, 0.0, 1.0]),
            ("VERTEX_TX1_4F_S", [0.5, 0.75, 0.0, 1.0]),
            ("VERTEX_NOR_3F_X", [0.0, 0.0, 1.0]),
            ("VERTEX_FOG_1F", [0.5]),
            ("VERTEX_WGH_1F", [0.75]),
        ]
        for path, values in streams:
            b.ring(0, db.offset(path), [fbits(value) for value in values])
        b.ring(0, db.offset("VERTEX_COL_4I"), [0x80604020])
        b.ring(0, db.offset("VERTEX_BEGIN_END"), [db.enum_value("VERTEX_BEGIN_END", "TRIANGLES")])
        b.ring(0, db.offset("VERTEX_BEGIN_END"), [0])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        for path, values in streams:
            start = db.offset(path)
            for index, value in enumerate(values):
                register = db.at(start + 4 * index)
                self.assertAlmostEqual(fvalue(state.raw(register.path)), value, places=5)
        self.assertEqual(state.field("VERTEX_COL_4I", "R"), 0x20)
        self.assertEqual(state.field("VERTEX_COL_4I", "G"), 0x40)
        self.assertEqual(state.field("VERTEX_COL_4I", "B"), 0x60)
        self.assertEqual(state.field("VERTEX_COL_4I", "A"), 0x80)
        self.assertEqual(state.raw("VERTEX_BEGIN_END"), 0)

    def test_vertex_buffer_format(self) -> None:
        db = self.db
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            for attr in range(8):
                self.assertEqual(db.offset("VTXBUF_FMT", attr), 0xD04 + attr * 8)
                self.assertEqual(db.offset("VTXBUF_OFFSET", attr), 0xD00 + attr * 8)
                b.ring(sub, db.offset("VTXBUF_FMT", attr), [db.pack_fields(
                    "VTXBUF_FMT", TYPE="V32_FLOAT", FIELDS=4 if attr == 0 else 1,
                    STRIDE=16, HOMOGENEOUS=1 if attr == 0 else 0,
                )])
                b.ring(sub, db.offset("VTXBUF_OFFSET", attr), [0x1000 + attr * 0x40])
            b.ring(sub, db.offset("VTXBUF_VALIDATE"), [0])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            for attr in range(8):
                self.assertEqual(state.field("VTXBUF_FMT", "TYPE", attr),
                                 db.field_enum_value("VTXBUF_FMT", "TYPE", "V32_FLOAT"))
                self.assertEqual(state.field("VTXBUF_FMT", "STRIDE", attr), 16)
                self.assertEqual(state.raw("VTXBUF_OFFSET", attr), 0x1000 + attr * 0x40)
                self.assertEqual(state.field("VTXBUF_FMT", "HOMOGENEOUS", attr), 1 if attr == 0 else 0)
        # Mesa's type subset, with the same raw type encodings.
        for name in ("V32_FLOAT", "V16_SNORM", "U8_UNORM"):
            self.assertIsInstance(db.field_enum_value("VTXBUF_FMT", "TYPE", name), int)
        # All declared type encodings must round-trip through the field.
        field = db.register("VTXBUF_FMT").field("TYPE")
        for name, value in field.values.items():
            word = db.pack_fields("VTXBUF_FMT", TYPE=name)
            self.assertEqual(field.extract(word), value, name)

    def test_batching_and_indices(self) -> None:
        db = self.db
        b = start_stream("GL")
        b.ring(0, db.offset("VTXBUF_VALIDATE"), [0])
        b.ring(0, db.offset("VTXBUF_BEGIN_END"), [db.enum_value("VTXBUF_BEGIN_END", "TRIANGLES")])
        b.ring(0, 0xE00, [0x00000001, 0x00020003], non_incrementing=True)
        b.ring(0, 0x1100, [7, 8], non_incrementing=True)
        b.ring(0, 0x1400, [0x00000000, 0x01000001], non_incrementing=True)
        writes = decode_builder(b, db)
        u16 = [w for w in writes if w.method == 0xE00]
        self.assertEqual(len(u16), 2)
        self.assertEqual(db.field("VTXBUF_ELEMENT_U16", "I0", u16[0].value), 1)
        self.assertEqual(db.field("VTXBUF_ELEMENT_U16", "I1", u16[0].value), 0)
        self.assertEqual(db.field("VTXBUF_ELEMENT_U16", "I0", u16[1].value), 3)
        self.assertEqual(db.field("VTXBUF_ELEMENT_U16", "I1", u16[1].value), 2)
        self.assertEqual([w.value for w in writes if w.method == 0x1100], [7, 8])
        batch = [w for w in writes if w.method == 0x1400]
        self.assertEqual(len(batch), 2)
        self.assertEqual(db.field("VTXBUF_BATCH", "FIRST", batch[0].value), 0)
        self.assertEqual(db.field("VTXBUF_BATCH", "LAST", batch[0].value), 0)
        self.assertEqual(db.field("VTXBUF_BATCH", "FIRST", batch[1].value), 1)
        self.assertEqual(db.field("VTXBUF_BATCH", "LAST", batch[1].value), 1)
        self.assertTrue(all(w.non_incrementing for w in u16 + batch))
        # VTXBUF_BEGIN_END itself is an incrementing one-word method.
        begin = next(w for w in writes if w.method == 0x13FC)
        self.assertEqual(db.register("VTXBUF_BEGIN_END").enum_name(begin.value), "TRIANGLES")

    def test_primitive_types_encoding(self) -> None:
        db = self.db
        values = db.register("VTXBUF_BEGIN_END").values
        self.assertEqual(
            set(values), {"STOP", "POINTS", "LINES", "LINE_LOOP", "LINE_STRIP",
                          "TRIANGLES", "TRIANGLE_STRIP", "TRIANGLE_FAN", "QUADS",
                          "QUAD_STRIP", "POLYGON"},
        )
        for name in ("POINTS", "LINES", "LINE_LOOP", "LINE_STRIP", "TRIANGLES",
                     "TRIANGLE_STRIP", "TRIANGLE_FAN", "QUADS", "QUAD_STRIP", "POLYGON"):
            for method_name in ("VTXBUF_BEGIN_END", "VERTEX_BEGIN_END"):
                b = start_stream("GL")
                b.ring(0, db.offset(method_name), [db.enum_value(method_name, name)])
                state = Nv15State(db)
                state.apply_all(decode_builder(b, db))
                self.assertEqual(db.register(method_name).enum_name(state.raw(method_name)), name)

    def test_matrix_and_texgen_programming(self) -> None:
        db = self.db
        b = start_stream("GL")
        mv = [float(i + 1) / 10 for i in range(32)]
        inv0 = [float(i + 1) / 10 for i in range(12)]
        inv1 = [float(i + 21) / 10 for i in range(12)]
        proj = [float(i) / 16 for i in range(16)]
        b.ring(0, db.offset("MODELVIEW_MATRIX", 0), [fbits(v) for v in mv[:16]])
        b.ring(0, db.offset("MODELVIEW_MATRIX", 16), [fbits(v) for v in mv[16:]])
        b.ring(0, db.offset("INVERSE_MODELVIEW_MATRIX", 0), [fbits(v) for v in inv0])
        b.ring(0, db.offset("INVERSE_MODELVIEW_MATRIX", 12), [fbits(v) for v in inv1])
        b.ring(0, db.offset("PROJECTION_MATRIX"), [fbits(v) for v in proj])
        b.ring(0, db.offset("VIEWPORT_TRANSLATE_X"), [fbits(100.0), fbits(50.0), fbits(0.5), fbits(0.5)])
        b.ring(0, db.offset("VIEW_MATRIX_ENABLE"), [0b101])
        for unit in range(2):
            b.ring(0, db.offset("TEX_MATRIX_ENABLE", unit), [1])
            b.ring(0, db.offset("TEX_MATRIX", unit * 16), [fbits(unit + i / 10) for i in range(16)])
            for coord in range(4):
                name = ("EYE_LINEAR", "OBJECT_LINEAR", "SPHERE_MAP", "REFLECTION_MAP")[coord]
                b.ring(0, db.offset("TEX_GEN_MODE", unit * 4 + coord),
                       [db.enum_value("TEX_GEN_MODE", name)])
                base = unit * 4 + coord
                for suffix, value in zip("ABCD", (1.0, 2.0, 3.0, 4.0)):
                    b.ring(0, db.offset("TEX_GEN_COEFF_" + suffix, base), [fbits(value)])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        self.assertAlmostEqual(fvalue(state.raw("MODELVIEW_MATRIX", 0)), 0.1, places=5)
        self.assertAlmostEqual(fvalue(state.raw("MODELVIEW_MATRIX", 31)), 3.2, places=5)
        self.assertAlmostEqual(fvalue(state.raw("INVERSE_MODELVIEW_MATRIX", 11)), 1.2, places=5)
        self.assertAlmostEqual(fvalue(state.raw("INVERSE_MODELVIEW_MATRIX", 12)), 2.1, places=5)
        self.assertAlmostEqual(fvalue(state.raw("INVERSE_MODELVIEW_MATRIX", 23)), 3.2, places=5)
        self.assertAlmostEqual(fvalue(state.raw("PROJECTION_MATRIX", 5)), 5 / 16, places=5)
        self.assertEqual(state.field("VIEW_MATRIX_ENABLE", "MODELVIEW1"), 1)
        self.assertEqual(state.field("VIEW_MATRIX_ENABLE", "MODELVIEW0"), 0)
        self.assertEqual(state.field("VIEW_MATRIX_ENABLE", "PROJECTION"), 1)
        self.assertEqual(state.raw("TEX_MATRIX_ENABLE", 1), 1)
        self.assertAlmostEqual(fvalue(state.raw("TEX_MATRIX", 16)), 1.0)
        self.assertEqual(db.register("TEX_GEN_MODE").enum_name(state.raw("TEX_GEN_MODE", 2)), "SPHERE_MAP")
        self.assertEqual(db.register("TEX_GEN_MODE").enum_name(state.raw("TEX_GEN_MODE", 7)), "REFLECTION_MAP")
        self.assertAlmostEqual(fvalue(state.raw("TEX_GEN_COEFF_D", 7)), 4.0)
        # NORMAL_MAP exists in the hardware enum universe even though Mesa's
        # NV10 driver does not choose it in this path.
        self.assertEqual(db.enum_value("TEX_GEN_MODE", "NORMAL_MAP"), 0x8511)

    def test_lighting_and_material_programming(self) -> None:
        db = self.db
        b = start_stream("D3D7")
        sub = D3D_SUBCHANNEL
        lights = 0
        modes = ("DISABLED", "NONPOSITIONAL", "POSITIONAL", "DIRECTIONAL")
        for i in range(8):
            mode = (i % 3) + 1
            lights |= mode << (2 * i)
        b.ring(sub, db.offset("ENABLED_LIGHTS"), [lights])
        b.ring(sub, db.offset("LIGHTING_ENABLE"), [1])
        b.ring(sub, db.offset("NORMALIZE_ENABLE"), [1])
        b.ring(sub, db.offset("LIGHT_MODEL"), [db.pack_fields(
            "LIGHT_MODEL", VERTEX_SPECULAR=1, SEPARATE_SPECULAR=1, LOCAL_VIEWER=1)])
        b.ring(sub, db.offset("COLOR_MATERIAL"), [db.pack_fields(
            "COLOR_MATERIAL", EMISSION=1, AMBIENT=1, DIFFUSE=0, SPECULAR=1)])
        b.ring(sub, db.offset("MATERIAL_FACTOR_R"), [fbits(0.5), fbits(0.25), fbits(0.125), fbits(1.0)])
        for i in range(8):
            for channel, value in enumerate((0.1 + i / 100, 0.2, 0.3)):
                b.ring(sub, db.offset("LIGHT_AMBIENT_R", i) + 4 * channel, [fbits(value)])
                b.ring(sub, db.offset("LIGHT_DIFFUSE_R", i) + 4 * channel, [fbits(value + 0.1)])
                b.ring(sub, db.offset("LIGHT_SPECULAR_R", i) + 4 * channel, [fbits(value + 0.2)])
            b.ring(sub, db.offset("LIGHT_HALF_VECTOR_X", i), [fbits(0.1), fbits(0.2), fbits(0.3)])
            b.ring(sub, db.offset("LIGHT_DIRECTION_X", i), [fbits(-0.1), fbits(-0.2), fbits(-0.3)])
            b.ring(sub, db.offset("LIGHT_SPOT_CUTOFF", i * 7), [fbits(v / 10) for v in range(7)])
            b.ring(sub, db.offset("LIGHT_POSITION_X", i), [fbits(1.0 + i), fbits(2.0), fbits(3.0)])
            b.ring(sub, db.offset("LIGHT_ATTENUATION_CONSTANT", i), [fbits(1.0), fbits(0.25), fbits(0.0625)])
        b.ring(sub, db.offset("MATERIAL_SHININESS", 0), [fbits(v / 10) for v in range(6)])
        b.ring(sub, db.offset("LIGHT_MODEL_AMBIENT_R"), [fbits(0.2), fbits(0.3), fbits(0.4)])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        for i in range(8):
            self.assertEqual(state.field("ENABLED_LIGHTS", str(i)), (i % 3) + 1)
            self.assertIsInstance(modes[(i % 3) + 1], str)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_AMBIENT_R", i)), 0.1 + i / 100, places=5)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_DIFFUSE_R", i)), 0.2 + i / 100, places=5)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_SPECULAR_R", i)), 0.3 + i / 100, places=5)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_SPOT_CUTOFF", i * 7 + 6)), 0.6, places=5)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_ATTENUATION_CONSTANT", i)), 1.0)
            self.assertAlmostEqual(fvalue(state.raw("LIGHT_ATTENUATION_QUADRATIC", i)), 0.0625)
        self.assertAlmostEqual(fvalue(state.raw("MATERIAL_SHININESS", 5)), 0.5)
        self.assertEqual(state.field("LIGHT_MODEL", "LOCAL_VIEWER"), 1)
        self.assertAlmostEqual(fvalue(state.raw("MATERIAL_FACTOR_A")), 1.0)
        self.assertEqual(state.field("COLOR_MATERIAL", "EMISSION"), 1)
        self.assertEqual(state.field("COLOR_MATERIAL", "DIFFUSE"), 0)

    def test_fog_programming(self) -> None:
        db = self.db
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            for mode_name in ("LINEAR", "EXP", "EXP2"):
                value = db.enum_value("FOG_MODE", mode_name)
                b.ring(sub, db.offset("FOG_MODE"), [value])
                b.ring(sub, db.offset("FOG_COORD"), [db.enum_value("FOG_COORD", "DIST_ORTHOGONAL_ABS")])
                b.ring(sub, db.offset("FOG_ENABLE"), [1])
                b.ring(sub, db.offset("FOG_COLOR"), [0xFF804020])
                b.ring(sub, db.offset("FOG_COEFF", 0), [fbits(0.5), fbits(-0.25), fbits(0.0)])
                b.ring(sub, db.offset("FOG_MODE"), [value])
                b.ring(sub, db.offset("FOG_COORD"), [db.enum_value("FOG_COORD", "FOG")])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("FOG_MODE"), db.enum_value("FOG_MODE", "EXP2"))
            self.assertEqual(db.register("FOG_MODE").enum_name(state.raw("FOG_MODE")), "EXP2")
            self.assertEqual(state.raw("FOG_COORD"), db.enum_value("FOG_COORD", "FOG"))
            self.assertEqual(state.raw("FOG_ENABLE"), 1)
            self.assertEqual(state.raw("FOG_COLOR"), 0xFF804020)
            self.assertAlmostEqual(fvalue(state.raw("FOG_COEFF", 1)), -0.25)
        self.assertEqual(db.enum_value("FOG_MODE", "LINEAR"), 0x2601)
        self.assertEqual(db.enum_value("FOG_MODE", "EXP"), 0x800)
        self.assertEqual(db.enum_value("FOG_MODE", "EXP2"), 0x803)
        self.assertEqual(set(db.register("FOG_COORD").values), {"FOG", "DIST_RADIAL", "DIST_ORTHOGONAL", "DIST_ORTHOGONAL_ABS"})

    def test_texture_object_programming(self) -> None:
        db = self.db
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            for unit in range(2):
                fmt = db.pack_fields(
                    "TEX_FORMAT", FORMAT="A8R8G8B8", MIPMAP=1,
                    BASE_SIZE_U=8, BASE_SIZE_V=8, WRAP_S="REPEAT", WRAP_T="MIRRORED_REPEAT",
                )
                enable = db.pack_fields("TEX_ENABLE", CULL="DISABLED", ANISOTROPY=1,
                                        MIPMAP_MAX_LOD=8, MIPMAP_MIN_LOD=0, ENABLE=1)
                filt = db.pack_fields("TEX_FILTER", LOD_BIAS=2, MINIFY="LINEAR_MIPMAP_LINEAR",
                                      MAGNIFY="LINEAR")
                b.ring(sub, db.offset("TEX_FORMAT", unit), [fmt])
                b.ring(sub, db.offset("TEX_OFFSET", unit), [0x10000 * (unit + 1)])
                b.ring(sub, db.offset("TEX_FILTER", unit), [filt])
                b.ring(sub, db.offset("TEX_ENABLE", unit), [enable])
                b.ring(sub, db.offset("TEX_NPOT_PITCH", unit), [db.pack_fields("TEX_NPOT_PITCH", PITCH=512)])
                b.ring(sub, db.offset("TEX_NPOT_SIZE", unit), [db.pack_fields("TEX_NPOT_SIZE", W=128, H=64)])
                b.ring(sub, db.offset("TEX_PALETTE_OFFSET", unit), [0x2000 + unit * 0x400])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            for unit in range(2):
                self.assertTrue(state.tex_enabled(unit))
                self.assertEqual(state.tex_format_name(unit), "A8R8G8B8")
                self.assertEqual(state.tex_wrap(unit, "S"), "REPEAT")
                self.assertEqual(state.tex_wrap(unit, "T"), "MIRRORED_REPEAT")
                self.assertEqual(state.field("TEX_FILTER", "MINIFY", unit),
                                 db.field_enum_value("TEX_FILTER", "MINIFY", "LINEAR_MIPMAP_LINEAR"))
                self.assertEqual(state.field("TEX_FILTER", "MAGNIFY", unit),
                                 db.field_enum_value("TEX_FILTER", "MAGNIFY", "LINEAR"))
                self.assertEqual(state.field("TEX_FILTER", "LOD_BIAS", unit), 2)
                self.assertEqual(state.field("TEX_ENABLE", "MIPMAP_MAX_LOD", unit), 8)
                self.assertEqual(state.field("TEX_ENABLE", "MIPMAP_MIN_LOD", unit), 0)
                self.assertEqual(state.field("TEX_ENABLE", "ANISOTROPY", unit), 1)
                self.assertEqual(state.field("TEX_FORMAT", "BASE_SIZE_U", unit), 8)
                self.assertEqual(state.field("TEX_FORMAT", "BASE_SIZE_V", unit), 8)
                self.assertEqual(state.field("TEX_FORMAT", "MIPMAP", unit), 1)
                self.assertEqual(state.raw("TEX_OFFSET", unit), 0x10000 * (unit + 1))
                self.assertEqual(state.raw("TEX_PALETTE_OFFSET", unit), 0x2000 + unit * 0x400)

    def test_texture_formats(self) -> None:
        db = self.db
        def fv(name: str) -> int:
            return db.field_enum_value("TEX_FORMAT", "FORMAT", name)

        self.assertEqual(pipeline.decode_texel(fv("L8"), 0x40), (64, 64, 64, 255))
        self.assertEqual(pipeline.decode_texel(fv("I8"), 0x80), (128, 128, 128, 128))
        self.assertEqual(pipeline.decode_texel(fv("A1R5G5B5"), (1 << 15) | (31 << 10) | (16 << 5) | 1),
                         (255, 132, 8, 255))
        self.assertEqual(pipeline.decode_texel(fv("A4R4G4B4"), 0xA5BC),
                         (((0x5BC >> 8) & 0xF) * 17, ((0x5BC >> 4) & 0xF) * 17,
                          (0x5BC & 0xF) * 17, 0xA * 17))
        self.assertEqual(pipeline.decode_texel(fv("R5G6B5"), (31 << 11) | (32 << 5) | 16),
                         (255, 130, 132, 255))
        self.assertEqual(pipeline.decode_texel(fv("A8R8G8B8"), 0x804020FF), (0x40, 0x20, 0xFF, 0x80))
        self.assertEqual(pipeline.decode_texel(fv("X8R8G8B8"), 0x804020FF), (0x40, 0x20, 0xFF, 255))
        palette = [(i, 255 - i, i ^ 0x55, 255) for i in range(256)]
        self.assertEqual(pipeline.decode_texel(fv("INDEX8"), 3, palette), palette[3])
        # Rect variants use distinct hardware format enum values but the same
        # component layout for the formats implemented by Mesa's NV10 path.
        for base, rect, raw in (
            ("A1R5G5B5", "A1R5G5B5_RECT", 0x83E1),
            ("R5G6B5", "R5G6B5_RECT", 0xFBEE),
            ("A8R8G8B8", "A8R8G8B8_RECT", 0x80402030),
            ("I8", "I8_RECT", 0xA5),
        ):
            self.assertEqual(pipeline.decode_texel(fv(rect), raw), pipeline.decode_texel(fv(base), raw))
        for name in ("DXT1", "DXT3", "DXT5"):
            self.assertLess(fv(name), 1 << 5)
        with self.assertRaises(ValueError):
            pipeline.decode_texel(fv("INDEX8"), 0)

    def test_s3tc_decode(self) -> None:
        db = self.db
        def fv(name: str) -> int:
            return db.field_enum_value("TEX_FORMAT", "FORMAT", name)

        white_block = bytes([0xFF, 0xFF, 0x00, 0x00, 0, 0, 0, 0])
        pixels = pipeline.decode_s3tc_block(fv("DXT1"), white_block)
        self.assertEqual(len(pixels), 16)
        self.assertTrue(all(p == (255, 255, 255, 255) for p in pixels))
        transparent = bytes([0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF])
        pixels = pipeline.decode_s3tc_block(fv("DXT1"), transparent)
        self.assertEqual(pixels[0], (0, 0, 0, 0))
        self.assertTrue(all(p[3] == 0 for p in pixels))

        # DXT3: explicit 4-bit alpha and four-colour block.
        dxt3 = ((0x76543210).to_bytes(8, "little") + bytes([0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0]))
        pixels = pipeline.decode_s3tc_block(fv("DXT3"), dxt3)
        self.assertEqual(pixels[0], (255, 0, 0, 0 * 17))
        self.assertEqual(pixels[1], (255, 0, 0, 1 * 17))
        self.assertEqual(pixels[7], (255, 0, 0, 7 * 17))
        self.assertEqual(pixels[8], (255, 0, 0, 0 * 17))

        # DXT5: all 3-bit alpha indices select alpha1 below.
        a0, a1 = 255, 1
        color_block = bytes([0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0])  # all red, index 0
        one_index = sum(1 << (3 * i) for i in range(16))
        dxt5 = bytes([a0, a1]) + one_index.to_bytes(6, "little") + color_block
        pixels = pipeline.decode_s3tc_block(fv("DXT5"), dxt5)
        self.assertEqual(len(pixels), 16)
        self.assertTrue(all(p == (255, 0, 0, a1) for p in pixels))
        # a0 > a1 => six interpolated levels and explicit 0/255; check endpoint
        # and a representative interior index against the D3D interpolation.
        dxt5 = bytes([255, 0]) + (0).to_bytes(6, "little") + color_block
        self.assertEqual(pipeline.decode_s3tc_block(fv("DXT5"), dxt5)[0][3], 255)
        dxt5 = bytes([255, 0]) + (2).to_bytes(6, "little") + color_block
        self.assertEqual(pipeline.decode_s3tc_block(fv("DXT5"), dxt5)[0][3], (6 * 255 + 0 + 3) // 7)
        with self.assertRaises(ValueError):
            pipeline.decode_s3tc_block(fv("A8R8G8B8"), color_block * 2)

    def test_texture_wrap_modes(self) -> None:
        db = self.db
        field = db.register("TEX_FORMAT").field("WRAP_S")
        for name in field.values:
            if name in ("REPEAT", "MIRRORED_REPEAT", "CLAMP_TO_EDGE", "CLAMP_TO_BORDER", "CLAMP"):
                word = db.pack_fields("TEX_FORMAT", WRAP_S=name, WRAP_T=name)
                state = Nv15State(db)
                state.put("TEX_FORMAT", word)
                self.assertEqual(state.tex_wrap(0, "S"), name)
                self.assertEqual(state.tex_wrap(0, "T"), name)
        coords = [0.0, 0.25, 0.5, 0.75, 1.0, 1.25]
        self.assertEqual([pipeline.wrap_index(1, c, 4) for c in coords], [0, 1, 2, 3, 0, 1])
        self.assertEqual([pipeline.wrap_index(2, c, 4) for c in coords], [0, 1, 2, 3, 3, 2])
        self.assertEqual([pipeline.wrap_index(3, c, 4) for c in coords], [0, 1, 2, 3, 3, 3])
        self.assertEqual([pipeline.wrap_index(4, c, 4) for c in coords], [0, 1, 2, 3, None, None])
        self.assertEqual([pipeline.wrap_index(5, c, 4) for c in coords], [0, 1, 2, 3, 3, 3])
        self.assertEqual(pipeline.wrap_index(1, -0.1, 4), 3)
        self.assertIsNone(pipeline.wrap_index(4, -0.1, 4))
        self.assertEqual(pipeline.wrap_index(3, -0.1, 4), 0)
    def test_texture_format_filter_fields(self) -> None:
        db = self.db
        for name in db.register("TEX_FILTER").field("MINIFY").values:
            word = db.pack_fields("TEX_FILTER", MINIFY=name, MAGNIFY="NEAREST", LOD_BIAS=3)
            state = Nv15State(db)
            state.put("TEX_FILTER", word)
            self.assertEqual(
                db.register("TEX_FILTER").field("MINIFY").name_of(state.raw("TEX_FILTER")), name
            )
            self.assertEqual(state.field("TEX_FILTER", "LOD_BIAS"), 3)
        for name in ("NEAREST", "LINEAR"):
            word = db.pack_fields("TEX_FILTER", MINIFY="NEAREST", MAGNIFY=name)
            state = Nv15State(db)
            state.put("TEX_FILTER", word)
            self.assertEqual(db.register("TEX_FILTER").field("MAGNIFY").name_of(word), name)
        for cull in db.register("TEX_ENABLE").field("CULL").values:
            word = db.pack_fields("TEX_ENABLE", CULL=cull, ANISOTROPY=2,
                                  MIPMAP_MAX_LOD=10, MIPMAP_MIN_LOD=1, ENABLE=1)
            state = Nv15State(db)
            state.put("TEX_ENABLE", word)
            self.assertEqual(state.field("TEX_ENABLE", "ANISOTROPY"), 2)
            self.assertEqual(state.field("TEX_ENABLE", "MIPMAP_MAX_LOD"), 10)
            self.assertEqual(state.field("TEX_ENABLE", "MIPMAP_MIN_LOD"), 1)
            self.assertEqual(state.field("TEX_ENABLE", "ENABLE"), 1)

    def test_texture_cube_rectangle_bits(self) -> None:
        db = self.db
        for fmt in ("A1R5G5B5_RECT", "R5G6B5_RECT", "A8R8G8B8_RECT", "I8_RECT"):
            word = db.pack_fields("TEX_FORMAT", FORMAT=fmt, CUBE_MAP=1, BASE_SIZE_U=8,
                                  BASE_SIZE_V=6, WRAP_S="CLAMP_TO_EDGE", WRAP_T="CLAMP_TO_EDGE")
            state = Nv15State(db)
            state.put("TEX_FORMAT", word)
            self.assertEqual(state.field("TEX_FORMAT", "CUBE_MAP"), 1)
            self.assertEqual(state.tex_format_name(0), fmt)
        b = start_stream("GL")
        b.ring(0, db.offset("TEX_NPOT_PITCH", 0), [db.pack_fields("TEX_NPOT_PITCH", PITCH=640)])
        b.ring(0, db.offset("TEX_NPOT_SIZE", 0), [db.pack_fields("TEX_NPOT_SIZE", W=320, H=200)])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        self.assertEqual(state.field("TEX_NPOT_PITCH", "PITCH", 0), 640)
        self.assertEqual(state.field("TEX_NPOT_SIZE", "W", 0), 320)
        self.assertEqual(state.field("TEX_NPOT_SIZE", "H", 0), 200)


class Nv15CombinerAndRasterTests(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.db = default_registry()

    def assertRgba(self, actual, expected, places=5) -> None:
        expected = tuple(expected)
        self.assertEqual(len(actual), len(expected))
        for a, e in zip(actual, expected):
            self.assertAlmostEqual(a, e, places=places)

    def _one(self, slot: str, usage: str) -> tuple[str, str, str]:
        return ("ZERO", usage, "UNSIGNED_INVERT")

    def test_combiner_replace_modulate_add(self) -> None:
        db = self.db
        t0, t1 = (0.2, 0.4, 0.6, 0.8), (0.5, 0.25, 0.75, 0.5)

        # GL_REPLACE: A = texture, B = 1, route AB -> SPARE0.
        rgb_in = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"), "B": self._one("B", "RGB")})
        alpha_in = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"), "B": self._one("B", "ALPHA")})
        rgb_out = rc_out(db, route="AB")
        alpha_out = rc_out(db, "RC_OUT_ALPHA", route="AB")
        variables = {"TEXTURE0": t0}
        self.assertRgba(pipeline.eval_rc_stage_rgba(rgb_in, rgb_out, alpha_in, alpha_out, variables), t0)

        # GL_MODULATE: A * B.
        rgb_in = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"),
                        "B": ("TEXTURE1", "RGB", "UNSIGNED_IDENTITY")})
        alpha_in = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"),
                          "B": ("TEXTURE1", "ALPHA", "UNSIGNED_IDENTITY")})
        variables = {"TEXTURE0": t0, "TEXTURE1": t1}
        expected = (t0[0] * t1[0], t0[1] * t1[1], t0[2] * t1[2], t0[3] * t1[3])
        self.assertRgba(pipeline.eval_rc_stage_rgba(rgb_in, rgb_out, alpha_in, alpha_out, variables), expected)

        # GL_ADD / GL_ADD_SIGNED use the sum route; the latter selects bias -1/2.
        rgb_add = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"), "B": self._one("B", "RGB"),
                         "C": ("TEXTURE1", "RGB", "UNSIGNED_IDENTITY"), "D": self._one("D", "RGB")})
        alpha_add = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"), "B": self._one("B", "ALPHA"),
                           "C": ("TEXTURE1", "ALPHA", "UNSIGNED_IDENTITY"), "D": self._one("D", "ALPHA")})
        sum_out = rc_out(db, route="SUM")
        alpha_sum = rc_out(db, "RC_OUT_ALPHA", route="SUM")
        variables = {"TEXTURE0": t0, "TEXTURE1": t1}
        expected_add = (min(1.0, t0[i] + t1[i]) for i in range(4))
        self.assertRgba(pipeline.eval_rc_stage_rgba(rgb_add, sum_out, alpha_add, alpha_sum, variables), expected_add)

        bias_out = rc_out(db, route="SUM", bias=True)
        alpha_bias = rc_out(db, "RC_OUT_ALPHA", route="SUM", bias=True)
        variables = {"TEXTURE0": t0, "TEXTURE1": t1}
        expected_signed = (max(0.0, t0[i] + t1[i] - 0.5) for i in range(4))
        self.assertRgba(
            pipeline.eval_rc_stage_rgba(rgb_add, bias_out, alpha_add, alpha_bias, variables),
            expected_signed,
        )

    def test_combiner_interpolate_subtract_dot3(self) -> None:
        db = self.db
        t0, t1 = (0.8, 0.2, 0.6, 0.9), (0.2, 0.9, 0.4, 0.5)
        factor = (0.2, 0.6, 0.9, 0.25)
        variables = {"TEXTURE0": t0, "TEXTURE1": t1, "PRIMARY_COLOR": factor}

        # GL_INTERPOLATE: A*B + C*(1-B), with B in PRIMARY_COLOR.
        rgb_in = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"),
                        "B": ("PRIMARY_COLOR", "RGB", "UNSIGNED_IDENTITY"),
                        "C": ("TEXTURE1", "RGB", "UNSIGNED_IDENTITY"),
                        "D": ("PRIMARY_COLOR", "RGB", "UNSIGNED_INVERT")})
        alpha_in = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"),
                          "B": ("PRIMARY_COLOR", "ALPHA", "UNSIGNED_IDENTITY"),
                          "C": ("TEXTURE1", "ALPHA", "UNSIGNED_IDENTITY"),
                          "D": ("PRIMARY_COLOR", "ALPHA", "UNSIGNED_INVERT")})
        expected = tuple(t0[i] * factor[i] + t1[i] * (1.0 - factor[i]) for i in range(4))
        self.assertRgba(
            pipeline.eval_rc_stage_rgba(rgb_in, rc_out(db, route="SUM"), alpha_in,
                                        rc_out(db, "RC_OUT_ALPHA", route="SUM"), variables),
            expected,
        )

        # GL_SUBTRACT: A - C.  D must contribute EXPAND_NORMAL(0) = -1.
        sub_rgb = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"), "B": self._one("B", "RGB"),
                         "C": ("TEXTURE1", "RGB", "UNSIGNED_IDENTITY"),
                         "D": ("ZERO", "RGB", "EXPAND_NORMAL")})
        sub_alpha = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"), "B": self._one("B", "ALPHA"),
                           "C": ("TEXTURE1", "ALPHA", "UNSIGNED_IDENTITY"),
                           "D": ("ZERO", "ALPHA", "EXPAND_NORMAL")})
        expected = (max(0.0, t0[i] - t1[i]) for i in range(4))
        self.assertRgba(
            pipeline.eval_rc_stage_rgba(sub_rgb, rc_out(db, route="SUM"), sub_alpha,
                                        rc_out(db, "RC_OUT_ALPHA", route="SUM"), variables),
            expected,
        )

        # GL_DOT3_RGB: HALF_BIAS maps x -> x - 0.5, AB_DOT_PRODUCT and
        # SCALE_BY_FOUR complete the (2a-1).(2b-1) equation.
        d0, d1 = (0.75, 0.5, 0.5, 0.9), (0.75, 0.5, 0.5, 0.5)
        dot_rgb = rc_in({"A": ("TEXTURE0", "RGB", "HALF_BIAS_NORMAL"),
                         "B": ("TEXTURE1", "RGB", "HALF_BIAS_NORMAL")})
        dot_alpha = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"),
                           "B": self._one("B", "ALPHA")})
        dot_out = rc_out(db, route="AB", scale="SCALE_BY_FOUR", dot_ab=True)
        result = pipeline.eval_rc_stage_rgba(
            dot_rgb, dot_out, dot_alpha, rc_out(db, "RC_OUT_ALPHA", route="AB"),
            {"TEXTURE0": d0, "TEXTURE1": d1},
        )
        self.assertRgba(result, (0.25, 0.25, 0.25, d0[3]))

    def test_two_texture_stage_chain(self) -> None:
        db = self.db
        variables = {
            "TEXTURE0": (0.5, 0.25, 0.75, 0.8),
            "TEXTURE1": (0.2, 0.5, 0.8, 0.5),
            "PRIMARY_COLOR": (1.0, 0.5, 0.25, 0.9),
        }
        out_ab = rc_out(db, route="AB")
        alpha_ab = rc_out(db, "RC_OUT_ALPHA", route="AB")
        stage0_rgb = rc_in({"A": ("TEXTURE0", "RGB", "UNSIGNED_IDENTITY"),
                            "B": ("PRIMARY_COLOR", "RGB", "UNSIGNED_IDENTITY")})
        stage0_alpha = rc_in({"A": ("TEXTURE0", "ALPHA", "UNSIGNED_IDENTITY"),
                              "B": ("PRIMARY_COLOR", "ALPHA", "UNSIGNED_IDENTITY")})
        stage0 = pipeline.eval_rc_stage_rgba(stage0_rgb, out_ab, stage0_alpha, alpha_ab, variables)
        expected0 = tuple(variables["TEXTURE0"][i] * variables["PRIMARY_COLOR"][i] for i in range(4))
        self.assertRgba(stage0, expected0)

        stage1_rgb = rc_in({"A": ("TEXTURE1", "RGB", "UNSIGNED_IDENTITY"),
                            "B": ("SPARE0", "RGB", "UNSIGNED_IDENTITY")})
        stage1_alpha = rc_in({"A": ("TEXTURE1", "ALPHA", "UNSIGNED_IDENTITY"),
                              "B": ("SPARE0", "ALPHA", "UNSIGNED_IDENTITY")})
        stage1 = pipeline.eval_rc_stage_rgba(stage1_rgb, out_ab, stage1_alpha, alpha_ab, variables)
        expected1 = tuple(expected0[i] * variables["TEXTURE1"][i] for i in range(4))
        self.assertRgba(stage1, expected1)
        self.assertEqual(db.offset("TEX_ENABLE", 1), 0x22C)
        self.assertEqual(len([r for r in db.by_name["RC_IN_RGB"] if r.offset < 0x280]), 2)

    def test_final_combiner(self) -> None:
        db = self.db
        variables = {
            "SPARE0": (0.2, 0.4, 0.6, 0.8),
            "CONSTANT_COLOR0": (0.5, 0.25, 0.75, 1.0),
            "FOG": (0.9, 0.8, 0.7, 0.25),
            "SECONDARY_COLOR": (0.1, 0.2, 0.3, 0.9),
        }
        final0 = rc_in({"A": ("FOG", "ALPHA", "UNSIGNED_IDENTITY"),
                        "B": ("SPARE0", "RGB", "UNSIGNED_IDENTITY"),
                        "C": ("CONSTANT_COLOR0", "RGB", "UNSIGNED_IDENTITY"),
                        "D": ("E_TIMES_F", "RGB", "UNSIGNED_IDENTITY")})
        final1 = final1_word({"E": ("FOG", "RGB", "UNSIGNED_IDENTITY"),
                              "F": ("SECONDARY_COLOR", "RGB", "UNSIGNED_IDENTITY"),
                              "G": ("SPARE0", "ALPHA", "UNSIGNED_IDENTITY")})
        result = pipeline.eval_final_combiner(final0, final1, variables)
        # A = fog alpha = 0.25, D = E*F component-wise.
        expected_rgb = tuple(
            0.25 * variables["SPARE0"][i] + 0.75 * variables["CONSTANT_COLOR0"][i]
            + variables["FOG"][i] * variables["SECONDARY_COLOR"][i]
            for i in range(3)
        )
        self.assertRgba(result, (*expected_rgb, variables["SPARE0"][3]))

        # Without E_TIMES_F, D uses the SECONDARY_COLOR input directly and
        # the result is clamped; E/F are then ignored.
        final0 = rc_in({"A": ("FOG", "ALPHA", "UNSIGNED_IDENTITY"),
                        "B": ("SPARE0", "RGB", "UNSIGNED_IDENTITY"),
                        "C": ("CONSTANT_COLOR0", "RGB", "UNSIGNED_IDENTITY"),
                        "D": ("SECONDARY_COLOR", "RGB", "UNSIGNED_IDENTITY")})
        result = pipeline.eval_final_combiner(final0, 0, variables)
        expected = tuple(
            min(1.0, 0.25 * variables["SPARE0"][i] + 0.75 * variables["CONSTANT_COLOR0"][i]
                + variables["SECONDARY_COLOR"][i])
            for i in range(3)
        )
        self.assertRgba(result, (*expected, 0.0))

    def test_combiner_crossbar_settings(self) -> None:
        db = self.db
        for path in ("RC_IN_RGB", "RC_IN_ALPHA"):
            for source in RC_VARIABLES:
                word = db.pack_fields(path, A_INPUT=source, A_MAPPING="UNSIGNED_IDENTITY")
                self.assertEqual(db.field_enum_value(path, "A_INPUT", source),
                                 db.register(path).field("A_INPUT").extract(word), source)
            for usage in db.register(path).field("B_COMPONENT_USAGE").values:
                word = db.pack_fields(path, B_INPUT="TEXTURE1", B_COMPONENT_USAGE=usage)
                self.assertEqual(db.field(path, "B_COMPONENT_USAGE", word),
                                 db.field_enum_value(path, "B_COMPONENT_USAGE", usage))
            for mapping in RC_MAPPING:
                word = db.pack_fields(path, D_INPUT="ZERO", D_MAPPING=mapping)
                self.assertEqual(db.field(path, "D_MAPPING", word), RC_MAPPING[mapping])
        self.assertEqual(db.offset("RC_COLOR", 0), 0x270)
        self.assertEqual(db.offset("RC_COLOR", 1), 0x274)
        # RC_IN_ALPHA's usage bit selects BLUE (0) / ALPHA (1), while the
        # RGB combiner uses RGB (0) / ALPHA (1).  Do not silently read red.
        alpha_in = rc_in({"A": ("PRIMARY_COLOR", 0, "UNSIGNED_IDENTITY"),
                          "B": ("ZERO", 0, "UNSIGNED_INVERT")})
        alpha_out = rc_out(db, "RC_OUT_ALPHA", route="AB")
        self.assertAlmostEqual(
            pipeline.eval_rc_alpha_stage(alpha_in, alpha_out,
                                         {"PRIMARY_COLOR": (0.1, 0.2, 0.3, 0.9)}),
            0.3,
        )
        for unit, value in ((0, 0x11223344), (1, 0xAABBCCDD)):
            b = start_stream("GL").ring(0, db.offset("RC_COLOR", unit), [value])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("RC_COLOR", unit), value)

    def test_alpha_comparison(self) -> None:
        db = self.db
        cases = {
            0x200: [(0, 0, False), (255, 0, False)],
            0x201: [(100, 101, True), (101, 100, False), (100, 100, False)],
            0x202: [(100, 100, True), (100, 101, False)],
            0x203: [(100, 100, True), (101, 100, False)],
            0x204: [(101, 100, True), (100, 100, False)],
            0x205: [(100, 101, True), (100, 100, False)],
            0x206: [(100, 100, True), (99, 100, False)],
            0x207: [(0, 255, True), (255, 255, True)],
        }
        for func, samples in cases.items():
            for alpha, ref, expected in samples:
                self.assertEqual(pipeline.alpha_test(alpha, func, ref), expected, (func, alpha, ref))
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("ALPHA_FUNC_ENABLE"), [1])
            b.ring(sub, db.offset("ALPHA_FUNC_FUNC"), [0x203, 128])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("ALPHA_FUNC_ENABLE"), 1)
            self.assertEqual(state.raw("ALPHA_FUNC_FUNC"), 0x203)
            self.assertEqual(state.raw("ALPHA_FUNC_REF"), 128)
        with self.assertRaises(ValueError):
            pipeline.compare(0x999, 0, 0)
        with self.assertRaises(ValueError):
            pipeline.alpha_test(256, 0x207, 0)

    def test_depth_and_write_mask(self) -> None:
        db = self.db
        for func in range(0x200, 0x208):
            for incoming, stored in ((0.25, 0.5), (0.5, 0.5), (0.75, 0.5)):
                passed, write = pipeline.depth_test(incoming, stored, func, True)
                self.assertEqual(passed, pipeline.compare(func, incoming, stored))
                self.assertEqual(write, passed)
                self.assertFalse(pipeline.depth_test(incoming, stored, func, False)[1])
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("DEPTH_TEST_ENABLE"), [1])
            b.ring(sub, db.offset("DEPTH_WRITE_ENABLE"), [0])
            b.ring(sub, db.offset("DEPTH_FUNC"), [0x204])
            b.ring(sub, db.offset("DEPTH_RANGE_NEAR"), [fbits(0.25), fbits(0.75)])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("DEPTH_TEST_ENABLE"), 1)
            self.assertEqual(state.raw("DEPTH_WRITE_ENABLE"), 0)
            self.assertEqual(state.raw("DEPTH_FUNC"), 0x204)
            self.assertAlmostEqual(fvalue(state.raw("DEPTH_RANGE_NEAR")), 0.25)
            self.assertAlmostEqual(fvalue(state.raw("DEPTH_RANGE_FAR")), 0.75)

    def test_stencil_operations(self) -> None:
        db = self.db
        for op in (STENCIL_ZERO, STENCIL_KEEP, STENCIL_REPLACE, STENCIL_INCR, STENCIL_DECR,
                   STENCIL_INVERT, STENCIL_INCR_WRAP, STENCIL_DECR_WRAP):
            self.assertEqual(
                pipeline.stencil_op(op, 10, 77),
                {
                    STENCIL_ZERO: 0, STENCIL_KEEP: 10, STENCIL_REPLACE: 77,
                    STENCIL_INCR: 11, STENCIL_DECR: 9, STENCIL_INVERT: 245,
                    STENCIL_INCR_WRAP: 11, STENCIL_DECR_WRAP: 9,
                }[op],
            )
        self.assertEqual(pipeline.stencil_op(STENCIL_INCR, 255, 0), 255)
        self.assertEqual(pipeline.stencil_op(STENCIL_DECR, 0, 0), 0)
        self.assertEqual(pipeline.stencil_op(STENCIL_INCR_WRAP, 255, 0), 0)
        self.assertEqual(pipeline.stencil_op(STENCIL_DECR_WRAP, 0, 0), 255)
        # Passing with depth pass -> ZPASS op DECR, write mask 0x0F.
        self.assertEqual(
            pipeline.stencil_test(0x0F, 0x0F, 0x0F, 0x0F, 0x202, STENCIL_REPLACE,
                                  STENCIL_INCR, STENCIL_DECR, True),
            (True, 0x0E),
        )
        # Failing depth -> ZFAIL op INCR; bits outside write mask are preserved.
        self.assertEqual(
            pipeline.stencil_test(0xAF, 0x0F, 0x0F, 0x0F, 0x202, STENCIL_REPLACE,
                                  STENCIL_INCR, STENCIL_DECR, False),
            (True, 0xA0),
        )
        # Stencil compare fails -> FAIL op REPLACE.
        self.assertEqual(
            pipeline.stencil_test(0x03, 0x05, 0xFF, 0xFF, 0x202, STENCIL_REPLACE,
                                  STENCIL_INCR, STENCIL_DECR, True),
            (False, 0x05),
        )
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("STENCIL_ENABLE"), [1])
            b.ring(sub, db.offset("STENCIL_FUNC_FUNC"), [0x202, 0x05, 0x0F])
            b.ring(sub, db.offset("STENCIL_MASK"), [0x0F])
            b.ring(sub, db.offset("STENCIL_OP_FAIL"), [STENCIL_REPLACE, STENCIL_INCR, STENCIL_DECR])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("STENCIL_FUNC_REF"), 0x05)
            self.assertEqual(state.raw("STENCIL_FUNC_MASK"), 0x0F)
            self.assertEqual(state.raw("STENCIL_MASK"), 0x0F)
            self.assertEqual(state.raw("STENCIL_OP_ZPASS"), STENCIL_DECR)

    def test_blend_factors_and_equations(self) -> None:
        db = self.db
        src = (0.2, 0.4, 0.6, 0.8)
        dst = (0.5, 0.25, 0.75, 0.5)
        const = (0.1, 0.2, 0.3, 0.4)
        one_minus = lambda c: tuple(1.0 - x for x in c)  # noqa: E731
        expected = {
            BLEND_ZERO: (0.0, 0.0, 0.0, 0.0),
            BLEND_ONE: (1.0, 1.0, 1.0, 1.0),
            BLEND_SRC_COLOR: src,
            BLEND_ONE_MINUS_SRC_COLOR: one_minus(src),
            BLEND_SRC_ALPHA: (0.8, 0.8, 0.8, 0.8),
            BLEND_ONE_MINUS_SRC_ALPHA: (0.2, 0.2, 0.2, 0.2),
            BLEND_DST_ALPHA: (0.5, 0.5, 0.5, 0.5),
            BLEND_ONE_MINUS_DST_ALPHA: (0.5, 0.5, 0.5, 0.5),
            BLEND_DST_COLOR: dst,
            BLEND_ONE_MINUS_DST_COLOR: one_minus(dst),
            BLEND_SRC_ALPHA_SATURATE: (0.5, 0.5, 0.5, 1.0),
            BLEND_CONSTANT_COLOR: const,
            BLEND_ONE_MINUS_CONSTANT_COLOR: one_minus(const),
            BLEND_CONSTANT_ALPHA: (0.4, 0.4, 0.4, 0.4),
            BLEND_ONE_MINUS_CONSTANT_ALPHA: (0.6, 0.6, 0.6, 0.6),
        }
        for factor, wanted in expected.items():
            self.assertRgba(pipeline.blend_factor(factor, src, dst, const), wanted)
        # ADD, SUBTRACT, REVERSE_SUBTRACT, MIN, MAX on a controlled example.
        self.assertRgba(pipeline.blend(EQ_ADD, BLEND_ONE, BLEND_ONE, (0.2, 0.4, 0.6, 0.8),
                                       (0.5, 0.25, 0.75, 0.5)),
                         (0.7, 0.65, 1.0, 1.0))
        self.assertRgba(pipeline.blend(EQ_SUBTRACT, BLEND_ONE, BLEND_ONE, src, dst),
                         (0.0, 0.15, 0.0, 0.3))
        self.assertRgba(pipeline.blend(EQ_REVERSE_SUBTRACT, BLEND_ONE, BLEND_ONE, src, dst),
                         (0.3, 0.0, 0.15, 0.0))
        self.assertRgba(pipeline.blend(EQ_MIN, BLEND_ONE, BLEND_ONE, src, dst), (0.2, 0.25, 0.6, 0.5))
        self.assertRgba(pipeline.blend(EQ_MAX, BLEND_ONE, BLEND_ONE, src, dst), (0.5, 0.4, 0.75, 0.8))
        # Source-alpha blending.
        self.assertRgba(pipeline.blend(EQ_ADD, BLEND_SRC_ALPHA, BLEND_ONE_MINUS_SRC_ALPHA, src, dst),
                         (0.2 * 0.8 + 0.5 * 0.2, 0.4 * 0.8 + 0.25 * 0.2,
                          0.6 * 0.8 + 0.75 * 0.2, 0.8 * 0.8 + 0.5 * 0.2))
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("BLEND_FUNC_ENABLE"), [1])
            b.ring(sub, db.offset("BLEND_FACTOR_SRC"), [BLEND_SRC_ALPHA, BLEND_ONE_MINUS_SRC_ALPHA])
            b.ring(sub, db.offset("BLEND_EQUATION"), [EQ_ADD])
            blend_color = (0xFF << 24) | (0x12 << 16) | (0x34 << 8) | 0x56
            b.ring(sub, db.offset("BLEND_COLOR"), [blend_color])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("BLEND_FUNC_ENABLE"), 1)
            self.assertEqual(state.raw("BLEND_FACTOR_SRC"), BLEND_SRC_ALPHA)
            self.assertEqual(state.raw("BLEND_FACTOR_DST"), BLEND_ONE_MINUS_SRC_ALPHA)
            self.assertEqual(state.raw("BLEND_EQUATION"), EQ_ADD)
            self.assertEqual(state.field("BLEND_COLOR", "A"), 0xFF)
            self.assertEqual(state.field("BLEND_COLOR", "R"), 0x12)
            self.assertEqual(state.field("BLEND_COLOR", "G"), 0x34)
            self.assertEqual(state.field("BLEND_COLOR", "B"), 0x56)
        with self.assertRaises(ValueError):
            pipeline.blend_factor(0xDEAD, src, dst, const)

    def test_logic_ops_and_color_mask(self) -> None:
        db = self.db
        src, dst = 0xA5, 0x3C
        expected = [
            0x00, src & dst, src & (~dst & 0xFF), src, (~src & 0xFF) & dst, dst,
            src ^ dst, src | dst, (~(src | dst)) & 0xFF, (~(src ^ dst)) & 0xFF,
            (~dst) & 0xFF, src | (~dst & 0xFF), (~src) & 0xFF, ((~src) & 0xFF) | dst,
            (~(src & dst)) & 0xFF, 0xFF,
        ]
        for index, wanted in enumerate(expected):
            self.assertEqual(pipeline.logic_op(0x1500 + index, src, dst), wanted, index)
        color = (10, 20, 30, 40)  # R, G, B, A
        self.assertEqual(pipeline.color_mask_enabled(color, 0x01000000 | 0x00010000 | 0x00000100 | 0x00000001), color)
        self.assertEqual(pipeline.color_mask_enabled(color, 0), (0, 0, 0, 0))
        self.assertEqual(pipeline.color_mask_enabled(color, 1 << 16), (10, 0, 0, 0))
        self.assertEqual(pipeline.color_mask_enabled(color, 1 << 8), (0, 20, 0, 0))
        self.assertEqual(pipeline.color_mask_enabled(color, 1 << 0), (0, 0, 30, 0))
        self.assertEqual(pipeline.color_mask_enabled(color, 1 << 24), (0, 0, 0, 40))
        state = Nv15State(db)
        word = db.pack_fields("COLOR_MASK", A=1, R=0, G=1, B=1)
        state.put("COLOR_MASK", word)
        self.assertEqual(pipeline.color_mask_enabled(color, state.raw("COLOR_MASK")), (0, 20, 30, 40))
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("COLOR_LOGIC_OP_ENABLE"), [1])
            b.ring(sub, db.offset("COLOR_LOGIC_OP_OP"), [0x1506])
            b.ring(sub, db.offset("COLOR_MASK"), [word])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("COLOR_LOGIC_OP_ENABLE"), 1)
            self.assertEqual(state.raw("COLOR_LOGIC_OP_OP"), 0x1506)
            self.assertEqual(state.raw("COLOR_MASK"), word)
        with self.assertRaises(ValueError):
            pipeline.logic_op(0x1400, 1, 2)

    def test_cull_and_front_face(self) -> None:
        db = self.db
        # Positive signed area is CCW, negative is CW in the reference harness.
        self.assertFalse(pipeline.triangle_culled(CULL_BACK, FRONT_FACE_CCW, 1.0))
        self.assertTrue(pipeline.triangle_culled(CULL_BACK, FRONT_FACE_CCW, -1.0))
        self.assertTrue(pipeline.triangle_culled(CULL_FRONT, FRONT_FACE_CCW, 1.0))
        self.assertFalse(pipeline.triangle_culled(CULL_FRONT, FRONT_FACE_CCW, -1.0))
        self.assertTrue(pipeline.triangle_culled(CULL_FRONT_AND_BACK, FRONT_FACE_CCW, 1.0))
        self.assertTrue(pipeline.triangle_culled(CULL_BACK, FRONT_FACE_CW, 1.0))
        self.assertFalse(pipeline.triangle_culled(CULL_BACK, FRONT_FACE_CW, -1.0))
        self.assertFalse(pipeline.triangle_culled(CULL_BACK, FRONT_FACE_CCW, 0.0))
        b = start_stream("GL")
        b.ring(0, db.offset("CULL_FACE_ENABLE"), [1])
        b.ring(0, db.offset("CULL_FACE"), [CULL_FRONT])
        b.ring(0, db.offset("FRONT_FACE"), [FRONT_FACE_CW])
        state = Nv15State(db)
        state.apply_all(decode_builder(b, db))
        self.assertEqual(state.raw("CULL_FACE"), CULL_FRONT)
        self.assertEqual(state.raw("FRONT_FACE"), FRONT_FACE_CW)
        self.assertEqual(state.raw("CULL_FACE_ENABLE"), 1)

    def test_polygon_modes_and_offsets(self) -> None:
        db = self.db
        for front in ("POINT", "LINE", "FILL"):
            for back in ("POINT", "LINE", "FILL"):
                word = db.enum_value("POLYGON_MODE_FRONT", front)
                backword = db.enum_value("POLYGON_MODE_BACK", back)
                self.assertEqual(db.register("POLYGON_MODE_FRONT").enum_name(word), front)
                self.assertEqual(db.register("POLYGON_MODE_BACK").enum_name(backword), back)
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            b.ring(sub, db.offset("POLYGON_MODE_FRONT"), [
                db.enum_value("POLYGON_MODE_FRONT", "LINE"),
                db.enum_value("POLYGON_MODE_BACK", "FILL"),
            ])
            b.ring(sub, db.offset("POLYGON_OFFSET_POINT_ENABLE"), [0, 1, 1])
            b.ring(sub, db.offset("POLYGON_OFFSET_FACTOR"), [fbits(1.5), fbits(2.0)])
            b.ring(sub, db.offset("LINE_WIDTH"), [16])  # 2.0 pixels * 8
            b.ring(sub, db.offset("POINT_SIZE"), [24])  # 3.0 pixels * 8
            b.ring(sub, db.offset("LINE_SMOOTH_ENABLE"), [1])
            b.ring(sub, db.offset("POLYGON_SMOOTH_ENABLE"), [1])
            b.ring(sub, db.offset("POINT_PARAMETERS_ENABLE"), [1])
            b.ring(sub, db.offset("POINT_PARAMETER"), [fbits(0.5)])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(db.register("POLYGON_MODE_FRONT").enum_name(state.raw("POLYGON_MODE_FRONT")), "LINE")
            self.assertEqual(db.register("POLYGON_MODE_BACK").enum_name(state.raw("POLYGON_MODE_BACK")), "FILL")
            self.assertEqual(state.raw("POLYGON_OFFSET_POINT_ENABLE"), 0)
            self.assertEqual(state.raw("POLYGON_OFFSET_LINE_ENABLE"), 1)
            self.assertEqual(state.raw("POLYGON_OFFSET_FILL_ENABLE"), 1)
            self.assertAlmostEqual(fvalue(state.raw("POLYGON_OFFSET_FACTOR")), 1.5)
            self.assertAlmostEqual(fvalue(state.raw("POLYGON_OFFSET_UNITS")), 2.0)
            self.assertEqual(state.raw("LINE_WIDTH"), 16)
            self.assertEqual(state.raw("POINT_SIZE"), 24)
            self.assertEqual(state.raw("LINE_SMOOTH_ENABLE"), 1)
            self.assertEqual(state.raw("POLYGON_SMOOTH_ENABLE"), 1)
            self.assertAlmostEqual(fvalue(state.raw("POINT_PARAMETER", 0)), 0.5)

    def test_dither_shade_programming(self) -> None:
        db = self.db
        for shade in ("FLAT", "SMOOTH"):
            b = start_stream("GL")
            b.ring(0, db.offset("DITHER_ENABLE"), [1])
            b.ring(0, db.offset("SHADE_MODEL"), [db.enum_value("SHADE_MODEL", shade)])
            state = Nv15State(db)
            state.apply_all(decode_builder(b, db))
            self.assertEqual(state.raw("DITHER_ENABLE"), 1)
            self.assertEqual(db.register("SHADE_MODEL").enum_name(state.raw("SHADE_MODEL")), shade)


class Nv15CoverageTests(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.db = default_registry()

    @staticmethod
    def _has_test(name: str) -> bool:
        return any(
            isinstance(obj, type)
            and issubclass(obj, unittest.TestCase)
            and name in obj.__dict__
            for obj in globals().values()
        )

    def test_deferred_features_are_explicit(self) -> None:
        db = self.db
        keys = [item.key for item in FEATURES]
        self.assertEqual(len(keys), len(set(keys)))
        self.assertEqual({item.status for item in FEATURES},
                         {"functional", "register", "deferred"})
        self.assertGreaterEqual(len(capabilities_for("functional")), 10)
        self.assertGreaterEqual(len(capabilities_for("register")), 10)
        deferred = {item.key for item in capabilities_for("deferred")}
        self.assertEqual(deferred, {"fog.equation", "surface.swizzle_tiling", "aa.fsaa"})
        for item in FEATURES:
            self.assertTrue(item.opengl.strip(), item.key)
            self.assertTrue(item.direct3d.strip(), item.key)
            self.assertTrue(item.description.strip(), item.key)
            self.assertTrue(self._has_test(item.test),
                            f"{item.key}: no test method {item.test}")
            for path in item.registers:
                db.register(path)  # raises if a named interface disappeared
        report = "\n".join(feature_report_lines())
        self.assertIn("fog.equation", report)
        self.assertIn("deferred", report)

    def _common_stream(self, b: PushBuilder, sub: int) -> None:
        db = self.db
        b.ring(sub, db.offset("RT_HORIZ"), [db.pack_fields("RT_HORIZ", W=640, X=0),
                                             db.pack_fields("RT_VERT", H=480, Y=0)])
        b.ring(sub, db.offset("RT_FORMAT"), [db.pack_fields(
            "RT_FORMAT", TYPE="LINEAR", DEPTH="Z24S8", COLOR="A8R8G8B8")])
        b.ring(sub, db.offset("BLEND_FUNC_ENABLE"), [1])
        b.ring(sub, db.offset("BLEND_FACTOR_SRC"), [BLEND_SRC_ALPHA, BLEND_ONE_MINUS_SRC_ALPHA])
        b.ring(sub, db.offset("BLEND_EQUATION"), [EQ_ADD])
        b.ring(sub, db.offset("DEPTH_TEST_ENABLE"), [1])
        b.ring(sub, db.offset("DEPTH_FUNC"), [0x203])
        b.ring(sub, db.offset("COLOR_MASK"), [0x01010101])
        texfmt = db.pack_fields("TEX_FORMAT", FORMAT="A8R8G8B8", WRAP_S="REPEAT",
                                WRAP_T="CLAMP_TO_EDGE", BASE_SIZE_U=8, BASE_SIZE_V=8)
        b.ring(sub, db.offset("TEX_FORMAT", 0), [texfmt])
        b.ring(sub, db.offset("TEX_ENABLE", 0), [db.pack_fields(
            "TEX_ENABLE", CULL="DISABLED", ENABLE=1, ANISOTROPY=1)])
        b.ring(sub, db.offset("VTXBUF_FMT", 0), [db.pack_fields(
            "VTXBUF_FMT", TYPE="V32_FLOAT", FIELDS=4, STRIDE=16, HOMOGENEOUS=1)])
        b.ring(sub, db.offset("VTXBUF_BEGIN_END"), [db.enum_value("VTXBUF_BEGIN_END", "TRIANGLES")])
        b.ring(sub, db.offset("VTXBUF_BEGIN_END"), [0])

    def test_gl_and_d3d_streams_agree(self) -> None:
        db = self.db
        streams = {}
        for api in ("GL", "D3D7"):
            sub = subchannel_for(api)
            b = start_stream(api)
            self._common_stream(b, sub)
            writes = decode_builder(b, db)
            self.assertTrue(writes)
            self.assertEqual({w.subchannel for w in writes}, {sub})
            state = Nv15State(db)
            state.apply_all(writes)
            streams[api] = state
        self.assertEqual(streams["GL"].snapshot(), streams["D3D7"].snapshot())
        self.assertEqual(streams["GL"].render_target[0:2], (640, 480))
        self.assertTrue(streams["GL"].tex_enabled(0))
        self.assertEqual(streams["GL"].tex_format_name(0), "A8R8G8B8")
        # These are synthetic harness defaults, not a hardware/API rule.
        # Official 6.50 snippets show OpenGL with subchannels 0/1 and D3D with
        # 0/1/3/6; every subchannel is bound to the same NV11_3D class.
        self.assertEqual(GL_SUBCHANNEL, 0)
        self.assertEqual(D3D_SUBCHANNEL, 6)


if __name__ == "__main__":
    unittest.main()
