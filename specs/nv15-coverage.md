# NV15 — матрица покрытия OpenGL / Direct3D

Документ сгенерирован из `tools/nv15_harness/scenarios.py`; не редактируйте таблицу вручную без изменения `FEATURES`.

Статусы: **functional** — исполняемая проверка механизма/уравнения в `tests/test_nv15.py`; **register** — проверены адреса, поля и round-trip упаковки, но не точная пиксельная арифметика; **deferred** — явно не покрыто. «GL» и «D3D» здесь означают путь API/семантику, а не заявление о прохождении на реальном GeForce2.

- functional: 16
- register: 17
- deferred: 3

Всего записей: 36. Машиночитаемая база: [`nv15-3d-registry.json`](nv15-3d-registry.json). Спецификация: [`nv15.md`](nv15.md).

| Ключ | Область | Статус | OpenGL | Direct3D | Проверка | Тест |
|---|---|---|---|---|---|---|
| `bus.push_stream` | bus | functional | Mesa libdrm_nouveau pushbuffer | nvdd32.dll PGRAPH pushbuffer | NV04-format incrementing and non-incrementing packets, count and reserved bits. | `test_push_header_format` |
| `bus.object_binding` | bus | functional | NV11_3D, dynamic subchannels | nvdd32 snippets use subchannels 0/1/3/6 | Method 0 binds a handle; only the 0x96 class is decoded as NV15 3D. | `test_subchannel_bind_and_class_gate` |
| `bus.nv17_rejection` | bus | functional | NV15 has no NV17 methods | not exposed by nvdd32 for NV15 | NV17-only hier-Z, zclear and color-mask-enable methods are rejected for NV15. | `test_nv17_only_methods_rejected` |
| `surface.setup` | surface | register | glDraw/glClear target setup | D3D7 render target / depth surface | Color/depth formats, pitch, offsets, render-target rectangle and viewport transform. | `test_surface_and_viewport_programming` |
| `surface.clip` | surface | register | glViewport/glScissor | D3D7 viewport and scissor rectangle | Per-viewport clip envelopes (8 slots) and viewport origin/size. | `test_surface_and_viewport_programming` |
| `surface.flip` | surface | register | wglSwapBuffers | IDirectDrawSurface7::Flip | NV11-era flip method window; actual vblank scheduling is not modelled. | `test_flip_methods_and_offsets` |
| `vertex.immediate` | vertex | register | glBegin/glEnd immediate attributes | D3D7 FVF transformed vertices | Inline position, color, color1, texture coordinates, normal, fog and weight methods. | `test_vertex_submission_modes` |
| `vertex.format` | vertex | register | glVertexPointer/glColorPointer/etc. | D3D7 FVF vertex streams | Eight attribute slots: type, component count, stride and homogeneous position. | `test_vertex_buffer_format` |
| `vertex.batch` | vertex | register | glDrawArrays/glDrawElements | D3D7 DrawIndexedPrimitive | Immediate, 16/32-bit indexed and batched FIFO submission paths. | `test_batching_and_indices` |
| `vertex.topology` | vertex | register | GL point/line/triangle/quad/polygon primitives | D3D7 point/line/triangle strip/fan lists | All ten primitive enum values admitted by the NV15 begin/end methods. | `test_primitive_types_encoding` |
| `tnl.matrices` | tnl | register | GL modelview/projection/texture matrices | D3D7 world/view/proj matrices | Two modelview matrices with inverse matrices, projection, texture matrices, viewport translate. | `test_matrix_and_texgen_programming` |
| `tnl.lighting` | tnl | register | GL_LIGHT0..7 / material state | D3D7 lighting and material render states | Eight light slots, ambient/diffuse/specular, spot cutoff array, attenuation, local viewer and color material. | `test_lighting_and_material_programming` |
| `fog.programming` | fog | register | GL_FOG / GL_EXT_fog_coord | D3D7 vertex fog render states | Fog source, mode, color and three coefficients; exact hardware fog approximation is deferred. | `test_fog_programming` |
| `texture.objects` | texture | register | glBindTexture/glTexImage2D | D3D7 texture surfaces/stages | Two texture units: offset, format word, enable, rectangle pitch/size, filter and palette offset. | `test_texture_object_programming` |
| `texture.formats` | texture | functional | GL_RGBA8/RGB565/RGBA4444/RGB5A1/L8/I8/INDEX8 | D3D7 texture format surface | Uncompressed texel decoding for the Mesa NV10 format set and rectangle variants. | `test_texture_formats` |
| `texture.s3tc` | texture | functional | GL_EXT_texture_compression_s3tc / GL_S3_s3tc | D3D7 DXT1/3/5 texture format | DXT1, DXT3 and DXT5 block decode; memory layout/tiling is not part of this check. | `test_s3tc_decode` |
| `texture.wrap` | texture | functional | GL_REPEAT/MIRRORED_REPEAT/CLAMP* | D3D7 ADDRESSU/V and WRAP0 | Wrap modes 1..5; border fetch returns None. | `test_texture_wrap_modes` |
| `texture.mipmap_filter` | texture | register | min/mag filter, mipmap, LOD bias, anisotropy | D3D7 texture stage filter states | All Mesa min/mag filter enumerants, anisotropy field, LOD bias and min/max LOD. | `test_texture_format_filter_fields` |
| `texture.cube_rect` | texture | register | texture rectangle + cube-map format bit | D3D7 cube maps / rectangle textures | CUBE_MAP and NPOT/rectangle format selection are encoded, not sampled bit-exactly. | `test_texture_cube_rectangle_bits` |
| `texgen` | texture | register | GL_EYE/OBJECT_LINEAR, SPHERE/NORMAL/REFLECTION map | D3D7 texture coordinate generation | Two texture-coordinate units, four coordinates each, mode and A/B/C/D coefficients. | `test_matrix_and_texgen_programming` |
| `texenv.replace_modulate_add` | texenv | functional | GL_REPLACE, GL_MODULATE, GL_ADD, GL_ADD_SIGNED | D3D7 texture stages SELECTARG/COMBINE | General-combiner equations evaluated from the encoded RC registers. | `test_combiner_replace_modulate_add` |
| `texenv.interpolate_subtract_dot3` | texenv | functional | GL_INTERPOLATE, GL_SUBTRACT, GL_DOT3_RGB/RGBA | D3D7 LERP, SUBTRACT, DOT3 texture stages | Negative/half-bias input mappings, mux sum, per-channel scale and dot product. | `test_combiner_interpolate_subtract_dot3` |
| `texenv.two_stage` | texenv | functional | multitexture units 0 and 1 | D3D7 texture stages 0 and 1 | SPARE0 from stage 0 is consumed by stage 1; texturing requires two hardware units. | `test_two_texture_stage_chain` |
| `texenv.final` | texenv | functional | final fragment colour, fog and secondary colour | D3D7 final texture blend / specular add | A*B+(1-A)*C+D formula, E*F product, G alpha and clamping. | `test_final_combiner` |
| `texenv.crossbar` | texenv | register | GL_ARB_texture_env_crossbar | D3D7 stage input selection | All variable sources and alpha/RGB input maps can be named across both units. | `test_combiner_crossbar_settings` |
| `raster.alpha_test` | raster | functional | GL_ALPHA_TEST / glAlphaFunc | D3D7 ALPHATESTENABLE/ALPHAFUNC/ALPHAREF | All eight compare functions evaluated on 8-bit alpha/reference. | `test_alpha_comparison` |
| `raster.depth` | raster | functional | glDepthTest/glDepthFunc/glDepthMask | D3D7 ZENABLE/ZFUNC/ZWRITEENABLE | All eight comparison functions and write suppression on a failed test. | `test_depth_and_write_mask` |
| `raster.stencil` | raster | functional | glStencilFunc/glStencilOp/glStencilMask | D3D7 stencil render states | Eight stencil ops, saturation/wrap variants, compare mask, ref and write mask. | `test_stencil_operations` |
| `raster.blend` | raster | functional | glBlendFunc/glBlendEquation/glBlendColor | D3D7 alpha blend render states | All 15 factors, five equations, constant colour and clamping in a scalar RGBA oracle. | `test_blend_factors_and_equations` |
| `raster.logic_op` | raster | functional | glLogicOp + glColorMask | D3D7 color logic op / COLORWRITEENABLE | Sixteen 8-bit logic ops and the packed A/R/G/B colour-mask enables. | `test_logic_ops_and_color_mask` |
| `raster.cull` | raster | functional | glCullFace/glFrontFace | D3D7 CULLMODE | Winding classification and all three cull-face selections. | `test_cull_and_front_face` |
| `raster.polygon` | raster | register | glPolygonMode/glPolygonOffset/line+point state | D3D7 fill mode, z-bias and line/point state | Front/back polygon point/line/fill, offset enables and factor/units, smooth flags, widths/size, shade model. | `test_polygon_modes_and_offsets` |
| `raster.dither` | raster | register | GL_DITHER | D3D7 DITHERENABLE | Enable bit and shade model; exact ordered-dither matrix is deferred. | `test_dither_shade_programming` |
| `fog.equation` | fog | deferred | GL_LINEAR/EXP/EXP2 fog | D3D7 FOGTABLEMODE/vertex fog | Exact NV15 fog interpolation/exponent approximation has not been proven from these sources. | `test_deferred_features_are_explicit` |
| `surface.swizzle_tiling` | surface | deferred | mipmap/cube texture layout | D3D7 texture pitch / swizzle | PGRAPH surface tiling, texture swizzle and mip-tree addressing are not fully specified here. | `test_deferred_features_are_explicit` |
| `aa.fsaa` | raster | deferred | FSAA / multisample | D3D7 multisampling | No NV15 AA setup method set was identified in the examined 6.50 sources. | `test_deferred_features_are_explicit` |

## Регистры, упомянутые в строках матрицы

- `bus.push_stream`: `RT_HORIZ`, `VTXBUF_BATCH`
- `surface.setup`: `RT_HORIZ`, `RT_VERT`, `RT_FORMAT`, `RT_PITCH`, `COLOR_OFFSET`, `ZETA_OFFSET`, `VIEWPORT_TRANSLATE_X`
- `surface.clip`: `VIEWPORT_CLIP_HORIZ`, `VIEWPORT_CLIP_VERT`, `VIEWPORT_CLIP_MODE`
- `surface.flip`: `FLIP_SET_READ`, `FLIP_SET_WRITE`, `FLIP_MAX`, `FLIP_INCR_WRITE`, `FLIP_WAIT`
- `vertex.immediate`: `VERTEX_POS_4F_X`, `VERTEX_COL_4F_R`, `VERTEX_TX0_4F_S`, `VERTEX_TX1_4F_S`, `VERTEX_NOR_3F_X`, `VERTEX_FOG_1F`, `VERTEX_BEGIN_END`
- `vertex.format`: `VTXBUF_OFFSET`, `VTXBUF_FMT`, `VTXBUF_VALIDATE`
- `vertex.batch`: `VTXBUF_ELEMENT_U16`, `VTXBUF_ELEMENT_U32`, `VTXBUF_BATCH`, `VTXBUF_BEGIN_END`
- `vertex.topology`: `VTXBUF_BEGIN_END`
- `tnl.matrices`: `MODELVIEW_MATRIX`, `INVERSE_MODELVIEW_MATRIX`, `PROJECTION_MATRIX`, `VIEW_MATRIX_ENABLE`, `TEX_MATRIX`, `TEX_MATRIX_ENABLE`
- `tnl.lighting`: `ENABLED_LIGHTS`, `LIGHT_MODEL`, `COLOR_MATERIAL`, `MATERIAL_FACTOR_R`, `LIGHT_AMBIENT_R`, `LIGHT_DIFFUSE_R`, `LIGHT_SPECULAR_R`, `LIGHT_POSITION_X`, `LIGHT_ATTENUATION_CONSTANT`, `LIGHT_SPOT_CUTOFF`, `MATERIAL_SHININESS`
- `fog.programming`: `FOG_MODE`, `FOG_COORD`, `FOG_ENABLE`, `FOG_COLOR`, `FOG_COEFF`
- `texture.objects`: `TEX_OFFSET`, `TEX_FORMAT`, `TEX_ENABLE`, `TEX_NPOT_PITCH`, `TEX_NPOT_SIZE`, `TEX_FILTER`, `TEX_PALETTE_OFFSET`
- `texture.formats`: `TEX_FORMAT`
- `texture.s3tc`: `TEX_FORMAT`
- `texture.wrap`: `TEX_FORMAT`
- `texture.mipmap_filter`: `TEX_FILTER`, `TEX_ENABLE`
- `texture.cube_rect`: `TEX_FORMAT`, `TEX_NPOT_PITCH`, `TEX_NPOT_SIZE`
- `texgen`: `TEX_GEN_MODE`, `TEX_GEN_COEFF_A`, `TEX_GEN_COEFF_B`, `TEX_GEN_COEFF_C`, `TEX_GEN_COEFF_D`
- `texenv.replace_modulate_add`: `RC_IN_RGB`, `RC_IN_ALPHA`, `RC_OUT_RGB`, `RC_OUT_ALPHA`
- `texenv.interpolate_subtract_dot3`: `RC_IN_RGB`, `RC_IN_ALPHA`, `RC_OUT_RGB`, `RC_OUT_ALPHA`
- `texenv.two_stage`: `RC_IN_RGB`, `RC_OUT_RGB`, `RC_FINAL0`, `RC_FINAL1`, `TEX_ENABLE`
- `texenv.final`: `RC_FINAL0`, `RC_FINAL1`
- `texenv.crossbar`: `RC_IN_ALPHA`, `RC_IN_RGB`, `RC_COLOR`
- `raster.alpha_test`: `ALPHA_FUNC_ENABLE`, `ALPHA_FUNC_FUNC`, `ALPHA_FUNC_REF`
- `raster.depth`: `DEPTH_TEST_ENABLE`, `DEPTH_FUNC`, `DEPTH_WRITE_ENABLE`, `DEPTH_RANGE_NEAR`, `DEPTH_RANGE_FAR`
- `raster.stencil`: `STENCIL_ENABLE`, `STENCIL_FUNC_FUNC`, `STENCIL_FUNC_REF`, `STENCIL_FUNC_MASK`, `STENCIL_MASK`, `STENCIL_OP_FAIL`, `STENCIL_OP_ZFAIL`, `STENCIL_OP_ZPASS`
- `raster.blend`: `BLEND_FUNC_ENABLE`, `BLEND_FACTOR_SRC`, `BLEND_FACTOR_DST`, `BLEND_COLOR`, `BLEND_EQUATION`
- `raster.logic_op`: `COLOR_LOGIC_OP_ENABLE`, `COLOR_LOGIC_OP_OP`, `COLOR_MASK`
- `raster.cull`: `CULL_FACE_ENABLE`, `CULL_FACE`, `FRONT_FACE`
- `raster.polygon`: `POLYGON_MODE_FRONT`, `POLYGON_MODE_BACK`, `POLYGON_OFFSET_POINT_ENABLE`, `POLYGON_OFFSET_LINE_ENABLE`, `POLYGON_OFFSET_FILL_ENABLE`, `POLYGON_OFFSET_FACTOR`, `POLYGON_OFFSET_UNITS`, `LINE_WIDTH`, `POINT_SIZE`, `POINT_PARAMETERS_ENABLE`, `LINE_SMOOTH_ENABLE`, `POLYGON_SMOOTH_ENABLE`, `SHADE_MODEL`
- `raster.dither`: `DITHER_ENABLE`, `SHADE_MODEL`
- `fog.equation`: `FOG_COEFF`
- `surface.swizzle_tiling`: `TEX_FORMAT`, `RT_FORMAT`

## Команда проверки

```powershell
python -B tests/test_nv15.py
python -B -m tools.nv15_harness verify
python -B -m tools.nv15_harness report
```

## Аппаратная реализация oldbox

Матрица выше относится к исполняемому Python-оракулу регистровых механизмов.
Первый модуль устройства NV15 для AGP, его C++-тесты и скриншоты описаны в
[`nv15.md`](nv15.md#11-реализация-nv15-в-oldbox-редакция-1). Демо:
[`nv15-demo.png`](../docs/screens/nv15-demo.png). Загрузка Windows 95 с
NV15: [`nv15-win95-boot.png`](../docs/screens/nv15-win95-boot.png).
