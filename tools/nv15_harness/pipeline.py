"""Host-side reference equations for NV15 pipeline mechanisms.

These routines are a *mechanism oracle* for the register encodings gathered
from Mesa and the NVIDIA driver.  They deliberately cover the arithmetic that
can be derived from those sources; rasterisation tie-breaking, exact filtering
rounding, fog hardware approximation and memory swizzles are outside their
claim and are recorded as deferred in the specification.
"""

from __future__ import annotations

import math
from typing import Iterable, Mapping, Sequence

Rgba = tuple[float, float, float, float]
Rgb = tuple[float, float, float]
Rgba8 = tuple[int, int, int, int]

# Values are also present in specs/nv15-3d-registry.json.  tests/test_nv15.py
# checks this duplication so a registry change cannot silently desynchronise
# the executable equations.
COMPARE_NEVER = 0x200
COMPARE_LESS = 0x201
COMPARE_EQUAL = 0x202
COMPARE_LEQUAL = 0x203
COMPARE_GREATER = 0x204
COMPARE_NOTEQUAL = 0x205
COMPARE_GEQUAL = 0x206
COMPARE_ALWAYS = 0x207

BLEND_ZERO = 0x0000
BLEND_ONE = 0x0001
BLEND_SRC_COLOR = 0x0300
BLEND_ONE_MINUS_SRC_COLOR = 0x0301
BLEND_SRC_ALPHA = 0x0302
BLEND_ONE_MINUS_SRC_ALPHA = 0x0303
BLEND_DST_ALPHA = 0x0304
BLEND_ONE_MINUS_DST_ALPHA = 0x0305
BLEND_DST_COLOR = 0x0306
BLEND_ONE_MINUS_DST_COLOR = 0x0307
BLEND_SRC_ALPHA_SATURATE = 0x0308
BLEND_CONSTANT_COLOR = 0x8001
BLEND_ONE_MINUS_CONSTANT_COLOR = 0x8002
BLEND_CONSTANT_ALPHA = 0x8003
BLEND_ONE_MINUS_CONSTANT_ALPHA = 0x8004

EQ_ADD = 0x8006
EQ_MIN = 0x8007
EQ_MAX = 0x8008
EQ_SUBTRACT = 0x800A
EQ_REVERSE_SUBTRACT = 0x800B

STENCIL_ZERO = 0x0000
STENCIL_INVERT = 0x150A
STENCIL_KEEP = 0x1E00
STENCIL_REPLACE = 0x1E01
STENCIL_INCR = 0x1E02
STENCIL_DECR = 0x1E03
STENCIL_INCR_WRAP = 0x8507
STENCIL_DECR_WRAP = 0x8508

CULL_FRONT = 0x0404
CULL_BACK = 0x0405
CULL_FRONT_AND_BACK = 0x0408
FRONT_FACE_CW = 0x0900
FRONT_FACE_CCW = 0x0901

POLYGON_POINT = 0x1B00
POLYGON_LINE = 0x1B01
POLYGON_FILL = 0x1B02
SHADE_FLAT = 0x1D00
SHADE_SMOOTH = 0x1D01


def clamp01(value: float) -> float:
    return min(1.0, max(0.0, value))


def _clamp_rgba(value: Sequence[float]) -> Rgba:
    return tuple(clamp01(float(x)) for x in value)  # type: ignore[return-value]


def compare(func: int, lhs: float, rhs: float) -> bool:
    """Evaluate one of the eight NV15/GL comparison functions."""

    table = {
        COMPARE_NEVER: lambda a, b: False,
        COMPARE_LESS: lambda a, b: a < b,
        COMPARE_EQUAL: lambda a, b: a == b,
        COMPARE_LEQUAL: lambda a, b: a <= b,
        COMPARE_GREATER: lambda a, b: a > b,
        COMPARE_NOTEQUAL: lambda a, b: a != b,
        COMPARE_GEQUAL: lambda a, b: a >= b,
        COMPARE_ALWAYS: lambda a, b: True,
    }
    try:
        return table[func](lhs, rhs)
    except KeyError as exc:
        raise ValueError(f"unknown comparison function 0x{func:x}") from exc


def blend_factor(
    factor: int, src: Rgba, dst: Rgba, constant: Rgba
) -> Rgba:
    """Return the four-channel blend factor selected by an NV15 enum."""

    def channel(index: int) -> float:
        if factor == BLEND_ZERO:
            return 0.0
        if factor == BLEND_ONE:
            return 1.0
        if factor == BLEND_SRC_COLOR:
            return src[index]
        if factor == BLEND_ONE_MINUS_SRC_COLOR:
            return 1.0 - src[index]
        if factor == BLEND_SRC_ALPHA:
            return src[3]
        if factor == BLEND_ONE_MINUS_SRC_ALPHA:
            return 1.0 - src[3]
        if factor == BLEND_DST_ALPHA:
            return dst[3]
        if factor == BLEND_ONE_MINUS_DST_ALPHA:
            return 1.0 - dst[3]
        if factor == BLEND_DST_COLOR:
            return dst[index]
        if factor == BLEND_ONE_MINUS_DST_COLOR:
            return 1.0 - dst[index]
        if factor == BLEND_SRC_ALPHA_SATURATE:
            return min(src[3], 1.0 - dst[3]) if index < 3 else 1.0
        if factor == BLEND_CONSTANT_COLOR:
            return constant[index]
        if factor == BLEND_ONE_MINUS_CONSTANT_COLOR:
            return 1.0 - constant[index]
        if factor == BLEND_CONSTANT_ALPHA:
            return constant[3]
        if factor == BLEND_ONE_MINUS_CONSTANT_ALPHA:
            return 1.0 - constant[3]
        raise ValueError(f"unknown blend factor 0x{factor:x}")

    return tuple(channel(i) for i in range(4))  # type: ignore[return-value]


def blend(
    equation: int,
    src_factor: int,
    dst_factor: int,
    src: Rgba,
    dst: Rgba,
    constant: Rgba = (0.0, 0.0, 0.0, 0.0),
) -> Rgba:
    """Evaluate scalar RGB/alpha blend equations supported by NV15."""

    fs = blend_factor(src_factor, src, dst, constant)
    fd = blend_factor(dst_factor, src, dst, constant)
    result: list[float] = []
    for index in range(4):
        s = src[index] * fs[index]
        d = dst[index] * fd[index]
        if equation == EQ_ADD:
            value = s + d
        elif equation == EQ_SUBTRACT:
            value = s - d
        elif equation == EQ_REVERSE_SUBTRACT:
            value = d - s
        elif equation == EQ_MIN:
            value = min(src[index], dst[index])
        elif equation == EQ_MAX:
            value = max(src[index], dst[index])
        else:
            raise ValueError(f"unknown blend equation 0x{equation:x}")
        result.append(clamp01(value))
    return tuple(result)  # type: ignore[return-value]


def alpha_test(alpha_byte: int, func: int, reference: int) -> bool:
    if not 0 <= alpha_byte <= 255 or not 0 <= reference <= 255:
        raise ValueError("alpha test operands are 8-bit")
    return compare(func, float(alpha_byte), float(reference))


def depth_test(incoming: float, stored: float, func: int, write_enabled: bool) -> tuple[bool, bool]:
    passed = compare(func, incoming, stored)
    return passed, passed and write_enabled


def stencil_op(op: int, current: int, reference: int) -> int:
    """Apply one stencil operation to an 8-bit value without the write mask."""

    current &= 0xFF
    reference &= 0xFF
    if op == STENCIL_ZERO:
        return 0
    if op == STENCIL_KEEP:
        return current
    if op == STENCIL_REPLACE:
        return reference
    if op == STENCIL_INCR:
        return min(current + 1, 0xFF)
    if op == STENCIL_DECR:
        return max(current - 1, 0)
    if op == STENCIL_INVERT:
        return (~current) & 0xFF
    if op == STENCIL_INCR_WRAP:
        return (current + 1) & 0xFF
    if op == STENCIL_DECR_WRAP:
        return (current - 1) & 0xFF
    raise ValueError(f"unknown stencil op 0x{op:x}")


def stencil_test(
    current: int,
    reference: int,
    compare_mask: int,
    write_mask: int,
    func: int,
    fail_op: int,
    zfail_op: int,
    zpass_op: int,
    depth_passed: bool,
) -> tuple[bool, int]:
    """Return (passes, new_stencil_value) for a single fragment."""

    passed = compare(func, float(reference & compare_mask), float(current & compare_mask))
    selected = zpass_op if passed and depth_passed else zfail_op if passed else fail_op
    new_value = (stencil_op(selected, current, reference) & write_mask) | (
        current & (~write_mask & 0xFF)
    )
    return passed, new_value


def logic_op(op: int, src: int, dst: int) -> int:
    """Apply one GL/NV logic op to an 8-bit channel."""

    if not (0x1500 <= op <= 0x150F):
        raise ValueError(f"unknown logic op 0x{op:x}")
    s, d = src & 0xFF, dst & 0xFF
    # GL logic-op values 0x1500..0x150F encode the truth table in this order.
    table = [
        lambda: 0,
        lambda: s & d,
        lambda: s & ~d,
        lambda: s,
        lambda: ~s & d,
        lambda: d,
        lambda: s ^ d,
        lambda: s | d,
        lambda: ~(s | d),
        lambda: ~(s ^ d),
        lambda: ~d,
        lambda: s | ~d,
        lambda: ~s,
        lambda: ~s | d,
        lambda: ~(s & d),
        lambda: 0xFF,
    ]
    return table[op - 0x1500]() & 0xFF


def color_mask_enabled(color: Sequence[int], mask_word: int) -> tuple[int, int, int, int]:
    """Apply the packed A/R/G/B enable bits of NV10_3D_COLOR_MASK.

    ``color`` is in R,G,B,A order while the register bits are A=24, R=16,
    G=8, B=0 (as emitted by Mesa's nv10_emit_color_mask).
    """

    return (
        color[0] if mask_word & (1 << 16) else 0,
        color[1] if mask_word & (1 << 8) else 0,
        color[2] if mask_word & (1 << 0) else 0,
        color[3] if mask_word & (1 << 24) else 0,
    )


def triangle_culled(cull_mode: int, front_face: int, signed_area: float) -> bool:
    """Cull a screen-space triangle; positive area is counter-clockwise."""

    if signed_area == 0:
        return False
    ccw = signed_area > 0
    is_front = ccw if front_face == FRONT_FACE_CCW else not ccw
    if cull_mode == CULL_FRONT:
        return is_front
    if cull_mode == CULL_BACK:
        return not is_front
    if cull_mode == CULL_FRONT_AND_BACK:
        return True
    raise ValueError(f"unknown cull mode 0x{cull_mode:x}")


# ---------------------------------------------------------------------------
# Texture formats and S3TC


def _expand5(value: int) -> int:
    return (value << 3) | (value >> 2)


def _expand6(value: int) -> int:
    return (value << 2) | (value >> 4)


def _rgb565(word: int) -> tuple[int, int, int]:
    return (
        _expand5((word >> 11) & 0x1F),
        _expand6((word >> 5) & 0x3F),
        _expand5(word & 0x1F),
    )


def decode_texel(format_value: int, raw: int, palette: Sequence[Rgba8] | None = None) -> Rgba8:
    """Decode one uncompressed texel to 8-bit RGBA.

    The values are the ``NV10_3D_TEX_FORMAT_FORMAT`` enumerants from Mesa's
    NV10 XML database, not GL internal-format numbers.
    """

    f = format_value
    if f == 0:  # L8
        l = raw & 0xFF
        return (l, l, l, 0xFF)
    if f in (1, 19):  # I8, I8_RECT (NV10..NV17 encoding)
        i = raw & 0xFF
        return (i, i, i, i)
    if f in (2, 16):  # A1R5G5B5, A1R5G5B5_RECT
        return (
            _expand5((raw >> 10) & 0x1F),
            _expand5((raw >> 5) & 0x1F),
            _expand5(raw & 0x1F),
            0xFF if raw & 0x8000 else 0,
        )
    if f == 4:  # A4R4G4B4
        return (
            ((raw >> 8) & 0xF) * 17,
            ((raw >> 4) & 0xF) * 17,
            (raw & 0xF) * 17,
            ((raw >> 12) & 0xF) * 17,
        )
    if f in (5, 17):  # R5G6B5, R5G6B5_RECT
        r, g, b = _rgb565(raw)
        return (r, g, b, 0xFF)
    if f in (6, 18):  # A8R8G8B8, A8R8G8B8_RECT
        return (
            (raw >> 16) & 0xFF,
            (raw >> 8) & 0xFF,
            raw & 0xFF,
            (raw >> 24) & 0xFF,
        )
    if f == 7:  # X8R8G8B8
        return ((raw >> 16) & 0xFF, (raw >> 8) & 0xFF, raw & 0xFF, 0xFF)
    if f == 11:  # INDEX8
        if palette is None:
            raise ValueError("INDEX8 needs an explicit palette")
        return palette[raw & 0xFF]
    raise ValueError(f"texel format {f} is not an uncompressed format handled here")


def _interpolate(a: int, b: int, numerator: int, denominator: int) -> int:
    return (a * (denominator - numerator) + b * numerator + denominator // 2) // denominator


def _s3tc_color_block(block: bytes, four_color: bool) -> list[Rgba8]:
    if len(block) < 8:
        raise ValueError("S3TC color block needs 8 bytes")
    c0 = block[0] | (block[1] << 8)
    c1 = block[2] | (block[3] << 8)
    rgb0, rgb1 = _rgb565(c0), _rgb565(c1)
    colors: list[Rgba8] = [(*rgb0, 0xFF), (*rgb1, 0xFF)]
    if four_color or c0 > c1:
        colors.append((_interpolate(rgb0[0], rgb1[0], 1, 3), _interpolate(rgb0[1], rgb1[1], 1, 3),
                       _interpolate(rgb0[2], rgb1[2], 1, 3), 0xFF))
        colors.append((_interpolate(rgb0[0], rgb1[0], 2, 3), _interpolate(rgb0[1], rgb1[1], 2, 3),
                       _interpolate(rgb0[2], rgb1[2], 2, 3), 0xFF))
    else:
        colors.append((_interpolate(rgb0[0], rgb1[0], 1, 2), _interpolate(rgb0[1], rgb1[1], 1, 2),
                       _interpolate(rgb0[2], rgb1[2], 1, 2), 0xFF))
        colors.append((0, 0, 0, 0))
    result: list[Rgba8] = []
    lookup = block[4] | (block[5] << 8) | (block[6] << 16) | (block[7] << 24)
    for pixel in range(16):
        result.append(colors[(lookup >> (2 * pixel)) & 3])
    return result


def decode_s3tc_block(format_value: int, block: bytes) -> list[Rgba8]:
    """Decode DXT1 / DXT3 / DXT5 (NV15 enum values 12 / 14 / 15)."""

    if format_value == 12:  # DXT1
        return _s3tc_color_block(block, four_color=False)
    if format_value == 14:  # DXT3
        if len(block) < 16:
            raise ValueError("DXT3 block needs 16 bytes")
        alpha_bits = int.from_bytes(block[:8], "little")
        colors = _s3tc_color_block(block[8:16], four_color=True)
        return [(r, g, b, ((alpha_bits >> (4 * i)) & 0xF) * 17 + 0) for i, (r, g, b, _) in enumerate(colors)]
    if format_value == 15:  # DXT5
        if len(block) < 16:
            raise ValueError("DXT5 block needs 16 bytes")
        a0, a1 = block[0], block[1]
        if a0 > a1:
            alphas = [a0, a1] + [
                ((7 - i) * a0 + i * a1 + 3) // 7 for i in range(1, 7)
            ]
        else:
            alphas = [a0, a1] + [
                ((5 - i) * a0 + i * a1 + 2) // 5 for i in range(1, 5)
            ] + [0, 0xFF]
        bits = int.from_bytes(block[2:8], "little")
        colors = _s3tc_color_block(block[8:16], four_color=True)
        return [
            (r, g, b, alphas[(bits >> (3 * i)) & 7])
            for i, (r, g, b, _) in enumerate(colors)
        ]
    raise ValueError("format is not DXT1/DXT3/DXT5")


def wrap_index(mode: int, coordinate: float, size: int) -> int | None:
    """Map a normalized coordinate to a texel, or None for border fetch.

    ``mode`` is the NV4/nv10 wrap enumerant (1 repeat, 2 mirrored repeat,
    3 clamp to edge, 4 clamp to border, 5 clamp).  This is a mechanism-level
    oracle, not a claim about fixed-point clipping at the edge of the chip.
    """

    if size <= 0:
        raise ValueError("texture size must be positive")
    x = coordinate * size
    if mode == 1:
        return math.floor(x) % size
    if mode == 2:
        period = 2 * size
        x = math.floor(x) % period
        return x if x < size else period - 1 - x
    if mode in (3, 5):
        return min(size - 1, max(0, math.floor(x)))
    if mode == 4:
        ix = math.floor(x)
        return ix if 0 <= ix < size else None
    raise ValueError(f"unknown wrap mode {mode}")


# ---------------------------------------------------------------------------
# Register combiners


def _named(values: Mapping[str, int], number: int) -> str:
    for name, value in values.items():
        if value == number:
            return name
    raise ValueError(f"value 0x{number:x} is absent from enum")


def _map_scalar(mapping: int, value: float, signed: bool = False) -> float:
    if mapping == 0:  # UNSIGNED_IDENTITY
        return value
    if mapping == 1:  # UNSIGNED_INVERT
        return 1.0 - value
    if mapping == 2:  # EXPAND_NORMAL
        return 2.0 * value - 1.0
    if mapping == 3:  # EXPAND_NEGATE
        return 1.0 - 2.0 * value
    if mapping == 4:  # HALF_BIAS_NORMAL
        return value - 0.5
    if mapping == 5:  # HALF_BIAS_NEGATE
        return 0.5 - value
    if mapping == 6:  # SIGNED_IDENTITY
        return value
    if mapping == 7:  # SIGNED_NEGATE
        return -value
    raise ValueError(f"unknown register-combiner mapping {mapping}")


RC_VARIABLES = {
    "ZERO": 0,
    "CONSTANT_COLOR0": 1,
    "CONSTANT_COLOR1": 2,
    "FOG": 3,
    "PRIMARY_COLOR": 4,
    "SECONDARY_COLOR": 5,
    "TEXTURE0": 8,
    "TEXTURE1": 9,
    "TEXTURE2": 10,
    "TEXTURE3": 11,
    "SPARE0": 12,
    "SPARE1": 13,
    "SPARE0_PLUS_SECONDARY_COLOR": 14,
    "E_TIMES_F": 15,
}
RC_USAGE = {"RGB": 0, "ALPHA": 1}
RC_MAPPING = {
    "UNSIGNED_IDENTITY": 0,
    "UNSIGNED_INVERT": 1,
    "EXPAND_NORMAL": 2,
    "EXPAND_NEGATE": 3,
    "HALF_BIAS_NORMAL": 4,
    "HALF_BIAS_NEGATE": 5,
    "SIGNED_IDENTITY": 6,
    "SIGNED_NEGATE": 7,
}


def _input_operand(
    word: int,
    slot: str,
    variables: Mapping[str, Rgba],
    *,
    component_style: str,
) -> tuple[float, ...]:
    """Decode one A/B/C/D/E/F/G input slot from RC_IN/RGB or FINAL."""

    # These layouts are regular across RC_IN_ALPHA/RGB and RC_FINAL0/1.
    input_shift = {"A": 24, "B": 16, "C": 8, "D": 0, "E": 24, "F": 16, "G": 8}[slot]
    usage_shift = input_shift + 4
    mapping_shift = input_shift + 5
    source = (word >> input_shift) & 0xF
    usage = (word >> usage_shift) & 1
    mapping = (word >> mapping_shift) & 7
    variable = variables.get(_named(RC_VARIABLES, source), (0.0, 0.0, 0.0, 0.0))
    if component_style == "alpha":
        # RC_IN_ALPHA's COMPONENT_USAGE is BLUE (0) / ALPHA (1), unlike
        # the RGB combiner whose bit selects RGB (0) / ALPHA (1).
        scalar = variable[3] if usage == 1 else variable[2]
        return (_map_scalar(mapping, scalar),) * 3
    if usage == 1:
        scalar = variable[3]
        return (_map_scalar(mapping, scalar),) * 3
    return tuple(_map_scalar(mapping, channel) for channel in variable[:3])


def _dot(a: Sequence[float], b: Sequence[float]) -> float:
    return sum(x * y for x, y in zip(a, b))


def _scale_rc(value: Sequence[float], scale: int) -> tuple[float, ...]:
    factor = {0: 1.0, 1: 2.0, 2: 4.0, 3: 0.5}[scale]
    return tuple(clamp01(v * factor) for v in value)


def eval_rc_stage(
    input_words: Sequence[int],
    out_word: int,
    variables: Mapping[str, Rgba],
    *,
    is_rgb: bool,
) -> Rgba:
    """Evaluate one NV15 general combiner stage for the SPARE0 output.

    ``input_words`` is (RC_IN_x or RC_FINAL0) for RGB stages and
    (RC_IN_ALPHA) for alpha stages.  The function follows Mesa 7.11.2's
    ``setup_combiner`` encoding: AB -> SPARE0, CD -> SPARE0 or sum -> SPARE0.
    """

    inp = input_words[0]
    # Slot positions for the two RC_IN register kinds are identical.
    a = _input_operand(inp, "A", variables, component_style="rgb" if is_rgb else "alpha")
    b = _input_operand(inp, "B", variables, component_style="rgb" if is_rgb else "alpha")
    c = _input_operand(inp, "C", variables, component_style="rgb" if is_rgb else "alpha")
    d = _input_operand(inp, "D", variables, component_style="rgb" if is_rgb else "alpha")

    def ab_value() -> tuple[float, ...]:
        if is_rgb and (out_word & 1 << 13):
            return (_dot(a, b),) * 3
        if is_rgb:
            return tuple(x * y for x, y in zip(a, b))
        return (a[0] * b[0],)

    def cd_value() -> tuple[float, ...]:
        if is_rgb and (out_word & 1 << 12):
            return (_dot(c, d),) * 3
        if is_rgb:
            return tuple(x * y for x, y in zip(c, d))
        return (c[0] * d[0],)

    ab = ab_value()
    cd = cd_value()
    sum_value = tuple(x + y for x, y in zip(ab, cd))
    ab_out = (out_word >> 4) & 0xF
    cd_out = (out_word >> 0) & 0xF
    sum_out = (out_word >> 8) & 0xF
    # SPARE0 = 12.  Mesa's NV10 state emitter always selects SPARE0 as the
    # stage result; accepting another single route would require a more
    # complete register-combiner scheduler and is not used by this harness.
    routes = []
    if ab_out == RC_VARIABLES["SPARE0"]:
        routes.append(ab)
    if cd_out == RC_VARIABLES["SPARE0"]:
        routes.append(cd)
    if sum_out == RC_VARIABLES["SPARE0"]:
        routes.append(sum_value)
    if len(routes) != 1:
        raise ValueError("stage must route exactly one of AB/CD/SUM to SPARE0")
    result = list(routes[0])
    if (out_word >> 15) & 1:  # BIAS_BY_NEGATIVE_ONE_HALF
        result = [x - 0.5 for x in result]
    result = _scale_rc(result, (out_word >> 16) & 3)
    if is_rgb:
        return (*result, 0.0)
    return (result[0], result[0], result[0], result[0])


def eval_rc_rgb_stage(
    input_word: int, out_word: int, variables: Mapping[str, Rgba]
) -> Rgba:
    value = eval_rc_stage([input_word], out_word, variables, is_rgb=True)
    variables["SPARE0"] = value
    return value


def eval_rc_alpha_stage(
    input_word: int, out_word: int, variables: Mapping[str, Rgba]
) -> float:
    return eval_rc_stage([input_word], out_word, variables, is_rgb=False)[0]


def eval_rc_stage_rgba(
    rgb_in: int,
    rgb_out: int,
    alpha_in: int,
    alpha_out: int,
    variables: dict[str, Rgba],
) -> Rgba:
    """Evaluate both halves of a general combiner and publish SPARE0.

    NV10 has two texture units; each has a separate RGB and alpha combiner.
    SPARE0 is the combined RGBA value consumed by the next stage/final mux.
    """

    rgb = eval_rc_stage([rgb_in], rgb_out, variables, is_rgb=True)
    alpha = eval_rc_stage([alpha_in], alpha_out, variables, is_rgb=False)[0]
    result = (rgb[0], rgb[1], rgb[2], alpha)
    variables["SPARE0"] = result
    return result


def eval_final_combiner(
    final0: int, final1: int, variables: Mapping[str, Rgba]
) -> Rgba:
    """Evaluate the NV10 final combiner equation from Mesa's comment.

    RGB output is A*B + (1-A)*C + D; when D selects E_TIMES_F the D value is
    E*F.  Output alpha is the mapped G input.  The result is clamped.
    """

    slots = {slot: _input_operand(final0, slot, variables, component_style="rgb") for slot in "ABCD"}
    e = _input_operand(final1, "E", variables, component_style="rgb")
    f = _input_operand(final1, "F", variables, component_style="rgb")
    g = _input_operand(final1, "G", variables, component_style="rgb")
    d_input = (final0 >> 0) & 0xF
    out: list[float] = []
    for channel in range(3):
        a = slots["A"][channel]
        b = slots["B"][channel]
        c = slots["C"][channel]
        if d_input == RC_VARIABLES["E_TIMES_F"]:
            d = e[channel] * f[channel]
        else:
            d = slots["D"][channel]
        out.append(clamp01(a * b + (1.0 - a) * c + d))
    alpha = g[0]
    return (out[0], out[1], out[2], alpha)
