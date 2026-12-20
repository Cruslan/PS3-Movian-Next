/*
 *  Copyright (C) 2007-2015 Lonelycoder AB
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *  This program is also available under a commercial proprietary license.
 *  For more information, contact andreas@lonelycoder.com
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/**
 * PSL1GHT v2 RSX Subsystem Headers:
 * Supplies hardware command buffer interfaces, NV40/G70 GCM register controls,
 * and offline-compiled shader introspection bindings.
 */
#include <rsx/gcm_sys.h>
#include <rsx/rsx.h>
#include <rsx/rsx_program.h>
#include <rsx/commands.h>
#include <rsx/nv40.h>

#include "glw.h"
#include "glw_renderer.h"
#include "fileaccess/fileaccess.h"

#define RSX_TRACE(fmt...) // TRACE(TRACE_DEBUG, "RSX", fmt)

extern s32 rsxContextCallback(gcmContextData *context, u32 count);


/**
 * 4x4 Identity matrix in row-major layout for eyespace rendering passes
 */
static float identitymtx[16] = {
  1.0f, 0.0f, 0.0f, 0.0f,
  0.0f, 1.0f, 0.0f, 0.0f,
  0.0f, 0.0f, 1.0f, 0.0f,
  0.0f, 0.0f, 0.0f, 1.0f
};

/**
 * @brief Helper to resolve vertex program constant register index by uniform name.
 *
 * Searches the compiled vertex program constant table for a matching identifier
 * and retrieves the hardware constant register index.
 *
 * @param vp Pointer to the compiled vertex program structure.
 * @param name Null-terminated uniform identifier string.
 * @return int Hardware constant index on success, or -1 if unresolved.
 *
 * @complexity Time: O(K) where K is number of uniforms in shader. Space: O(1).
 */
static int
vp_get_vector_const(const rsxVertexProgram *vp, const char *name)
{
  rsxProgramConst *c = rsxVertexProgramGetConst(vp, name);
  return c != NULL ? (int)c->index : -1;
}

/**
 * @brief Helper to resolve vertex program attribute register index by attribute identifier.
 *
 * PSL1GHT v2 declares rsxVertexProgramGetAttribIndex in <rsx/rsx_program.h>
 * but omits the symbol implementation in librsx.a. This helper interrogates the
 * rsxProgramAttrib structure directly via rsxVertexProgramGetAttrib.
 *
 * @param vp Pointer to the compiled vertex program structure.
 * @param name Null-terminated attribute identifier string (e.g. "a_position").
 * @return s32 Hardware attribute index on success, or -1 if unresolved.
 *
 * @complexity Time: O(A) where A is number of attributes in shader. Space: O(1).
 */
static s32
glw_rsx_vp_get_attrib_index(const rsxVertexProgram *vp, const char *name)
{
  rsxProgramAttrib *attrib = rsxVertexProgramGetAttrib(vp, name);
  return attrib != NULL ? (s32)attrib->index : -1;
}

/**
 * @brief Helper to resolve fragment program attribute register index by identifier.
 *
 * PSL1GHT v2 declares rsxFragmentProgramGetAttribIndex in <rsx/rsx_program.h>
 * but omits the symbol implementation in librsx.a. This helper interrogates the
 * rsxProgramAttrib structure directly via rsxFragmentProgramGetAttrib.
 *
 * @param fp Pointer to the compiled fragment program structure.
 * @param name Null-terminated attribute identifier string (e.g. "u_t0").
 * @return s32 Hardware sampler/attribute index on success, or -1 if unresolved.
 *
 * @complexity Time: O(A) where A is number of attributes in shader. Space: O(1).
 */
static s32
glw_rsx_fp_get_attrib_index(const rsxFragmentProgram *fp, const char *name)
{
  rsxProgramAttrib *attrib = rsxFragmentProgramGetAttrib(fp, name);
  return attrib != NULL ? (s32)attrib->index : -1;
}

/**
 * ============================================================================
 * Legacy PSL1GHT v1 (libreality) Shader Binary Specification
 * ============================================================================
 * Precompiled shaders bundled under res/shaders/rsx/ were authored using vintage
 * 2011-era libreality compiler pipelines (cgc -> cgcomp).
 *
 * In libreality v1:
 * - Attribute records are 8 bytes: { uint32_t name_off; uint32_t index; }
 *   (PSL1GHT v2 expects 12 bytes: { uint32_t name_off; uint32_t index; uint8_t type; uint8_t _pad0[3]; })
 * - The v1 vertex program header stores num_attrib (u16) at byte offset 0x02,
 *   attrib_off (u32) at 0x04, num_const (u32) at 0x08, and const_off (u32) at 0x14.
 *   (PSL1GHT v2 stores _pad0 at 0x02, num_attr at 0x06, num_const at 0x08, attr_off at 0x0c, const_off at 0x10)
 * - The v1 fragment program header stores num_attrib (u16) at 0x02, attrib_off (u32) at 0x04,
 *   num_regs (u32) at 0x08, num_const (u32) at 0x10, const_off (u32) at 0x14, and num_insn (u16) at 0x18.
 *   (PSL1GHT v2 stores _pad0 at 0x02, num_attr at 0x06, attr_off at 0x0c, and const_off at 0x10)
 *
 * Passing raw v1 shader payloads directly to PSL1GHT v2's introspection routines
 * causes out-of-bounds pointer dereferences, resulting in unmapped memory faults
 * (e.g. strcasecmp segfaulting on unmapped memory at 0x8661a70c).
 * The helpers below transparently detect v1 binaries and reconstruct valid
 * PSL1GHT v2 rsxVertexProgram and rsxFragmentProgram structures in heap memory.
 */

/**
 * @brief Legacy PSL1GHT v1 (libreality) Vertex Program binary header.
 *
 * In 2011-era libreality binary vertex shader files (*.vp), the 32-bit field order
 * following attrib_off (0x04) is:
 * - 0x08: input_mask (bitmask of active input attributes, e.g. 0x07 for 3 attributes)
 * - 0x0c: output_mask (bitmask of output interpolators, e.g. 0x0003c000)
 * - 0x10: num_const (number of uniform constants, e.g. 9 for v1.vp, 6 for yuv2rgb_v.vp)
 * - 0x14: const_off (byte offset to constant descriptors, e.g. 0x38)
 * - 0x18: num_insn (number of 16-byte instructions, e.g. 14)
 * - 0x1c: ucode_off (byte offset to microcode, e.g. 0x180)
 *
 * An earlier inversion placed num_const at 0x08 and input_mask at 0x10, causing
 * num_const to be read as 7 instead of 9, which truncated constants 7 and 8 (the 3D
 * projection matrix) during modernization.
 */
typedef struct reality_vertex_program {
  uint16_t magic;        /**< Magic header signature (0x5650 == 'VP') (0x00) */
  uint16_t num_attrib;   /**< Number of input vertex attributes (0x02) */
  uint32_t attrib_off;   /**< Byte offset to attribute record table (0x04) */
  uint32_t input_mask;   /**< Bitmask of active vertex attribute slots (0x08) */
  uint32_t output_mask;  /**< Bitmask of interpolator output slots (0x0c) */
  uint32_t num_const;    /**< Number of uniform constant descriptors (0x10) */
  uint32_t const_off;    /**< Byte offset to uniform constant record table (0x14) */
  uint32_t num_insn;     /**< Number of 16-byte NV40 microcode instructions (0x18) */
  uint32_t ucode_off;    /**< Byte offset to hardware microcode instruction stream (0x1c) */
} realityVertexProgram;

/**
 * @brief Legacy PSL1GHT v1 (libreality) Fragment Program binary header.
 */
typedef struct reality_fragment_program {
  uint16_t magic;        /**< Magic header signature (0x4650 == 'FP') */
  uint16_t num_attrib;   /**< Number of attribute/sampler records */
  uint32_t attrib_off;   /**< Byte offset to attribute record table */
  uint32_t num_regs;     /**< Number of temporary vector registers utilized */
  uint32_t pad0;         /**< Reserved padding field */
  uint32_t num_const;    /**< Number of uniform parameter records */
  uint32_t const_off;    /**< Byte offset to uniform constant record table */
  uint16_t num_insn;     /**< Number of 16-byte fragment microcode instructions */
  uint16_t pad1;         /**< Alignment padding word */
  uint32_t ucode_off;    /**< Byte offset to hardware microcode stream */
} realityFragmentProgram;

/**
 * @brief Legacy PSL1GHT v1 8-byte Attribute Record.
 */
typedef struct reality_program_attrib {
  uint32_t name_off;     /**< Offset to null-terminated identifier string */
  uint32_t index;        /**< Hardware attribute register or sampler unit index */
} realityProgramAttrib;

/**
 * Legacy PSL1GHT v2 (cgcomp) binary headers and parameter records.
 * Movian's bundled res/shaders/rsx/ .vp/.fp files use this big-endian layout.
 * PSL1GHT nightly-2026-12-20 replaced it with rsxShaderProgram ("RSXS").
 */
#define LEGACY_PARAM_FLOAT    5
#define LEGACY_PARAM_FLOAT4   9
#define LEGACY_PARAM_FLOAT4x4 11
#define LEGACY_PARAM_SAMPLER2D 15

typedef struct legacy_v2_vp {
  uint16_t magic;       /* 0x5650 */
  uint16_t _pad0;       /* 0 */
  uint16_t num_regs;
  uint16_t num_attr;
  uint16_t num_const;
  uint16_t num_insn;
  uint32_t attr_off;
  uint32_t const_off;
  uint32_t ucode_off;
  uint32_t input_mask;
  uint32_t output_mask;
  uint32_t const_start;
  uint32_t insn_start;
} legacyV2VP;

typedef struct legacy_v2_fp {
  uint16_t magic;       /* 0x4650 */
  uint16_t _pad0;       /* 0 */
  uint16_t num_regs;
  uint16_t num_attr;
  uint16_t num_const;
  uint16_t num_insn;
  uint32_t attr_off;
  uint32_t const_off;
  uint32_t ucode_off;
  uint32_t fp_control;
  uint16_t texcoords;
  uint16_t texcoord2D;
  uint16_t texcoord3D;
  uint16_t _pad1;
} legacyV2FP;

typedef struct legacy_v2_attrib {
  uint32_t name_off;
  uint32_t index;
  uint8_t  type;
  uint8_t  _pad0[3];
} legacyV2Attrib;

typedef struct legacy_v2_const {
  uint32_t name_off;
  uint32_t index;
  uint8_t  type;
  uint8_t  is_internal;
  uint8_t  count;
  uint8_t  _pad0;
  float    values[4];
} legacyV2Const;

/* Small dynamic string table helper for assembling rsxShaderProgram containers. */
typedef struct rsx_strtab {
  char   *data;
  size_t  len;
  size_t  cap;
} rsx_strtab_t;

static int
rsx_strtab_init(rsx_strtab_t *st)
{
  st->cap = 256;
  st->data = malloc(st->cap);
  if(st->data == NULL)
    return -1;
  st->data[0] = '\0'; /* offset 0 is always the empty string */
  st->len = 1;
  return 0;
}

static void
rsx_strtab_free(rsx_strtab_t *st)
{
  free(st->data);
  st->data = NULL;
  st->len = 0;
  st->cap = 0;
}

static uint32_t
rsx_strtab_add(rsx_strtab_t *st, const char *s)
{
  if(s == NULL || s[0] == '\0')
    return 0;

  size_t slen = strlen(s) + 1;
  if(st->len + slen > st->cap) {
    size_t ncap = st->cap * 2;
    while(ncap < st->len + slen)
      ncap *= 2;
    char *ndata = realloc(st->data, ncap);
    if(ndata == NULL)
      return 0;
    st->data = ndata;
    st->cap = ncap;
  }

  uint32_t off = (uint32_t)st->len;
  memcpy(st->data + st->len, s, slen);
  st->len += slen;
  return off;
}

static inline const char *
safe_str_at(const char *base, size_t size, uint32_t off)
{
  if(off == 0 || off >= size)
    return "";
  if(memchr(base + off, '\0', size - off) == NULL)
    return "";
  return base + off;
}

static inline uint32_t
align_up(uint32_t v, uint32_t align)
{
  return (v + align - 1u) & ~(align - 1u);
}

/**
 * @brief Converts a vertex program binary (RSXS, cgcomp v2, or libreality v1)
 *        into an rsxShaderProgram container compatible with PSL1GHT 8f7a257+.
 */
static rsxVertexProgram *
rsx_modernize_vp(const void *raw_data, size_t raw_size)
{
  if(raw_data == NULL || raw_size < 4)
    return NULL;

  /* Already in new rsx-cgc / librsxcgc container format ("RSXS") */
  if(raw_size >= sizeof(rsxShaderProgram)) {
    uint32_t magic32 = 0;
    memcpy(&magic32, raw_data, sizeof(magic32));
    if(magic32 == RSX_SHADER_MAGIC) {
      rsxShaderProgram *vp = malloc(raw_size);
      if(vp != NULL)
        memcpy(vp, raw_data, raw_size);
      return vp;
    }
  }

  const uint16_t magic = *(const uint16_t *)raw_data;
  if(magic != 0x5650)
    return NULL;

  const uint16_t off2 = ((const uint16_t *)raw_data)[1];
  const char *src = (const char *)raw_data;

  uint16_t num_regs = 32, num_attr = 0, num_const = 0, num_insn = 0;
  uint32_t attr_off = 0, const_off = 0, ucode_off = 0;
  uint32_t input_mask = 0, output_mask = 0, insn_slot = 0;
  int is_v2 = (off2 == 0);

  if(is_v2) {
    if(raw_size < sizeof(legacyV2VP))
      return NULL;
    const legacyV2VP *ov = (const legacyV2VP *)raw_data;
    num_regs    = ov->num_regs ? ov->num_regs : 1;
    num_attr    = ov->num_attr;
    num_const   = ov->num_const;
    num_insn    = ov->num_insn;
    attr_off    = ov->attr_off;
    const_off   = ov->const_off;
    ucode_off   = ov->ucode_off;
    input_mask  = ov->input_mask;
    output_mask = ov->output_mask;
    insn_slot   = ov->insn_start;
  } else {
    if(raw_size < sizeof(realityVertexProgram))
      return NULL;
    const realityVertexProgram *ov = (const realityVertexProgram *)raw_data;
    num_regs    = 32;
    num_attr    = ov->num_attrib;
    num_const   = (uint16_t)ov->num_const;
    num_insn    = (uint16_t)ov->num_insn;
    attr_off    = ov->attrib_off;
    const_off   = ov->const_off;
    ucode_off   = ov->ucode_off;
    input_mask  = ov->input_mask;
    output_mask = ov->output_mask;
    insn_slot   = 0;
  }

  const uint32_t ucode_len = (uint32_t)num_insn * 16u;
  if(attr_off > raw_size || ucode_off > raw_size || ucode_len > raw_size - ucode_off)
    return NULL;
  if(num_const > 0 && (const_off > raw_size || (size_t)num_const * sizeof(legacyV2Const) > raw_size - const_off))
    return NULL;
  const size_t attr_stride = is_v2 ? sizeof(legacyV2Attrib) : sizeof(realityProgramAttrib);
  if(num_attr > 0 && (size_t)num_attr * attr_stride > raw_size - attr_off)
    return NULL;

  const legacyV2Const *old_consts = (const legacyV2Const *)(src + const_off);

  /* Count uniform parameters vs internal literal constants */
  uint16_t param_count = num_attr;
  uint16_t lit_count = 0;
  for(uint16_t i = 0; i < num_const; i++) {
    if(old_consts[i].is_internal)
      lit_count++;
    else
      param_count++;
  }

  rsx_strtab_t st;
  if(rsx_strtab_init(&st) != 0)
    return NULL;

  rsxShaderParameter *params = param_count ? calloc(param_count, sizeof(*params)) : NULL;
  rsxShaderConstant *lits = lit_count ? calloc(lit_count, sizeof(*lits)) : NULL;
  if((param_count && params == NULL) || (lit_count && lits == NULL)) {
    free(params);
    free(lits);
    rsx_strtab_free(&st);
    return NULL;
  }

  uint16_t pi = 0;
  uint32_t active_input_mask = input_mask;
  for(uint16_t i = 0; i < num_attr; i++) {
    uint32_t name_off = 0, index = 0;
    if(is_v2) {
      const legacyV2Attrib *a = (const legacyV2Attrib *)(src + attr_off + i * sizeof(legacyV2Attrib));
      name_off = a->name_off;
      index = a->index;
    } else {
      const realityProgramAttrib *a = (const realityProgramAttrib *)(src + attr_off + i * sizeof(realityProgramAttrib));
      name_off = a->name_off;
      index = a->index;
    }
    active_input_mask |= (1u << index);
    params[pi].name  = rsx_strtab_add(&st, safe_str_at(src, raw_size, name_off));
    params[pi].index = (uint16_t)index;
    params[pi].type  = RSX_SHADER_TYPE_FLOAT;
    params[pi].rows  = 0;
    params[pi].cols  = 4;
    params[pi].res   = RSX_SHADER_RES_ATTR;
    params[pi].var   = RSX_SHADER_VARYING;
    params[pi].flags = RSX_SHADER_PARAM_REFERENCED;
    params[pi].paramno = -1;
    pi++;
  }

  uint16_t li = 0;
  const char *active_matrix_name = NULL;
  uint32_t active_matrix_rows_left = 0;
  uint32_t active_matrix_row_idx = 0;
  for(uint16_t i = 0; i < num_const; i++) {
    const legacyV2Const *c = &old_consts[i];
    if(c->is_internal) {
      lits[li].index = c->index;
      memcpy(lits[li].value, c->values, sizeof(lits[li].value));
      li++;
      continue;
    }

    char row_buf[128];
    const char *cname = safe_str_at(src, raw_size, c->name_off);
    if(cname[0] == '\0' && active_matrix_name != NULL && active_matrix_rows_left > 0) {
      snprintf(row_buf, sizeof(row_buf), "%s[%u]", active_matrix_name, active_matrix_row_idx++);
      active_matrix_rows_left--;
      cname = row_buf;
    } else if(c->count == 4 || c->type == LEGACY_PARAM_FLOAT4x4) {
      active_matrix_name = cname;
      active_matrix_rows_left = 3; /* legacy v2 lists row 0 on matrix entry, rows 1..3 unnamed */
      active_matrix_row_idx = 1;
    } else {
      active_matrix_name = NULL;
      active_matrix_rows_left = 0;
    }

    params[pi].name  = rsx_strtab_add(&st, cname);
    params[pi].index = (uint16_t)c->index;
    params[pi].type  = RSX_SHADER_TYPE_FLOAT;
    params[pi].rows  = (c->count == 4 || c->type == LEGACY_PARAM_FLOAT4x4) ? 4 : 0;
    params[pi].cols  = 4;
    params[pi].res   = RSX_SHADER_RES_CONST;
    params[pi].var   = RSX_SHADER_UNIFORM;
    params[pi].flags = RSX_SHADER_PARAM_REFERENCED;
    params[pi].paramno = -1;
    pi++;
  }

  /* Assemble rsxShaderProgram container layout:
   * 0x00 header (64B) | 0x40 ucode (16B aligned) | params | constants | strings */
  const uint32_t hdr_size     = sizeof(rsxShaderProgram);
  const uint32_t new_ucode_off = hdr_size;
  const uint32_t params_off   = align_up(new_ucode_off + ucode_len, 4);
  const uint32_t params_bytes = (uint32_t)param_count * sizeof(rsxShaderParameter);
  const uint32_t consts_off   = align_up(params_off + params_bytes, 4);
  const uint32_t consts_bytes = (uint32_t)lit_count * sizeof(rsxShaderConstant);
  const uint32_t strings_off  = consts_off + consts_bytes;
  const uint32_t total_size   = strings_off + (uint32_t)st.len;

  rsxShaderProgram *out = calloc(1, total_size);
  if(out == NULL) {
    free(params);
    free(lits);
    rsx_strtab_free(&st);
    return NULL;
  }

  out->magic          = RSX_SHADER_MAGIC;
  out->version        = RSX_SHADER_VERSION;
  out->profile        = RSX_SHADER_VERTEX;
  out->size           = total_size;
  out->ucode          = new_ucode_off;
  out->ucodeSize      = ucode_len;
  out->parameters     = param_count ? params_off : 0;
  out->parameterCount = param_count;
  out->constants      = lit_count ? consts_off : 0;
  out->constantCount  = lit_count;
  out->strings        = strings_off;

  out->program.vertex.inputMask        = active_input_mask;
  out->program.vertex.outputMask       = output_mask;
  out->program.vertex.userClipMask     = 0;
  out->program.vertex.instructionCount = num_insn;
  out->program.vertex.instructionSlot  = (uint16_t)insn_slot;
  out->program.vertex.registerCount    = (uint8_t)(num_regs >= 1 ? (num_regs > 255 ? 255 : num_regs) : 1);

  char *dst = (char *)out;
  if(ucode_len > 0)
    memcpy(dst + new_ucode_off, src + ucode_off, ucode_len);
  if(params_bytes > 0)
    memcpy(dst + params_off, params, params_bytes);
  if(consts_bytes > 0)
    memcpy(dst + consts_off, lits, consts_bytes);
  memcpy(dst + strings_off, st.data, st.len);

  free(params);
  free(lits);
  rsx_strtab_free(&st);
  return out;
}

/**
 * @brief Converts a fragment program binary (RSXS, cgcomp v2, or libreality v1)
 *        into an rsxShaderProgram container compatible with PSL1GHT 8f7a257+.
 *
 * For legacy v2/v1 shaders, preserves Movian's texCoords2D normalization so
 * "f_tex*" varying interpolators are routed as 2D while non-texture color
 * interpolators (f_col_mul, f_col_off) remain 3D/4D to avoid zeroing Blue.
 * Also expands legacy unnamed matrix row entries into "<name>[0..3]" records
 * so librsx's __rsxGetMatrixRow() patches all 4 rows of u_colormtx cleanly.
 */
static rsxFragmentProgram *
rsx_modernize_fp(const void *raw_data, size_t raw_size)
{
  if(raw_data == NULL || raw_size < 4)
    return NULL;

  /* Already in new rsx-cgc / librsxcgc container format ("RSXS") */
  if(raw_size >= sizeof(rsxShaderProgram)) {
    uint32_t magic32 = 0;
    memcpy(&magic32, raw_data, sizeof(magic32));
    if(magic32 == RSX_SHADER_MAGIC) {
      rsxShaderProgram *fp = malloc(raw_size);
      if(fp != NULL)
        memcpy(fp, raw_data, raw_size);
      return fp;
    }
  }

  const uint16_t magic = *(const uint16_t *)raw_data;
  if(magic != 0x4650)
    return NULL;

  const uint16_t off2 = ((const uint16_t *)raw_data)[1];
  const char *src = (const char *)raw_data;
  int is_v2 = (off2 == 0);

  uint16_t num_regs = 2, num_attr = 0, num_const = 0, num_insn = 0;
  uint32_t attr_off = 0, const_off = 0, ucode_off = 0;

  if(is_v2) {
    if(raw_size < sizeof(legacyV2FP))
      return NULL;
    const legacyV2FP *of = (const legacyV2FP *)raw_data;
    num_regs  = of->num_regs;
    num_attr  = of->num_attr;
    num_const = of->num_const;
    num_insn  = of->num_insn;
    attr_off  = of->attr_off;
    const_off = of->const_off;
    ucode_off = of->ucode_off;
  } else {
    if(raw_size < sizeof(realityFragmentProgram))
      return NULL;
    const realityFragmentProgram *of = (const realityFragmentProgram *)raw_data;
    num_regs  = (uint16_t)of->num_regs;
    num_attr  = of->num_attrib;
    num_const = (uint16_t)of->num_const;
    num_insn  = of->num_insn;
    attr_off  = of->attrib_off;
    const_off = of->const_off;
    ucode_off = of->ucode_off;
  }

  const uint32_t ucode_len = (uint32_t)num_insn * 16u;
  if(attr_off > raw_size || ucode_off > raw_size || ucode_len > raw_size - ucode_off)
    return NULL;
  const size_t attr_stride = is_v2 ? sizeof(legacyV2Attrib) : sizeof(realityProgramAttrib);
  if(num_attr > 0 && (size_t)num_attr * attr_stride > raw_size - attr_off)
    return NULL;
  if(num_const > 0 && (const_off > raw_size || (size_t)num_const * sizeof(legacyV2Const) > raw_size - const_off))
    return NULL;

  const legacyV2Const *old_consts = (const legacyV2Const *)(src + const_off);

  /* Extra matrix header entry is emitted before each 4-row matrix so row[0..3]
   * follow it immediately with names "<name>[0]" .. "<name>[3]". */
  uint16_t extra_matrix_headers = 0;
  uint32_t total_ucode_offs = 0;
  for(uint16_t i = 0; i < num_const; i++) {
    const legacyV2Const *c = &old_consts[i];
    if(c->is_internal)
      continue;
    if(c->count == 4 || c->type == LEGACY_PARAM_FLOAT4x4)
      extra_matrix_headers++;
    if(c->index + 4u <= raw_size) {
      uint32_t ocnt = 0;
      memcpy(&ocnt, src + c->index, sizeof(ocnt));
      if(ocnt <= (raw_size - (c->index + 4u)) / 4u)
        total_ucode_offs += ocnt;
    }
  }

  const uint16_t param_count = (uint16_t)(num_attr + num_const + extra_matrix_headers);

  rsx_strtab_t st;
  if(rsx_strtab_init(&st) != 0)
    return NULL;

  rsxShaderParameter *params = param_count ? calloc(param_count, sizeof(*params)) : NULL;
  uint32_t *ucode_offs_buf = total_ucode_offs ? calloc(total_ucode_offs, sizeof(uint32_t)) : NULL;
  uint32_t *param_off_idx = param_count ? calloc(param_count, sizeof(uint32_t)) : NULL;
  if((param_count && (params == NULL || param_off_idx == NULL)) ||
     (total_ucode_offs && ucode_offs_buf == NULL)) {
    free(params);
    free(ucode_offs_buf);
    free(param_off_idx);
    rsx_strtab_free(&st);
    return NULL;
  }

  uint16_t pi = 0;
  uint16_t active_texcoords = 0xff;
  uint16_t active_texcoord2D = 0;

  for(uint16_t i = 0; i < num_attr; i++) {
    uint32_t name_off = 0, index = 0;
    uint8_t old_type = 0;
    if(is_v2) {
      const legacyV2Attrib *a = (const legacyV2Attrib *)(src + attr_off + i * sizeof(legacyV2Attrib));
      name_off = a->name_off;
      index = a->index;
      old_type = a->type;
    } else {
      const realityProgramAttrib *a = (const realityProgramAttrib *)(src + attr_off + i * sizeof(realityProgramAttrib));
      name_off = a->name_off;
      index = a->index;
    }

    const char *aname = safe_str_at(src, raw_size, name_off);
    int is_sampler = (old_type == LEGACY_PARAM_SAMPLER2D) ||
                     (strncasecmp(aname, "u_t", 3) == 0 && aname[3] >= '0' && aname[3] <= '9');

    params[pi].name    = rsx_strtab_add(&st, aname);
    params[pi].paramno = -1;
    params[pi].flags   = RSX_SHADER_PARAM_REFERENCED;

    if(is_sampler) {
      params[pi].index = (uint16_t)index;
      params[pi].type  = RSX_SHADER_TYPE_SAMPLER2D;
      params[pi].rows  = 0;
      params[pi].cols  = 0;
      params[pi].res   = RSX_SHADER_RES_TEXUNIT;
      params[pi].var   = RSX_SHADER_UNIFORM;
    } else {
      if(strncasecmp(aname, "f_tex", 5) == 0 && index >= 4 && index < 12)
        active_texcoord2D |= (1u << (index - 4));
      params[pi].index = (index >= 4) ? (uint16_t)(index - 4) : (uint16_t)index;
      params[pi].type  = RSX_SHADER_TYPE_FLOAT;
      params[pi].rows  = 0;
      params[pi].cols  = 4;
      params[pi].res   = RSX_SHADER_RES_TEXCOORD;
      params[pi].var   = RSX_SHADER_VARYING;
    }
    pi++;
  }

  uint32_t off_cursor = 0;
  const char *active_matrix_name = NULL;
  uint32_t active_matrix_rows_left = 0;
  uint32_t active_matrix_row_idx = 0;

  for(uint16_t i = 0; i < num_const; i++) {
    const legacyV2Const *c = &old_consts[i];
    if(c->is_internal)
      continue;

    const char *cname = safe_str_at(src, raw_size, c->name_off);
    uint32_t ocnt = 0;
    if(c->index + 4u <= raw_size) {
      memcpy(&ocnt, src + c->index, sizeof(ocnt));
      if(ocnt > (raw_size - (c->index + 4u)) / 4u)
        ocnt = 0;
    }

    int is_matrix = (c->count == 4 || c->type == LEGACY_PARAM_FLOAT4x4 ||
                     (!is_v2 && c->count == 4 && c->type == 4));
    char row_buf[128];

    if(is_matrix) {
      /* Emit matrix parent entry first so __rsxGetMatrixRow() resolves +1..+4 */
      params[pi].name    = rsx_strtab_add(&st, cname);
      params[pi].type    = RSX_SHADER_TYPE_FLOAT;
      params[pi].rows    = 4;
      params[pi].cols    = 4;
      params[pi].res     = RSX_SHADER_RES_NONE;
      params[pi].var     = RSX_SHADER_UNIFORM;
      params[pi].flags   = RSX_SHADER_PARAM_REFERENCED;
      params[pi].paramno = -1;
      pi++;

      active_matrix_name = cname;
      active_matrix_rows_left = 4;
      active_matrix_row_idx = 0;
    }

    const char *entry_name = cname;
    uint8_t cols = 4;
    if(active_matrix_name != NULL && active_matrix_rows_left > 0) {
      snprintf(row_buf, sizeof(row_buf), "%s[%u]", active_matrix_name, active_matrix_row_idx++);
      active_matrix_rows_left--;
      entry_name = row_buf;
      cols = 4;
    } else if(c->type == LEGACY_PARAM_FLOAT || (!is_v2 && c->type == 0 && c->count == 1)) {
      cols = 1;
    }

    params[pi].name             = rsx_strtab_add(&st, entry_name);
    params[pi].ucodeOffsetCount = (uint16_t)ocnt;
    params[pi].type             = RSX_SHADER_TYPE_FLOAT;
    params[pi].rows             = 0;
    params[pi].cols             = cols;
    params[pi].res              = RSX_SHADER_RES_NONE;
    params[pi].var              = RSX_SHADER_UNIFORM;
    params[pi].flags            = RSX_SHADER_PARAM_REFERENCED;
    params[pi].paramno          = -1;

    if(ocnt > 0 && off_cursor + ocnt <= total_ucode_offs) {
      param_off_idx[pi] = off_cursor + 1u; /* 1-based sentinel; 0 means none */
      memcpy(&ucode_offs_buf[off_cursor], src + c->index + 4u, ocnt * sizeof(uint32_t));
      off_cursor += ocnt;
    }
    pi++;
  }

  /* Assemble rsxShaderProgram container layout:
   * 0x00 header (64B) | 0x40 ucode (16B aligned) | params | ucodeOffsets | strings */
  const uint32_t hdr_size     = sizeof(rsxShaderProgram);
  const uint32_t new_ucode_off = hdr_size;
  const uint32_t params_off   = align_up(new_ucode_off + ucode_len, 4);
  const uint32_t params_bytes = (uint32_t)pi * sizeof(rsxShaderParameter);
  const uint32_t offs_off     = align_up(params_off + params_bytes, 4);
  const uint32_t offs_bytes   = off_cursor * sizeof(uint32_t);
  const uint32_t strings_off  = offs_off + offs_bytes;
  const uint32_t total_size   = strings_off + (uint32_t)st.len;

  for(uint16_t i = 0; i < pi; i++) {
    if(param_off_idx[i] != 0)
      params[i].ucodeOffsets = offs_off + (param_off_idx[i] - 1u) * sizeof(uint32_t);
  }

  rsxShaderProgram *out = calloc(1, total_size);
  if(out == NULL) {
    free(params);
    free(ucode_offs_buf);
    free(param_off_idx);
    rsx_strtab_free(&st);
    return NULL;
  }

  out->magic          = RSX_SHADER_MAGIC;
  out->version        = RSX_SHADER_VERSION;
  out->profile        = RSX_SHADER_FRAGMENT;
  out->size           = total_size;
  out->ucode          = new_ucode_off;
  out->ucodeSize      = ucode_len;
  out->parameters     = pi ? params_off : 0;
  out->parameterCount = pi;
  out->constants      = 0;
  out->constantCount  = 0;
  out->strings        = strings_off;

  out->program.fragment.inputMask          = 0;
  out->program.fragment.texCoordsInputMask = active_texcoords;
  out->program.fragment.texCoords2D        = active_texcoord2D;
  out->program.fragment.texCoordsCentroid  = 0;
  out->program.fragment.registerCount      = (uint8_t)(num_regs >= 2 ? (num_regs > 255 ? 255 : num_regs) : 2);
  out->program.fragment.flags              = 0; /* R0 color output (0x40 in NV40TCL_FP_CONTROL) */

  char *dst = (char *)out;
  if(ucode_len > 0)
    memcpy(dst + new_ucode_off, src + ucode_off, ucode_len);
  if(params_bytes > 0)
    memcpy(dst + params_off, params, params_bytes);
  if(offs_bytes > 0)
    memcpy(dst + offs_off, ucode_offs_buf, offs_bytes);
  memcpy(dst + strings_off, st.data, st.len);

  free(params);
  free(ucode_offs_buf);
  free(param_off_idx);
  rsx_strtab_free(&st);
  return out;
}

/**
 * @brief Loads and parses a precompiled RSX vertex shader from the dataroot bundle.
 *
 * Fetches the binary shader blob created by cgcomp offline, transparently modernizes
 * legacy libreality payloads into PSL1GHT v2 rsxVertexProgram structures, extracts microcode
 * references, and binds uniform/attribute indices for high-performance dispatch.
 *
 * @param filename File basename within dataroot://res/shaders/rsx/ (e.g. "v1.vp").
 * @return rsx_vp_t* Allocated vertex shader descriptor or NULL on failure.
 *
 * @complexity Time: O(U + A + S) where U is uniform count, A is attribute count,
 *                  and S is shader file size. Space: O(S) heap allocation.
 */
static rsx_vp_t *
load_vp(const char *filename)
{
  char errmsg[100];
  buf_t *b;
  char url[512];

  snprintf(url, sizeof(url), "dataroot://res/shaders/rsx/%s", filename);

  /* Load compiled shader binary payload from file access VFS */
  if((b = fa_load(url, FA_LOAD_ERRBUF(errmsg, sizeof(errmsg)), NULL)) == NULL) {
    TRACE(TRACE_ERROR, "glw", "Unable to load shader %s -- %s\n", url, errmsg);
    return NULL;
  }

  /* Modernize legacy libreality format if needed */
  rsxVertexProgram *vp = rsx_modernize_vp(b->b_ptr, b->b_size);
  buf_release(b);
  if(vp == NULL) {
    TRACE(TRACE_ERROR, "glw", "Failed to parse/modernize vertex shader %s\n", url);
    return NULL;
  }

  rsx_vp_t *rvp = calloc(1, sizeof(rsx_vp_t));
  if(rvp == NULL) {
    free(vp);
    return NULL;
  }

  rvp->rvp_binary = vp;

  /* Extract microcode pointer and byte length */
  rsxVertexProgramGetUCode(vp, &rvp->rvp_ucode, &rvp->rvp_ucode_size);

  /* Cache vertex program uniform register indices */
  rvp->rvp_u_modelview    = vp_get_vector_const(vp, "u_modelview");
  rvp->rvp_u_color        = vp_get_vector_const(vp, "u_color");
  rvp->rvp_u_color_offset = vp_get_vector_const(vp, "u_color_offset");
  rvp->rvp_u_blur         = vp_get_vector_const(vp, "u_blur");

  /* Cache vertex program attribute input slot indices */
  rvp->rvp_a_position = glw_rsx_vp_get_attrib_index(vp, "a_position");
  rvp->rvp_a_color    = glw_rsx_vp_get_attrib_index(vp, "a_color");
  rvp->rvp_a_texcoord = glw_rsx_vp_get_attrib_index(vp, "a_texcoord");

  return rvp;
}

/**
 * @brief Loads and parses a precompiled RSX fragment shader from the dataroot bundle.
 *
 * Allocates 256-byte aligned GDDR3 VRAM memory for fragment microcode, transparently
 * modernizes legacy libreality payloads into PSL1GHT v2 rsxFragmentProgram structures,
 * uploads the microcode payload into RSX memory space, and caches uniform descriptor pointers.
 *
 * @param gr Graphics root context pointer.
 * @param filename File basename within dataroot://res/shaders/rsx/ (e.g. "f_tex.fp").
 * @return rsx_fp_t* Allocated fragment shader descriptor or NULL on failure.
 *
 * @complexity Time: O(M) where M is microcode length. Space: O(M) in RSX GDDR3 RAM.
 */
static rsx_fp_t *
load_fp(glw_root_t *gr, const char *filename)
{
  char errmsg[100];
  buf_t *b;
  char url[512];

  snprintf(url, sizeof(url), "dataroot://res/shaders/rsx/%s", filename);

  if((b = fa_load(url, FA_LOAD_ERRBUF(errmsg, sizeof(errmsg)), NULL)) == NULL) {
    TRACE(TRACE_ERROR, "glw", "Unable to load shader %s -- %s\n", url, errmsg);
    return NULL;
  }

  /* Modernize legacy libreality format if needed */
  rsxFragmentProgram *fp = rsx_modernize_fp(b->b_ptr, b->b_size);
  buf_release(b);
  if(fp == NULL) {
    TRACE(TRACE_ERROR, "glw", "Failed to parse/modernize fragment shader %s\n", url);
    return NULL;
  }

  /* Query microcode offset and length */
  void *ucode = NULL;
  uint32_t ucode_size = 0;
  rsxFragmentProgramGetUCode(fp, &ucode, &ucode_size);

  /* Allocate 256-byte aligned memory in RSX GDDR3 VRAM for fragment shader microcode */
  int offset = rsx_alloc(ucode_size, 256);
  if(offset == -1) {
    TRACE(TRACE_ERROR, "glw", "Unable to allocate RSX VRAM for shader %s", url);
    free(fp);
    return NULL;
  }

  uint32_t *buf = rsx_to_ppu(offset);
  memcpy(buf, ucode, ucode_size);

  /* Hardware memory barrier: guarantee microcode stores are globally visible prior to GPU execution */
  __asm__ volatile("sync" ::: "memory");

  rsx_fp_t *rfp = calloc(1, sizeof(rsx_fp_t));
  if(rfp == NULL) {
    rsx_free(offset, ucode_size);
    free(fp);
    return NULL;
  }

  rfp->rfp_binary = fp;
  rfp->rfp_rsx_location = offset;

  /* Resolve uniform parameter pointers for microcode uniform patching */
  rfp->rfp_u_color        = rsxFragmentProgramGetConst(fp, "u_color");
  rfp->rfp_u_color_matrix = rsxFragmentProgramGetConst(fp, "u_colormtx");
  rfp->rfp_u_blend        = rsxFragmentProgramGetConst(fp, "u_blend");

  /* Cache texture sampler binding attribute indices */
  for(int i = 0; i < 6; i++) {
    char name[8];
    snprintf(name, sizeof(name), "u_t%d", i);
    rfp->rfp_texunit[i] = glw_rsx_fp_get_attrib_index(fp, name);
  }

  return rfp;
}

/**
 * @brief Directly emits NV40 vertex program constants into the RSX command stream.
 *
 * Bypasses the defective remainder loop in librsx.a's rsxSetVertexProgramConstants,
 * which erroneously performs fctidz (float-to-integer conversion) on remainder counts
 * (< 32 floats), corrupting modelview matrices, colors, offsets, and projection parameters.
 *
 * In NV40/G70 GCM architecture, vertex program constants are uploaded via register
 * NV40TCL_VP_UPLOAD_CONST_ID (0x1efc). The method packet format consists of:
 * - Header word: ((num_words + 1) << 18) | NV40TCL_VP_UPLOAD_CONST_ID
 * - Start index: target constant vector register index (start)
 * - Payload words: raw IEEE-754 32-bit floating point components
 *
 * @param ctx Pointer to active GCM context descriptor.
 * @param start Starting hardware constant vector register index.
 * @param values Pointer to 4-component float vector array.
 * @param num_vectors Number of 4-float vectors to upload.
 *
 * Complexity:
 * - Time Complexity: O(num_vectors) memory copy.
 * - Space Complexity: O(1) stack allocation.
 */
static inline void
glw_rsx_set_vp_constant_4f(gcmContextData *ctx, u32 start, const float *values, u32 num_vectors)
{
  /* Validate register start offset, values pointer, and vector count against unmapped constants */
  if(unlikely(start == (u32)-1 || values == NULL || num_vectors == 0))
    return;

  while(num_vectors > 0) {
    /* NV40 constant upload registers accommodate batches of up to 8 vectors (32 floats) */
    const u32 batch_vectors = num_vectors > 8 ? 8 : num_vectors;
    const u32 num_floats = batch_vectors * 4;
    const u32 total_words = 1 + 1 + num_floats; /* header + start index + float payload */

    if(unlikely(ctx->current + total_words > ctx->end)) {
      if(rsxContextCallback(ctx, total_words) != 0)
        return;
    }

    /* Method packet header specifying constant count + 1 and target register NV40TCL_VP_UPLOAD_CONST_ID */
    *(ctx->current++) = ((num_floats + 1) << 18) | NV40TCL_VP_UPLOAD_CONST_ID;

    /* Start vector constant register index */
    *(ctx->current++) = start;

    /* Copy raw IEEE-754 32-bit floats directly into command buffer without numeric conversion */
    memcpy(ctx->current, values, num_floats * sizeof(float));
    ctx->current += num_floats;

    start += batch_vectors;
    values += num_floats;
    num_vectors -= batch_vectors;
  }
}

/**
 * @brief Activates a vertex program on the RSX command stream if not already active.
 *
 * Loads the vertex program ucode instruction block into the RSX hardware using
 * rsxLoadVertexProgramBlock, and uploads all internal shader constants directly
 * via glw_rsx_set_vp_constant_4f. This prevents librsx's rsxLoadVertexProgram from
 * routing internal constants through rsxSetVertexProgramConstants where fctidz truncates
 * the 3D projection matrix.
 *
 * @param root Graphics root context pointer.
 * @param rvp Vertex program to activate.
 *
 * Complexity:
 * - Time Complexity: O(U + C) where U is ucode instructions and C is constant count.
 * - Space Complexity: O(1) stack allocation.
 */
static void
rsx_set_vp(glw_root_t *root, rsx_vp_t *rvp)
{
  if(root->gr_be.be_vp_current == rvp)
    return;

  root->gr_be.be_vp_current = rvp;

  const rsxVertexProgram *vp = rvp->rvp_binary;
  rsxLoadVertexProgramBlock(root->gr_be.be_ctx, vp, rvp->rvp_ucode);

  /* Upload internal literal constants using raw float emitter */
  if(vp->constants != 0 && vp->constantCount > 0) {
    const rsxShaderConstant *consts = (const rsxShaderConstant *)((const char *)vp + vp->constants);
    for(u16 i = 0; i < vp->constantCount; i++) {
      glw_rsx_set_vp_constant_4f(root->gr_be.be_ctx, consts[i].index, consts[i].value, 1);
    }
  }
}

/**
 * @brief Activates a fragment program on the RSX command stream if not already active.
 *
 * @param root Graphics root context pointer.
 * @param rfp Fragment program to activate.
 */
static void
rsx_set_fp(glw_root_t *root, rsx_fp_t *rfp)
{
  if(root->gr_be.be_fp_current == rfp)
    return;

  root->gr_be.be_fp_current = rfp;
  rsxLoadFragmentProgramLocation(root->gr_be.be_ctx, rfp->rfp_binary,
                                 rfp->rfp_rsx_location, GCM_LOCATION_RSX);
}

/**
 * @brief Binds texture surface and sampler parameters to an RSX texture stage.
 *
 * Implements atomic 8-method configuration matching tiny3d and hardware GCM conventions.
 * Sets offset, format, wrap, enable, swizzle, filter, size0, and border color in a single
 * contiguous burst, eliminating uninitialized border color and invalid shadow map mode (RCOMP).
 *
 * @param ctx GCM command buffer context pointer.
 * @param unit Texture unit index (0-15).
 * @param tex Pointer to GCM texture descriptor.
 */
static inline void
rsx_bind_texture(gcmContextData *ctx, int unit, const gcmTexture *tex)
{
  if(unlikely(tex == NULL || tex->offset == 0))
    return;

  /* Ensure sufficient contiguous command buffer space (13 words) */
  if(unlikely(ctx->current + 13 > ctx->end)) {
    if(rsxContextCallback(ctx, 13) != 0)
      return;
  }

  /* 1. Invalidate texture cache to flush any stale GDDR3 lines */
  *(ctx->current++) = (1 << 18) | NV40TCL_TEX_CACHE_CTL;
  *(ctx->current++) = GCM_INVALIDATE_TEXTURE;

  /* 2. Format configuration */
  const uint32_t fmt_id = tex->format & 0x1f;
  const uint32_t loc_dma = (tex->location == GCM_LOCATION_CELL) ? NV40TCL_TEX_FORMAT_DMA1 : NV40TCL_TEX_FORMAT_DMA0;
  const uint32_t format = (fmt_id << NV40TCL_TEX_FORMAT_FORMAT_SHIFT) |
                          NV40TCL_TEX_FORMAT_LINEAR |
                          NV40TCL_TEX_FORMAT_DIMS_2D |
                          loc_dma |
                          NV40TCL_TEX_FORMAT_NO_BORDER |
                          0x8000 |
                          (1 << NV40TCL_TEX_FORMAT_MIPMAP_COUNT_SHIFT);

  /* 3. Texture wrap mode: repeat if _pad flag set, else clamp to edge. Explicitly zero RCOMP (no shadow test). */
  const uint32_t wrap = tex->_pad ?
    (NV40TCL_TEX_WRAP_R_REPEAT | NV40TCL_TEX_WRAP_S_REPEAT | NV40TCL_TEX_WRAP_T_REPEAT) :
    (NV40TCL_TEX_WRAP_R_REPEAT | NV40TCL_TEX_WRAP_S_CLAMP_TO_EDGE | NV40TCL_TEX_WRAP_T_CLAMP_TO_EDGE);

  /* 4. Sampler enable: NV40_3D_TEX_ENABLE_ENABLE (0x80000000) */
  const uint32_t enable = NV40TCL_TEX_ENABLE_MASK;

  /* 5. Swizzle / component remapping */
  const uint32_t swizzle = tex->remap;

  /* 6. Filter: standard bilinear min/mag with quincunx convolution and default bias (0x3fd6) */
  const uint32_t filter = NV40TCL_TEX_FILTER_MIN_LINEAR |
                          NV40TCL_TEX_FILTER_MAG_LINEAR |
                          0x3fd6;

  /* 7. Texture dimensions */
  const uint32_t size0 = ((uint32_t)tex->width << 16) | (uint32_t)tex->height;

  /* 8. Border color */
  const uint32_t borderColor = 0;

  /* Emit atomic 8-register NV40 texture setup block (0x1a00 .. 0x1a1c) */
  *(ctx->current++) = (8 << 18) | NV40TCL_TEX_OFFSET(unit);
  *(ctx->current++) = tex->offset;
  *(ctx->current++) = format;
  *(ctx->current++) = wrap;
  *(ctx->current++) = enable;
  *(ctx->current++) = swizzle;
  *(ctx->current++) = filter;
  *(ctx->current++) = size0;
  *(ctx->current++) = borderColor;

  /* 9. Texture pitch and depth (0x1840 + unit*4) */
  *(ctx->current++) = (1 << 18) | NV40TCL_TEX_SIZE1(unit);
  *(ctx->current++) = tex->pitch | (1 << NV40TCL_TEX_SIZE1_DEPTH_SHIFT);
}

typedef struct {
  int job_idx;
  u32 off_start;
  u32 off_end;
  int prim;
  int num_indices;
  u32 t0_off;
  u32 t0_size;
  u32 t1_off;
  void *rfp;
  void *rvp;
} rsx_recent_job_t;

static rsx_recent_job_t s_recent_jobs[16];
static int s_recent_job_head = 0;

void rsx_dump_recent_jobs(void);

/**
 * @brief Dispatches the scheduled list of 2D rendering jobs into the RSX command buffer.
 *
 * Iterates through the sorted render job queue, binds pipeline state (blending, face culling,
 * vertex/fragment programs, uniform constants), maps vertex attributes, and submits
 * draw calls using immediate-mode vertex generation (rsxDrawVertexBegin / rsxDrawVertex4f / rsxDrawVertexEnd).
 *
 * @param gr Graphics root context pointer.
 *
 * @complexity Time: O(J + V) where J is render job count and V is total vertex count.
 *                  Space: O(1) in-place command buffer queuing.
 */
static void
rsx_render_unlocked(glw_root_t *gr)
{
  gcmContextData *ctx = gr->gr_be.be_ctx;
  const float *vertices = gr->gr_vertex_buffer;

  int current_blendmode = GLW_BLEND_NORMAL;

  /* Standard alpha blending: Source * As + Dest * (1 - As) */
  rsxSetBlendFunc(ctx,
                  GCM_SRC_ALPHA,
                  GCM_ONE_MINUS_SRC_ALPHA,
                  GCM_SRC_ALPHA,
                  GCM_ZERO);

  int current_frontface = GLW_CCW;
  rsxSetFrontFace(ctx, GCM_FRONTFACE_CCW);

  for(int j = 0; j < gr->gr_num_render_jobs; j++) {
    const glw_render_order_t *ro = gr->gr_render_order + j;
    const glw_render_job_t *rj = ro->job;

    /* Skip clipped or empty render jobs to prevent redundant GPU state emission and zero-primitive draws */
    if(unlikely(rj->num_indices <= 0))
      continue;

    u32 off_start = (u32)((char *)ctx->current - (char *)ctx->begin);

    const struct glw_backend_texture *t0 = rj->t0;
    const struct glw_backend_texture *t1 = rj->t1;
    rsx_vp_t *rvp = gr->gr_be.be_vp_1;
    rsx_fp_t *rfp;
    float rgba[4];

    if(unlikely(rj->gpa != NULL)) {
      glw_program_args_t *gpa = rj->gpa;

      if(t1 != NULL && gpa->gpa_load_texture != NULL)
        gpa->gpa_load_texture(gr, gpa->gpa_prog, gpa->gpa_aux, t1, 1);

      if(t0 != NULL && gpa->gpa_load_texture != NULL)
        gpa->gpa_load_texture(gr, gpa->gpa_prog, gpa->gpa_aux, t0, 0);

      rfp = gpa->gpa_prog->gp_fragment_program;
      rvp = gpa->gpa_prog->gp_vertex_program;

      rsx_set_vp(gr, rvp);

      if(gpa->gpa_load_uniforms != NULL)
        gpa->gpa_load_uniforms(gr, gpa->gpa_prog, gpa->gpa_aux, rj);

    } else {

      if(t0 == NULL) {
        if(t1 != NULL) {
          rfp = gr->gr_be.be_fp_flat_stencil;
          if(t1->tex.offset == 0 || t1->size == 0)
            continue;
          rsx_bind_texture(ctx, 0, &t1->tex);
        } else {
          rfp = gr->gr_be.be_fp_flat;
        }

      } else {
        if(t0->tex.offset == 0 || t0->size == 0)
          continue;

        const int doblur = rj->blur > 0.05f || (rj->flags & GLW_RENDER_BLUR_ATTRIBUTE);

        rsx_bind_texture(ctx, 0, &t0->tex);

        if(t1 != NULL) {
          rfp = doblur ? gr->gr_be.be_fp_tex_stencil_blur : gr->gr_be.be_fp_tex_stencil;
          if(t1->tex.offset == 0 || t1->size == 0)
            continue;
          rsx_bind_texture(ctx, 1, &t1->tex);
        } else {
          rfp = doblur ? gr->gr_be.be_fp_tex_blur : gr->gr_be.be_fp_tex;
        }
      }
      rsx_set_vp(gr, rvp);
    }

    /* Submit 4-vector ModelView projection matrix to vertex program via raw float emitter */
    if(likely(rvp->rvp_u_modelview != -1)) {
      glw_rsx_set_vp_constant_4f(ctx, rvp->rvp_u_modelview,
                                 rj->eyespace ? identitymtx : (const float *)&rj->m, 4);
    }

    const float alpha = rj->alpha;

    rgba[0] = rj->rgb_mul.r;
    rgba[1] = rj->rgb_mul.g;
    rgba[2] = rj->rgb_mul.b;
    rgba[3] = alpha;

    if(likely(rvp->rvp_u_color != -1))
      glw_rsx_set_vp_constant_4f(ctx, rvp->rvp_u_color, rgba, 1);

    /* Update blend equation when transitioning between normal and additive */
    if(unlikely(current_blendmode != rj->blendmode)) {
      current_blendmode = rj->blendmode;
      switch(rj->blendmode) {
      case GLW_BLEND_ADDITIVE:
        rsxSetBlendFunc(ctx,
                        GCM_SRC_COLOR,
                        GCM_ONE,
                        GCM_SRC_ALPHA,
                        GCM_ONE);
        break;
      case GLW_BLEND_NORMAL:
        rsxSetBlendFunc(ctx,
                        GCM_SRC_ALPHA,
                        GCM_ONE_MINUS_SRC_ALPHA,
                        GCM_SRC_ALPHA,
                        GCM_ZERO);
        break;
      }
    }

    /* Update polygon winding orientation when changed */
    if(unlikely(current_frontface != rj->frontface)) {
      current_frontface = rj->frontface;
      rsxSetFrontFace(ctx,
                      current_frontface == GLW_CW ? GCM_FRONTFACE_CW :
                      GCM_FRONTFACE_CCW);
    }

    if(rvp->rvp_u_color_offset != -1) {
      rgba[0] = rj->rgb_off.r;
      rgba[1] = rj->rgb_off.g;
      rgba[2] = rj->rgb_off.b;
      rgba[3] = 0.0f;
      glw_rsx_set_vp_constant_4f(ctx, rvp->rvp_u_color_offset, rgba, 1);
    }

    if(rfp == gr->gr_be.be_fp_tex_blur && t0 != NULL && rvp->rvp_u_blur != -1) {
      float v[4];
      v[0] = rj->blur;
      v[1] = 1.5f / (float)t0->tex.width;
      v[2] = 1.5f / (float)t0->tex.height;
      v[3] = 0.0f;
      glw_rsx_set_vp_constant_4f(ctx, rvp->rvp_u_blur, v, 1);
    }

    rsx_set_fp(gr, rfp);

    /* Begin hardware primitive generation */
    rsxDrawVertexBegin(ctx, rj->primitive_type);

    const uint16_t *idx = gr->gr_index_buffer + rj->index_offset;

    for(int i = 0; i < rj->num_indices; i++) {
      const float *v = &vertices[idx[i] * VERTEX_SIZE];

      /* Attribute stream: texcoord (guarded against unmapped attribute slot index -1) */
      if(likely(rvp->rvp_a_texcoord != -1))
        rsxDrawVertex4f(ctx, (u8)rvp->rvp_a_texcoord, &v[8]);

      /* Attribute stream: vertex color */
      if(unlikely(rvp->rvp_a_color != -1))
        rsxDrawVertex4f(ctx, (u8)rvp->rvp_a_color, &v[4]);

      /* Primary vertex position slot 0 (emits vertex in hardware) */
      rsxDrawVertex4f(ctx, 0, &v[0]);
    }

    rsxDrawVertexEnd(ctx);

    u32 off_end = (u32)((char *)ctx->current - (char *)ctx->begin);

    /* Record into circular recent job telemetry buffer */
    rsx_recent_job_t *rec = &s_recent_jobs[s_recent_job_head];
    rec->job_idx     = j;
    rec->off_start   = off_start;
    rec->off_end     = off_end;
    rec->prim        = rj->primitive_type;
    rec->num_indices = rj->num_indices;
    rec->t0_off      = t0 ? t0->tex.offset : 0;
    rec->t0_size     = t0 ? t0->size : 0;
    rec->t1_off      = t1 ? t1->tex.offset : 0;
    rec->rfp         = rfp;
    rec->rvp         = rvp;
    s_recent_job_head = (s_recent_job_head + 1) % 16;
  }
}

/**
 * @brief Diagnostic telemetry: dumps last 16 render jobs prior to GPU timeout.
 */
void
rsx_dump_recent_jobs(void)
{
  TRACE(TRACE_ERROR, "RSX_JOB", "=== Last active render jobs before stall ===");
  for(int k = 0; k < 16; k++) {
    int idx = (s_recent_job_head + k) % 16;
    const rsx_recent_job_t *rj = &s_recent_jobs[idx];
    if(rj->num_indices > 0) {
      TRACE(TRACE_ERROR, "RSX_JOB", "  Job #%d [0x%x..0x%x]: prim=%d idx=%d t0=0x%x(sz=%u) t1=0x%x rfp=%p rvp=%p",
            rj->job_idx, rj->off_start, rj->off_end, rj->prim, rj->num_indices,
            rj->t0_off, rj->t0_size, rj->t1_off, rj->rfp, rj->rvp);
    }
  }
}

/**
 * @brief Pre-compiles and initializes all core RSX UI shaders.
 *
 * @param gr Graphics root context pointer.
 * @return int 0 on success.
 */
int
glw_rsx_init_context(glw_root_t *gr)
{
  glw_backend_root_t *be = &gr->gr_be;

  gr->gr_be_render_unlocked = rsx_render_unlocked;

  be->be_vp_1          = load_vp("v1.vp");
  be->be_fp_tex        = load_fp(gr, "f_tex.fp");
  be->be_fp_flat       = load_fp(gr, "f_flat.fp");
  be->be_fp_tex_blur   = load_fp(gr, "f_tex_blur.fp");
  be->be_fp_tex_stencil  = load_fp(gr, "f_tex_stencil.fp");
  be->be_fp_flat_stencil = load_fp(gr, "f_flat_stencil.fp");
  be->be_fp_tex_stencil_blur = load_fp(gr, "f_tex_stencil_blur.fp");

  be->be_yuv2rgb_1f.gp_vertex_program =
  be->be_yuv2rgb_2f.gp_vertex_program = load_vp("yuv2rgb_v.vp");

  be->be_yuv2rgb_1f.gp_fragment_program = load_fp(gr, "yuv2rgb_1f_norm.fp");
  be->be_yuv2rgb_2f.gp_fragment_program = load_fp(gr, "yuv2rgb_2f_norm.fp");

  return 0;
}

void
glw_rtt_init(glw_root_t *gr, glw_rtt_t *grtt, int width, int height, int alpha)
{
}

void
glw_rtt_enter(glw_root_t *gr, glw_rtt_t *grtt, glw_rctx_t *rc)
{
}

void
glw_rtt_restore(glw_root_t *gr, glw_rtt_t *grtt)
{
}

void
glw_rtt_destroy(glw_root_t *gr, glw_rtt_t *grtt)
{
}

struct glw_program *
glw_make_program(struct glw_root *gr,
                 const char *vertex_shader,
                 const char *fragment_shader)
{
  return NULL;
}

void
glw_destroy_program(struct glw_root *gr, struct glw_program *gp)
{
}
