"""OpenGL / Direct3D feature matrix and synthetic capture builders.

The matrix is also the source of the human-readable coverage table in
specs/nv15.md.  A capability marked ``functional`` has a reference-equation
test in tests/test_nv15.py; ``register`` means the method/bit-field encoding is
checked but the ASIC's exact arithmetic or memory layout is not claimed;
``deferred`` is an intentionally explicit hole, not a passing emulation claim.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Iterable

from .packet import Nv15Class, PushBuilder


OBJECT_HANDLE = 0xBEEF0001
GL_SUBCHANNEL = 0
D3D_SUBCHANNEL = 6


@dataclass(frozen=True)
class Capability:
    key: str
    area: str
    opengl: str
    direct3d: str
    status: str
    test: str
    description: str
    registers: tuple[str, ...] = ()


FEATURES: tuple[Capability, ...] = (
    Capability(
        "bus.push_stream", "bus", "Mesa libdrm_nouveau pushbuffer",
        "nvdd32.dll PGRAPH pushbuffer", "functional", "test_push_header_format",
        "NV04-format incrementing and non-incrementing packets, count and reserved bits.",
        ("RT_HORIZ", "VTXBUF_BATCH"),
    ),
    Capability(
        "bus.object_binding", "bus", "NV11_3D, dynamic subchannels",
        "nvdd32 snippets use subchannels 0/1/3/6",
        "functional", "test_subchannel_bind_and_class_gate",
        "Method 0 binds a handle; only the 0x96 class is decoded as NV15 3D.",
    ),
    Capability(
        "bus.nv17_rejection", "bus", "NV15 has no NV17 methods", "not exposed by nvdd32 for NV15",
        "functional", "test_nv17_only_methods_rejected",
        "NV17-only hier-Z, zclear and color-mask-enable methods are rejected for NV15.",
    ),
    Capability(
        "surface.setup", "surface", "glDraw/glClear target setup", "D3D7 render target / depth surface",
        "register", "test_surface_and_viewport_programming",
        "Color/depth formats, pitch, offsets, render-target rectangle and viewport transform.",
        ("RT_HORIZ", "RT_VERT", "RT_FORMAT", "RT_PITCH", "COLOR_OFFSET", "ZETA_OFFSET",
         "VIEWPORT_TRANSLATE_X"),
    ),
    Capability(
        "surface.clip", "surface", "glViewport/glScissor", "D3D7 viewport and scissor rectangle",
        "register", "test_surface_and_viewport_programming",
        "Per-viewport clip envelopes (8 slots) and viewport origin/size.",
        ("VIEWPORT_CLIP_HORIZ", "VIEWPORT_CLIP_VERT", "VIEWPORT_CLIP_MODE"),
    ),
    Capability(
        "surface.flip", "surface", "wglSwapBuffers", "IDirectDrawSurface7::Flip",
        "register", "test_flip_methods_and_offsets",
        "NV11-era flip method window; actual vblank scheduling is not modelled.",
        ("FLIP_SET_READ", "FLIP_SET_WRITE", "FLIP_MAX", "FLIP_INCR_WRITE", "FLIP_WAIT"),
    ),
    Capability(
        "vertex.immediate", "vertex", "glBegin/glEnd immediate attributes",
        "D3D7 FVF transformed vertices", "register", "test_vertex_submission_modes",
        "Inline position, color, color1, texture coordinates, normal, fog and weight methods.",
        ("VERTEX_POS_4F_X", "VERTEX_COL_4F_R", "VERTEX_TX0_4F_S", "VERTEX_TX1_4F_S",
         "VERTEX_NOR_3F_X", "VERTEX_FOG_1F", "VERTEX_BEGIN_END"),
    ),
    Capability(
        "vertex.format", "vertex", "glVertexPointer/glColorPointer/etc.", "D3D7 FVF vertex streams",
        "register", "test_vertex_buffer_format",
        "Eight attribute slots: type, component count, stride and homogeneous position.",
        ("VTXBUF_OFFSET", "VTXBUF_FMT", "VTXBUF_VALIDATE"),
    ),
    Capability(
        "vertex.batch", "vertex", "glDrawArrays/glDrawElements", "D3D7 DrawIndexedPrimitive",
        "register", "test_batching_and_indices",
        "Immediate, 16/32-bit indexed and batched FIFO submission paths.",
        ("VTXBUF_ELEMENT_U16", "VTXBUF_ELEMENT_U32", "VTXBUF_BATCH", "VTXBUF_BEGIN_END"),
    ),
    Capability(
        "vertex.topology", "vertex", "GL point/line/triangle/quad/polygon primitives",
        "D3D7 point/line/triangle strip/fan lists", "register", "test_primitive_types_encoding",
        "All ten primitive enum values admitted by the NV15 begin/end methods.",
        ("VTXBUF_BEGIN_END",),
    ),
    Capability(
        "tnl.matrices", "tnl", "GL modelview/projection/texture matrices", "D3D7 world/view/proj matrices",
        "register", "test_matrix_and_texgen_programming",
        "Two modelview matrices with inverse matrices, projection, texture matrices, viewport translate.",
        ("MODELVIEW_MATRIX", "INVERSE_MODELVIEW_MATRIX", "PROJECTION_MATRIX",
         "VIEW_MATRIX_ENABLE", "TEX_MATRIX", "TEX_MATRIX_ENABLE"),
    ),
    Capability(
        "tnl.lighting", "tnl", "GL_LIGHT0..7 / material state", "D3D7 lighting and material render states",
        "register", "test_lighting_and_material_programming",
        "Eight light slots, ambient/diffuse/specular, spot cutoff array, attenuation, local viewer and color material.",
        ("ENABLED_LIGHTS", "LIGHT_MODEL", "COLOR_MATERIAL", "MATERIAL_FACTOR_R",
         "LIGHT_AMBIENT_R", "LIGHT_DIFFUSE_R", "LIGHT_SPECULAR_R", "LIGHT_POSITION_X",
         "LIGHT_ATTENUATION_CONSTANT", "LIGHT_SPOT_CUTOFF", "MATERIAL_SHININESS"),
    ),
    Capability(
        "fog.programming", "fog", "GL_FOG / GL_EXT_fog_coord", "D3D7 vertex fog render states",
        "register", "test_fog_programming",
        "Fog source, mode, color and three coefficients; exact hardware fog approximation is deferred.",
        ("FOG_MODE", "FOG_COORD", "FOG_ENABLE", "FOG_COLOR", "FOG_COEFF"),
    ),
    Capability(
        "texture.objects", "texture", "glBindTexture/glTexImage2D", "D3D7 texture surfaces/stages",
        "register", "test_texture_object_programming",
        "Two texture units: offset, format word, enable, rectangle pitch/size, filter and palette offset.",
        ("TEX_OFFSET", "TEX_FORMAT", "TEX_ENABLE", "TEX_NPOT_PITCH", "TEX_NPOT_SIZE",
         "TEX_FILTER", "TEX_PALETTE_OFFSET"),
    ),
    Capability(
        "texture.formats", "texture", "GL_RGBA8/RGB565/RGBA4444/RGB5A1/L8/I8/INDEX8", "D3D7 texture format surface",
        "functional", "test_texture_formats",
        "Uncompressed texel decoding for the Mesa NV10 format set and rectangle variants.",
        ("TEX_FORMAT",),
    ),
    Capability(
        "texture.s3tc", "texture", "GL_EXT_texture_compression_s3tc / GL_S3_s3tc", "D3D7 DXT1/3/5 texture format",
        "functional", "test_s3tc_decode",
        "DXT1, DXT3 and DXT5 block decode; memory layout/tiling is not part of this check.",
        ("TEX_FORMAT",),
    ),
    Capability(
        "texture.wrap", "texture", "GL_REPEAT/MIRRORED_REPEAT/CLAMP*", "D3D7 ADDRESSU/V and WRAP0",
        "functional", "test_texture_wrap_modes",
        "Wrap modes 1..5; border fetch returns None.",
        ("TEX_FORMAT",),
    ),
    Capability(
        "texture.mipmap_filter", "texture", "min/mag filter, mipmap, LOD bias, anisotropy", "D3D7 texture stage filter states",
        "register", "test_texture_format_filter_fields",
        "All Mesa min/mag filter enumerants, anisotropy field, LOD bias and min/max LOD.",
        ("TEX_FILTER", "TEX_ENABLE"),
    ),
    Capability(
        "texture.cube_rect", "texture", "texture rectangle + cube-map format bit", "D3D7 cube maps / rectangle textures",
        "register", "test_texture_cube_rectangle_bits",
        "CUBE_MAP and NPOT/rectangle format selection are encoded, not sampled bit-exactly.",
        ("TEX_FORMAT", "TEX_NPOT_PITCH", "TEX_NPOT_SIZE"),
    ),
    Capability(
        "texgen", "texture", "GL_EYE/OBJECT_LINEAR, SPHERE/NORMAL/REFLECTION map",
        "D3D7 texture coordinate generation", "register", "test_matrix_and_texgen_programming",
        "Two texture-coordinate units, four coordinates each, mode and A/B/C/D coefficients.",
        ("TEX_GEN_MODE", "TEX_GEN_COEFF_A", "TEX_GEN_COEFF_B", "TEX_GEN_COEFF_C",
         "TEX_GEN_COEFF_D"),
    ),
    Capability(
        "texenv.replace_modulate_add", "texenv", "GL_REPLACE, GL_MODULATE, GL_ADD, GL_ADD_SIGNED",
        "D3D7 texture stages SELECTARG/COMBINE", "functional", "test_combiner_replace_modulate_add",
        "General-combiner equations evaluated from the encoded RC registers.",
        ("RC_IN_RGB", "RC_IN_ALPHA", "RC_OUT_RGB", "RC_OUT_ALPHA"),
    ),
    Capability(
        "texenv.interpolate_subtract_dot3", "texenv", "GL_INTERPOLATE, GL_SUBTRACT, GL_DOT3_RGB/RGBA",
        "D3D7 LERP, SUBTRACT, DOT3 texture stages", "functional",
        "test_combiner_interpolate_subtract_dot3",
        "Negative/half-bias input mappings, mux sum, per-channel scale and dot product.",
        ("RC_IN_RGB", "RC_IN_ALPHA", "RC_OUT_RGB", "RC_OUT_ALPHA"),
    ),
    Capability(
        "texenv.two_stage", "texenv", "multitexture units 0 and 1", "D3D7 texture stages 0 and 1",
        "functional", "test_two_texture_stage_chain",
        "SPARE0 from stage 0 is consumed by stage 1; texturing requires two hardware units.",
        ("RC_IN_RGB", "RC_OUT_RGB", "RC_FINAL0", "RC_FINAL1", "TEX_ENABLE"),
    ),
    Capability(
        "texenv.final", "texenv", "final fragment colour, fog and secondary colour",
        "D3D7 final texture blend / specular add", "functional", "test_final_combiner",
        "A*B+(1-A)*C+D formula, E*F product, G alpha and clamping.",
        ("RC_FINAL0", "RC_FINAL1"),
    ),
    Capability(
        "texenv.crossbar", "texenv", "GL_ARB_texture_env_crossbar", "D3D7 stage input selection",
        "register", "test_combiner_crossbar_settings",
        "All variable sources and alpha/RGB input maps can be named across both units.",
        ("RC_IN_ALPHA", "RC_IN_RGB", "RC_COLOR"),
    ),
    Capability(
        "raster.alpha_test", "raster", "GL_ALPHA_TEST / glAlphaFunc", "D3D7 ALPHATESTENABLE/ALPHAFUNC/ALPHAREF",
        "functional", "test_alpha_comparison",
        "All eight compare functions evaluated on 8-bit alpha/reference.",
        ("ALPHA_FUNC_ENABLE", "ALPHA_FUNC_FUNC", "ALPHA_FUNC_REF"),
    ),
    Capability(
        "raster.depth", "raster", "glDepthTest/glDepthFunc/glDepthMask", "D3D7 ZENABLE/ZFUNC/ZWRITEENABLE",
        "functional", "test_depth_and_write_mask",
        "All eight comparison functions and write suppression on a failed test.",
        ("DEPTH_TEST_ENABLE", "DEPTH_FUNC", "DEPTH_WRITE_ENABLE", "DEPTH_RANGE_NEAR", "DEPTH_RANGE_FAR"),
    ),
    Capability(
        "raster.stencil", "raster", "glStencilFunc/glStencilOp/glStencilMask", "D3D7 stencil render states",
        "functional", "test_stencil_operations",
        "Eight stencil ops, saturation/wrap variants, compare mask, ref and write mask.",
        ("STENCIL_ENABLE", "STENCIL_FUNC_FUNC", "STENCIL_FUNC_REF", "STENCIL_FUNC_MASK",
         "STENCIL_MASK", "STENCIL_OP_FAIL", "STENCIL_OP_ZFAIL", "STENCIL_OP_ZPASS"),
    ),
    Capability(
        "raster.blend", "raster", "glBlendFunc/glBlendEquation/glBlendColor", "D3D7 alpha blend render states",
        "functional", "test_blend_factors_and_equations",
        "All 15 factors, five equations, constant colour and clamping in a scalar RGBA oracle.",
        ("BLEND_FUNC_ENABLE", "BLEND_FACTOR_SRC", "BLEND_FACTOR_DST", "BLEND_COLOR", "BLEND_EQUATION"),
    ),
    Capability(
        "raster.logic_op", "raster", "glLogicOp + glColorMask", "D3D7 color logic op / COLORWRITEENABLE",
        "functional", "test_logic_ops_and_color_mask",
        "Sixteen 8-bit logic ops and the packed A/R/G/B colour-mask enables.",
        ("COLOR_LOGIC_OP_ENABLE", "COLOR_LOGIC_OP_OP", "COLOR_MASK"),
    ),
    Capability(
        "raster.cull", "raster", "glCullFace/glFrontFace", "D3D7 CULLMODE",
        "functional", "test_cull_and_front_face",
        "Winding classification and all three cull-face selections.",
        ("CULL_FACE_ENABLE", "CULL_FACE", "FRONT_FACE"),
    ),
    Capability(
        "raster.polygon", "raster", "glPolygonMode/glPolygonOffset/line+point state",
        "D3D7 fill mode, z-bias and line/point state", "register", "test_polygon_modes_and_offsets",
        "Front/back polygon point/line/fill, offset enables and factor/units, smooth flags, widths/size, shade model.",
        ("POLYGON_MODE_FRONT", "POLYGON_MODE_BACK", "POLYGON_OFFSET_POINT_ENABLE",
         "POLYGON_OFFSET_LINE_ENABLE", "POLYGON_OFFSET_FILL_ENABLE", "POLYGON_OFFSET_FACTOR",
         "POLYGON_OFFSET_UNITS", "LINE_WIDTH", "POINT_SIZE", "POINT_PARAMETERS_ENABLE",
         "LINE_SMOOTH_ENABLE", "POLYGON_SMOOTH_ENABLE", "SHADE_MODEL"),
    ),
    Capability(
        "raster.dither", "raster", "GL_DITHER", "D3D7 DITHERENABLE",
        "register", "test_dither_shade_programming",
        "Enable bit and shade model; exact ordered-dither matrix is deferred.",
        ("DITHER_ENABLE", "SHADE_MODEL"),
    ),
    Capability(
        "fog.equation", "fog", "GL_LINEAR/EXP/EXP2 fog", "D3D7 FOGTABLEMODE/vertex fog",
        "deferred", "test_deferred_features_are_explicit",
        "Exact NV15 fog interpolation/exponent approximation has not been proven from these sources.",
        ("FOG_COEFF",),
    ),
    Capability(
        "surface.swizzle_tiling", "surface", "mipmap/cube texture layout", "D3D7 texture pitch / swizzle",
        "deferred", "test_deferred_features_are_explicit",
        "PGRAPH surface tiling, texture swizzle and mip-tree addressing are not fully specified here.",
        ("TEX_FORMAT", "RT_FORMAT"),
    ),
    Capability(
        "aa.fsaa", "raster", "FSAA / multisample", "D3D7 multisampling",
        "deferred", "test_deferred_features_are_explicit",
        "No NV15 AA setup method set was identified in the examined 6.50 sources.",
        (),
    ),
)


def capabilities_for(status: str | None = None, area: str | None = None) -> tuple[Capability, ...]:
    return tuple(
        item
        for item in FEATURES
        if (status is None or item.status == status) and (area is None or item.area == area)
    )


def start_stream(api: str, handle: int = OBJECT_HANDLE) -> PushBuilder:
    """Create a minimal synthetic capture for OpenGL or Direct3D."""

    if api in ("GL", "opengl", "OpenGL"):
        subchannel = GL_SUBCHANNEL
    elif api in ("D3D", "D3D7", "d3d7", "Direct3D7"):
        subchannel = D3D_SUBCHANNEL
    else:
        raise ValueError(f"unknown API selector {api!r}")
    return PushBuilder().bind(subchannel, handle)


def subchannel_for(api: str) -> int:
    if api in ("GL", "opengl", "OpenGL"):
        return GL_SUBCHANNEL
    if api in ("D3D", "D3D7", "d3d7", "Direct3D7"):
        return D3D_SUBCHANNEL
    raise ValueError(f"unknown API selector {api!r}")


def bind_objects(handle: int = OBJECT_HANDLE) -> dict[int, Nv15Class]:
    return {handle: Nv15Class.NV11_3D}


def feature_report_lines() -> Iterable[str]:
    for item in FEATURES:
        yield (
            f"{item.key:34} {item.area:8} {item.status:10} "
            f"GL={item.opengl}; D3D={item.direct3d}; test={item.test}"
        )
