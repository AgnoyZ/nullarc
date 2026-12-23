/*
 * air_nir_dylib.c - Stage 3 Phase 5 / Graphics ABI v2: the narrow C ABI implementation exported by
 * libnullarc_air_nir.dylib.
 *
 * This translation unit is the only bridge between the AIR -> NIR -> ACO front end and the versioned C ABI in
 * src/nmplugin/nvmtl_air_nir_abi.h. It has no IOKit, no Vulkan, no Metal and no device dependency: it links the
 * host-only compiler libraries and exposes only the six narrow ABI symbols (-fvisibility=hidden plus an export list
 * enforced by tools/stage3_air_nir_poc/build_dylib.sh):
 *
 *   Compute ABI v1 (unchanged, 100% backward compatible):
 *     nullarc_air_nir_abi_version
 *     nullarc_air_nir_compile
 *     nullarc_air_nir_result_free
 *
 *   Graphics ABI v2 (strictly additive, opt-in):
 *     nullarc_air_nir_graphics_abi_version
 *     nullarc_air_nir_compile_graphics
 *     nullarc_air_nir_free_graphics_result
 *
 * Every failure is fail-closed: a parse refusal, an unsupported construct, a NIR validation failure, an ACO
 * diagnostic, or an ISA that does not end in s_endpgm returns a negative status and leaves out->isa NULL. The
 * caller (src/nmplugin/nvmtl_air_nir_loader.c) then falls back to the existing SPIR-V/RADV path.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define NULLARC_AIR_NIR_BUILDING_DYLIB 1
#include "../../src/nmplugin/nvmtl_air_nir_abi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_nir_abi.h"
#include "air_nir_internal.h"

_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_NONE == (uint32_t)AIR_NIR_FC_TYPE_NONE, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_BOOL == (uint32_t)AIR_NIR_FC_TYPE_BOOL, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_BOOL4 == (uint32_t)AIR_NIR_FC_TYPE_BOOL4, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_INT8 == (uint32_t)AIR_NIR_FC_TYPE_INT8, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_UINT8X4 == (uint32_t)AIR_NIR_FC_TYPE_UINT8X4, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_INT16 == (uint32_t)AIR_NIR_FC_TYPE_INT16, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_UINT16X4 == (uint32_t)AIR_NIR_FC_TYPE_UINT16X4, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_INT32 == (uint32_t)AIR_NIR_FC_TYPE_INT32, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_UINT32X4 == (uint32_t)AIR_NIR_FC_TYPE_UINT32X4, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_HALF == (uint32_t)AIR_NIR_FC_TYPE_HALF, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_FLOAT == (uint32_t)AIR_NIR_FC_TYPE_FLOAT, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_FLOAT4 == (uint32_t)AIR_NIR_FC_TYPE_FLOAT4, "FC type enum mismatch");
_Static_assert((uint32_t)NULLARC_AIR_NIR_FC_TYPE_UINT64 == (uint32_t)AIR_NIR_FC_TYPE_UINT64, "FC type enum mismatch");

/* Optional opt-in diagnostics: summarize Phase 14 function-constant and argument-buffer metadata. Disabled by
 * default so ABI behavior and diagnostics for normal compile calls are unchanged. */
static void
note_metadata_summary(const air_nir_shader *sh)
{
   if (!getenv("NULLARC_AIR_NIR_DUMP_META"))
      return;
   char meta[384];
   meta[0] = 0;
   air_nir_metadata_summary(sh, meta, sizeof meta);
   if (meta[0])
      fprintf(stderr, "nullarc_air_nir: %s\n", meta);
}

/* Copy the single-line diagnostic into the public result. Always null-terminates. */
static void
copy_diag(nullarc_air_nir_result *out, const char *msg)
{
   if (!out)
      return;
   if (!msg)
      msg = "unknown compiler failure";
   size_t n = strlen(msg);
   if (n >= sizeof(out->diagnostic))
      n = sizeof(out->diagnostic) - 1;
   memcpy(out->diagnostic, msg, n);
   out->diagnostic[n] = 0;
}

/* Fill the dispatch argument layout from the front end's own metadata. In direct mode the layout is buffers
 * first (two USER_DATA words each, in metadata buffer order) followed by scalars (one word each, in metadata
 * scalar order). In overflow mode the front end has already laid out the table BO slots; copy them verbatim. */
static void
fill_layout(const air_nir_shader *sh, const air_nir_stats *stats, nullarc_air_nir_result *out)
{
   out->arg_abi = stats->uses_arg_buffer ? NULLARC_AIR_NIR_LAYOUT_ARG_TABLE : NULLARC_AIR_NIR_LAYOUT_DIRECT;
   out->user_sgpr_count = stats->user_sgpr;
   out->arg_buffer_bytes = stats->uses_arg_buffer ? stats->arg_buffer_bytes : 0u;
   out->n_buffers = sh->num_buffers;
   out->n_scalars = sh->num_scalars;
   out->n_arg_slots = 0u;

   if (stats->uses_arg_buffer) {
      air_nir_arg_slot slots[AIR_NIR_MAX_ARGS];
      const unsigned n = air_nir_arg_buffer_slots(sh, slots, AIR_NIR_MAX_ARGS);
      for (unsigned i = 0; i < n && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
         nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
         dst->kind = slots[i].kind == AIR_NIR_ARG_SLOT_BUFFER ? NULLARC_AIR_NIR_SLOT_BUFFER
                                                              : NULLARC_AIR_NIR_SLOT_SCALAR;
         dst->index = slots[i].index;
         dst->offset = slots[i].offset;
         dst->size = slots[i].size;
      }
      if (sh->has_textures && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS) {
         nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
         dst->kind = NULLARC_AIR_NIR_SLOT_DESC_TABLE;
         dst->index = 0u;
         dst->offset = 2u;   /* USER_DATA[2:3], immediately after arg_buf_arg at USER_DATA[0:1] */
         dst->size = 2u;
      }
      return;
   }

   /* Direct USER_DATA: compute the word offsets the front end registered with ac_add_arg(). */
   unsigned nb = 0, ns = 0;
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      const air_arg_kind k = sh->arg_meta[i].kind;
      if (k == AIR_ARG_BUFFER || k == AIR_ARG_TEXTURE_ARRAY_REF)
         nb++;
      else if (k == AIR_ARG_SCALAR || k == AIR_ARG_PATCH_ID)
         ns += 1u;
      else if (k == AIR_ARG_POSITION_IN_PATCH)
         ns += 2u;
   }
   unsigned bidx = 0, sidx = 0, sword = 0;
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      const air_arg_kind k = sh->arg_meta[i].kind;
      if (k != AIR_ARG_BUFFER && k != AIR_ARG_TEXTURE_ARRAY_REF && k != AIR_ARG_SCALAR &&
          k != AIR_ARG_PATCH_ID && k != AIR_ARG_POSITION_IN_PATCH)
         continue;
      if (out->n_arg_slots >= NULLARC_AIR_NIR_MAX_SLOTS)
         break;
      nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
      if (k == AIR_ARG_BUFFER || k == AIR_ARG_TEXTURE_ARRAY_REF) {
         dst->kind = NULLARC_AIR_NIR_SLOT_BUFFER;
         dst->index = bidx;
         dst->offset = bidx * 2u;
         dst->size = 2u;
         bidx++;
      } else {
         const unsigned words = (k == AIR_ARG_POSITION_IN_PATCH) ? 2u : 1u;
         dst->kind = NULLARC_AIR_NIR_SLOT_SCALAR;
         dst->index = sidx;
         dst->offset = nb * 2u + sword;
         dst->size = words;
         sidx++;
         sword += words;
      }
   }
   if (sh->has_textures && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS) {
      nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
      dst->kind = NULLARC_AIR_NIR_SLOT_DESC_TABLE;
      dst->index = 0u;
      dst->offset = nb * 2u + ns;
      dst->size = 2u;
   }
}

static int
unpack_fc_specs(const nullarc_air_nir_fc_spec_t *specs, uint32_t count,
                air_nir_fc_entry **out_entries, char *diag, size_t diag_len)
{
   *out_entries = NULL;
   if (count == 0u)
      return NULLARC_AIR_NIR_OK;
   if (!specs || count > NULLARC_AIR_NIR_MAX_FC_SPECS) {
      snprintf(diag, diag_len, "air_nir_compile: invalid function constant spec table (count=%u)", count);
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   air_nir_fc_entry *buf = (air_nir_fc_entry *)calloc(count, sizeof *buf);
   if (!buf) {
      snprintf(diag, diag_len, "air_nir_compile: out of memory allocating function constant specs");
      return NULLARC_AIR_NIR_ERR_NOMEM;
   }
   for (uint32_t i = 0; i < count; i++) {
      const nullarc_air_nir_fc_spec_t *s = &specs[i];
      if (s->reserved != 0u || s->byte_size == 0u || s->byte_size > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES ||
          s->data_type > (uint32_t)NULLARC_AIR_NIR_FC_TYPE_UINT64) {
         free(buf);
         snprintf(diag, diag_len,
                  "air_nir_compile: malformed function constant spec entry %u (index=%u type=%u size=%u)",
                  i, s->index, s->data_type, s->byte_size);
         return NULLARC_AIR_NIR_ERR_ARG;
      }
      for (uint32_t j = 0; j < i; j++) {
         if (buf[j].index == s->index) {
            free(buf);
            snprintf(diag, diag_len, "air_nir_compile: duplicate function constant index %u", s->index);
            return NULLARC_AIR_NIR_ERR_ARG;
         }
      }
      buf[i].index = s->index;
      buf[i].data_type = s->data_type;
      buf[i].byte_size = s->byte_size;
      memcpy(buf[i].value, s->value, s->byte_size);
   }
   *out_entries = buf;
   return NULLARC_AIR_NIR_OK;
}

uint32_t
nullarc_air_nir_abi_version(void)
{
   return NULLARC_AIR_NIR_ABI_VERSION;
}

int
nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts, nullarc_air_nir_result *out)
{
   if (!out) {
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   memset(out, 0, sizeof *out);
   out->struct_size = (uint32_t)sizeof *out;
   out->abi_version = NULLARC_AIR_NIR_ABI_VERSION;

   if (!ll || !opts) {
      copy_diag(out, "air_nir_compile: null argument");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   const bool is_ex = (opts->struct_size == (uint32_t)sizeof(nullarc_air_nir_opts_ex));
   if (opts->struct_size != (uint32_t)sizeof *opts && !is_ex) {
      copy_diag(out, "air_nir_compile: options struct_size mismatch");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   if (opts->stage != 1u) {
      copy_diag(out, "air_nir_compile: stage is not compute (1)");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   if (opts->wave_size != 32u) {
      copy_diag(out, "air_nir_compile: wave_size is not 32");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   /* Accept 0 (pure-buffer default) or additive NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES; reject any unknown bit. */
   if (opts->flags != 0u && (opts->flags & ~NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES) != 0u) {
      copy_diag(out, "air_nir_compile: unsupported flag bit in opts->flags");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   if (!opts->tg[0] || !opts->tg[1] || !opts->tg[2]) {
      copy_diag(out, "air_nir_compile: workgroup size has a zero dimension");
      return NULLARC_AIR_NIR_ERR_ARG;
   }

   char diag[NULLARC_AIR_NIR_DIAG_MAX];
   memset(diag, 0, sizeof diag);

   air_nir_opts ai;
   memset(&ai, 0, sizeof ai);
   ai.stage = 1u;
   ai.wave_size = 32u;
   ai.tg[0] = opts->tg[0];
   ai.tg[1] = opts->tg[1];
   ai.tg[2] = opts->tg[2];
   /* Fail-closed contract (Phase 7 / Phase 10): default opts->flags == 0 compiles pure-buffer kernels only and
    * rejects texture/sampler kernels as NULLARC_AIR_NIR_ERR_UNSUPPORTED. Callers opt in to 2D T#/S# compute
    * explicitly via NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES (wired from NVMTL_AIR_COMPILER_TEX=1 in the loader) or
    * legacy test harness env NULLARC_AIR_NIR_ENABLE_TEXTURES=1. */
   if (opts->flags & NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES)
      ai.flags |= AIR_NIR_OPT_ALLOW_TEXTURES;
   const char *tex_env = getenv("NULLARC_AIR_NIR_ENABLE_TEXTURES");
   if (tex_env && tex_env[0] == '1' && tex_env[1] == '\0')
      ai.flags |= AIR_NIR_OPT_ALLOW_TEXTURES;

   air_nir_fc_entry *fc_entries = NULL;
   if (is_ex) {
      nullarc_air_nir_opts_ex ex;
      memcpy(&ex, opts, sizeof ex);
      if ((ex.ext_flags & ~NULLARC_AIR_NIR_EXT_FLAG_ALL) != 0u) {
         copy_diag(out, "air_nir_compile: unsupported Phase 15 ext_flags bit");
         return NULLARC_AIR_NIR_ERR_ARG;
      }
      if (ex.ext_flags & NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D)
         ai.flags |= AIR_NIR_OPT_ALLOW_TEXTURES;
      const int urc = unpack_fc_specs(ex.fc_specs, ex.fc_spec_count, &fc_entries, diag, sizeof diag);
      if (urc != NULLARC_AIR_NIR_OK) {
         copy_diag(out, diag);
         return urc;
      }
      ai.fc_specs = fc_entries;
      ai.fc_spec_count = ex.fc_spec_count;
      ai.fc_spec_str = ex.fc_spec_str;
   }

   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &ai, &sh, diag, sizeof diag);
   free(fc_entries);
   fc_entries = NULL;
   if (rc != AIR_NIR_OK) {
      copy_diag(out, diag);
      /* Classify intentional texture/sampler/imageblock metadata refusals as ERR_UNSUPPORTED so runtime
       * loaders count them as unsupported_fallbacks rather than compile_failures. */
      if (rc == AIR_NIR_ERR_NO_KERNEL &&
          (strstr(diag, "is an AIR texture") || strstr(diag, "is an AIR sampler") ||
           strstr(diag, "is an AIR imageblock") || strstr(diag, "not supported")))
         return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
      return rc;
   }

   note_metadata_summary(sh);

   /* G1: validate the built NIR and every lowering step. */
   rc = air_nir_validate(sh, diag, sizeof diag);
   if (rc != AIR_NIR_OK) {
      copy_diag(out, diag);
      air_nir_free(sh);
      return rc;
   }

   /* G2: lower through the measured pass chain and compile with ACO at Wave32 / GFX11, zero diagnostics. */
   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats stats;
   memset(&stats, 0, sizeof stats);
   rc = air_nir_to_isa(sh, &isa, &isa_len, &stats, diag, sizeof diag);
   if (rc != AIR_NIR_OK) {
      copy_diag(out, diag);
      free(isa);
      air_nir_free(sh);
      return rc;
   }

   if (!isa || isa_len == 0 || (isa_len % 4u) != 0 || stats.wave_size != 32u ||
       ((const uint32_t *)isa)[isa_len / 4u - 1u] != 0xBFB00000u) {
      copy_diag(out, "air_nir_compile: compiler result failed the Wave32/s_endpgm sanity gate");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_ACO;
   }
   const uint32_t want_arg_ud = 2u + (sh->has_textures ? 2u : 0u);
   if (stats.uses_arg_buffer &&
       (stats.arg_buffer_bytes == 0 || stats.arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
        stats.user_sgpr != want_arg_ud)) {
      copy_diag(out, "air_nir_compile: overflow argument-table layout is inconsistent");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
   }
   if (!stats.uses_arg_buffer && stats.user_sgpr == 0u) {
      copy_diag(out, "air_nir_compile: direct layout declares zero USER_SGPRs");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
   }

   fill_layout(sh, &stats, out);
   out->isa = (uint8_t *)isa;
   out->isa_bytes = isa_len;
   out->instructions = stats.instructions;
   out->vgprs = stats.vgprs;
   out->sgprs = stats.sgprs;
   out->lds_bytes = stats.lds_bytes;
   out->rsrc1 = stats.rsrc1;
   out->rsrc2 = stats.rsrc2;
   out->rsrc3 = stats.rsrc3;
   out->wave_size = stats.wave_size;
   out->exec_size = stats.exec_size;
   out->scratch_bytes_per_wave = stats.scratch_bytes_per_wave;

   air_nir_free(sh);
   return NULLARC_AIR_NIR_OK;
}

void
nullarc_air_nir_result_free(nullarc_air_nir_result *out)
{
   if (!out)
      return;
   free(out->isa);
   memset(out, 0, sizeof *out);
}

/* ---- Graphics ABI v2 (strictly additive; Compute ABI v1 above is unchanged) ----------------------------- */

static void
copy_gfx_diag(nullarc_air_nir_graphics_result_t *out, const char *msg)
{
   if (!out)
      return;
   if (!msg)
      msg = "unknown graphics compiler failure";
   size_t n = strlen(msg);
   if (n >= sizeof(out->diagnostic))
      n = sizeof(out->diagnostic) - 1;
   memcpy(out->diagnostic, msg, n);
   out->diagnostic[n] = 0;
}

static uint32_t
map_gfx_error_reason(int rc, const char *diag)
{
   /* read_kernel_metadata() returns AIR_NIR_ERR_NO_KERNEL for unsupported resource/feature metadata (e.g.
    * textures/samplers when ALLOW_TEXTURES is unset, imageblocks, MRT > 0, tessellation, vertex_input).
    * Classify those cleanly as UNSUPPORTED_FEATURE rather than NO_ENTRY so callers track unsupported fallbacks
    * separately from actual compile errors. */
   if (rc == AIR_NIR_ERR_NO_KERNEL && diag &&
       (strstr(diag, "is an AIR texture") || strstr(diag, "is an AIR sampler") ||
        strstr(diag, "is an AIR imageblock") || strstr(diag, "not implemented") ||
        strstr(diag, "does not implement") || strstr(diag, "unsupported") ||
        strstr(diag, "not supported")))
      return NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;

   switch (rc) {
   case AIR_NIR_OK:              return NULLARC_AIR_NIR_GFX_REASON_OK;
   case AIR_NIR_ERR_ARG:         return NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
   case AIR_NIR_ERR_PARSE:       return NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR;
   case AIR_NIR_ERR_UNSUPPORTED: return NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
   case AIR_NIR_ERR_NO_KERNEL:   return NULLARC_AIR_NIR_GFX_REASON_NO_ENTRY;
   case AIR_NIR_ERR_NIR:         return NULLARC_AIR_NIR_GFX_REASON_NIR_ERROR;
   case AIR_NIR_ERR_ACO:         return NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR;
   case AIR_NIR_ERR_NOMEM:       return NULLARC_AIR_NIR_GFX_REASON_NOMEM;
   default:                      return NULLARC_AIR_NIR_GFX_REASON_ACO_ERROR;
   }
}

static void
fill_graphics_layout(const air_nir_shader *sh, const air_nir_stats *stats, nullarc_air_nir_graphics_result_t *out)
{
   out->arg_abi = stats->uses_arg_buffer ? NULLARC_AIR_NIR_LAYOUT_ARG_TABLE : NULLARC_AIR_NIR_LAYOUT_DIRECT;
   out->user_sgprs = stats->user_sgpr;
   out->arg_buffer_bytes = stats->uses_arg_buffer ? stats->arg_buffer_bytes : 0u;
   out->n_buffers = sh->num_buffers;
   out->n_scalars = sh->num_scalars;
   out->n_arg_slots = 0u;
   out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
   out->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;

   /* Compute USER_DATA-relative SGPR offsets matching air_nir_frontend.c registration order:
    *   - Indirect mode: arg_buf_arg at [0..1] (2 dw)
    *   - Direct mode:   buffers (2 dw each) and scalars (1 dw each) in metadata order
    *   - Followed by:   optional desc_table_arg (2 dw), optional attr_ring_arg (4 dw, VS only). */
   uint32_t next_ud = 0u;
   if (stats->uses_arg_buffer) {
      air_nir_arg_slot slots[AIR_NIR_MAX_ARGS];
      const unsigned n = air_nir_arg_buffer_slots(sh, slots, AIR_NIR_MAX_ARGS);
      for (unsigned i = 0; i < n && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
         nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
         dst->kind = slots[i].kind == AIR_NIR_ARG_SLOT_BUFFER ? NULLARC_AIR_NIR_SLOT_BUFFER
                                                              : NULLARC_AIR_NIR_SLOT_SCALAR;
         dst->index = slots[i].index;
         dst->offset = slots[i].offset;
         dst->size = slots[i].size;
      }
      next_ud = 2u;
   } else {
      unsigned bidx = 0u, sidx = 0u;
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         const air_arg_kind k = sh->arg_meta[i].kind;
         if (k != AIR_ARG_BUFFER && k != AIR_ARG_TEXTURE_ARRAY_REF && k != AIR_ARG_SCALAR &&
             k != AIR_ARG_PATCH_ID && k != AIR_ARG_POSITION_IN_PATCH)
            continue;
         if (out->n_arg_slots >= NULLARC_AIR_NIR_MAX_SLOTS)
            break;
         nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
         if (k == AIR_ARG_BUFFER || k == AIR_ARG_TEXTURE_ARRAY_REF) {
            dst->kind = NULLARC_AIR_NIR_SLOT_BUFFER;
            dst->index = bidx++;
            dst->offset = next_ud;
            dst->size = 2u;
            next_ud += 2u;
         } else {
            const unsigned words = (k == AIR_ARG_POSITION_IN_PATCH) ? 2u : 1u;
            dst->kind = NULLARC_AIR_NIR_SLOT_SCALAR;
            dst->index = sidx++;
            dst->offset = next_ud;
            dst->size = words;
            next_ud += words;
         }
      }
   }

   if (sh->has_textures) {
      out->desc_table_sgpr_offset = next_ud;
      next_ud += 2u;
   }
   if (sh->vs_has_attr_ring) {
      out->attr_ring_sgpr_offset = next_ud;
      next_ud += 4u;
   }
   if (sh->vs_has_vertex_inputs && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS) {
      nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
      dst->kind = NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE;
      dst->index = 0u;
      dst->offset = next_ud;
      dst->size = 2u;
      next_ud += 2u;
   }
   if (sh->has_base_instance && out->n_arg_slots < NULLARC_AIR_NIR_MAX_SLOTS) {
      /* Phase 18: air.base_instance graphics sysval. VS reserves the {base_vertex, start_instance} pair
       * after the optional attribute ring / vertex-input table so start_instance matches the driver's
       * appended VS USER_DATA pair; PS reserves the single start_instance word after the optional Set-0
       * descriptor table. Neither counts toward n_scalars (no Metal scalar binding owns it). */
      const uint32_t words = (sh->stage == AIR_NIR_STAGE_VERTEX) ? 2u : 1u;
      nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
      dst->kind = NULLARC_AIR_NIR_SLOT_BASE_INSTANCE;
      dst->index = 0u;
      dst->offset = next_ud;
      dst->size = words;
      next_ud += words;
   }
}

uint32_t
nullarc_air_nir_graphics_abi_version(void)
{
   return NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
}

int
nullarc_air_nir_compile_graphics(const char *ll, const nullarc_air_nir_graphics_opts_t *opts,
                                 nullarc_air_nir_graphics_result_t *out)
{
   if (!out)
      return NULLARC_AIR_NIR_ERR_ARG;
   memset(out, 0, sizeof *out);
   out->struct_size = (uint32_t)sizeof *out;
   out->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
   out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
   out->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;

   if (!ll || !opts) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
      copy_gfx_diag(out, "air_nir_compile_graphics: null argument");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   const bool is_ex = (opts->struct_size == (uint32_t)sizeof(nullarc_air_nir_graphics_opts_ex_t));
   if (opts->struct_size != (uint32_t)sizeof *opts && !is_ex) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
      copy_gfx_diag(out, "air_nir_compile_graphics: options struct_size mismatch");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   out->stage = opts->stage;
   if (opts->stage != NULLARC_AIR_NIR_STAGE_VERTEX && opts->stage != NULLARC_AIR_NIR_STAGE_FRAGMENT) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE;
      copy_gfx_diag(out, "air_nir_compile_graphics: stage must be VERTEX (2) or FRAGMENT (3)");
      return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
   }
   if (opts->wave_size != 32u) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
      copy_gfx_diag(out, "air_nir_compile_graphics: wave_size must be 32");
      return NULLARC_AIR_NIR_ERR_ARG;
   }
   if ((opts->flags & ~NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES) != 0u) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
      copy_gfx_diag(out, "air_nir_compile_graphics: unsupported request flag bit set");
      return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
   }

   char diag[NULLARC_AIR_NIR_DIAG_MAX];
   memset(diag, 0, sizeof diag);

   air_nir_opts ai;
   memset(&ai, 0, sizeof ai);
   ai.stage = opts->stage == NULLARC_AIR_NIR_STAGE_VERTEX ? AIR_NIR_STAGE_VERTEX : AIR_NIR_STAGE_FRAGMENT;
   ai.wave_size = 32u;
   ai.flags = AIR_NIR_OPT_ALLOW_GRAPHICS;
   if (opts->flags & NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES)
      ai.flags |= AIR_NIR_OPT_ALLOW_TEXTURES;

   air_nir_fc_entry *fc_entries = NULL;
   if (is_ex) {
      nullarc_air_nir_graphics_opts_ex_t ex;
      memcpy(&ex, opts, sizeof ex);
      if ((ex.ext_flags & ~NULLARC_AIR_NIR_EXT_FLAG_ALL) != 0u) {
         out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
         copy_gfx_diag(out, "air_nir_compile_graphics: unsupported Phase 15 ext_flags bit");
         return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
      }
      const int urc = unpack_fc_specs(ex.fc_specs, ex.fc_spec_count, &fc_entries, diag, sizeof diag);
      if (urc != NULLARC_AIR_NIR_OK) {
         out->reason = (urc == NULLARC_AIR_NIR_ERR_NOMEM) ? NULLARC_AIR_NIR_GFX_REASON_NOMEM
                                                          : NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG;
         copy_gfx_diag(out, diag);
         return urc;
      }
      ai.fc_specs = fc_entries;
      ai.fc_spec_count = ex.fc_spec_count;
      ai.fc_spec_str = ex.fc_spec_str;
   }

   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &ai, &sh, diag, sizeof diag);
   free(fc_entries);
   fc_entries = NULL;
   if (rc != AIR_NIR_OK) {
      out->reason = map_gfx_error_reason(rc, diag);
      copy_gfx_diag(out, diag);
      return out->reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE
                ? NULLARC_AIR_NIR_ERR_UNSUPPORTED
                : rc;
   }

   note_metadata_summary(sh);

   /* G1: validate the built NIR and every lowering step. */
   rc = air_nir_validate(sh, diag, sizeof diag);
   if (rc != AIR_NIR_OK) {
      out->reason = map_gfx_error_reason(rc, diag);
      copy_gfx_diag(out, diag);
      air_nir_free(sh);
      return rc;
   }

   /* G2: lower through the graphics pass chain and compile with ACO at Wave32 / GFX11, zero diagnostics. */
   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats stats;
   memset(&stats, 0, sizeof stats);
   rc = air_nir_to_isa(sh, &isa, &isa_len, &stats, diag, sizeof diag);
   if (rc != AIR_NIR_OK) {
      out->reason = map_gfx_error_reason(rc, diag);
      copy_gfx_diag(out, diag);
      free(isa);
      air_nir_free(sh);
      return rc;
   }

   if (!isa || isa_len == 0 || (isa_len % 4u) != 0 || stats.wave_size != 32u ||
       ((const uint32_t *)isa)[isa_len / 4u - 1u] != 0xBFB00000u) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE;
      copy_gfx_diag(out, "air_nir_compile_graphics: compiler result failed the Wave32/s_endpgm sanity gate");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_ACO;
   }
   if (stats.stage == AIR_NIR_STAGE_FRAGMENT &&
       ((stats.spi_ps_input_ena & 0x00FFu) == 0u ||
        (stats.spi_ps_input_addr & 0x00FFu) == 0u ||
        (((stats.spi_ps_input_ena & (1u << 11)) != 0u) && (stats.spi_ps_input_ena & 0x000Fu) == 0u) ||
        (((stats.spi_ps_input_addr & (1u << 11)) != 0u) && (stats.spi_ps_input_addr & 0x000Fu) == 0u) ||
        stats.n_ps_input_cntl > NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL)) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE;
      copy_gfx_diag(out, "air_nir_compile_graphics: PS metadata violated GFX11 SPI_PS_INPUT_ENA invariant");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_ACO;
   }
   if (stats.uses_arg_buffer &&
       (stats.arg_buffer_bytes == 0 || stats.arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX)) {
      out->reason = NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE;
      copy_gfx_diag(out, "air_nir_compile_graphics: overflow argument-table layout is inconsistent");
      free(isa);
      air_nir_free(sh);
      return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
   }

   fill_graphics_layout(sh, &stats, out);
   out->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
   out->stage = stats.stage;
   out->isa = (uint8_t *)isa;
   out->isa_bytes = isa_len;
   out->instructions = stats.instructions;
   out->vgprs = stats.vgprs;
   out->sgprs = stats.sgprs;
   out->lds_bytes = stats.lds_bytes;
   out->wave_size = stats.wave_size;
   out->exec_size = stats.exec_size;
   out->scratch_bytes_per_wave = stats.scratch_bytes_per_wave;
   out->rsrc1 = stats.rsrc1;
   out->rsrc2 = stats.rsrc2;
   out->rsrc3 = stats.rsrc3;
   out->rsrc4 = stats.rsrc4;

   out->num_outputs = sh->num_out_meta;
   out->num_inputs = (stats.stage == AIR_NIR_STAGE_FRAGMENT) ? stats.n_ps_input_cntl
                     : (stats.stage == AIR_NIR_STAGE_VERTEX) ? sh->vs_num_inputs : 0u;
   out->has_discard = stats.has_discard;
   out->has_textures = stats.has_textures;
   out->n_textures = sh->num_textures;
   out->n_samplers = sh->num_samplers;

   if (stats.stage == AIR_NIR_STAGE_VERTEX) {
      out->spi_vs_out_config = stats.spi_vs_out_config;
      out->spi_shader_pos_format = stats.spi_shader_pos_format;
      out->pa_cl_vs_out_cntl = stats.pa_cl_vs_out_cntl;
      out->vs_param_exports = stats.vs_param_exports;
      out->vs_has_attr_ring = stats.vs_has_attr_ring;
   } else if (stats.stage == AIR_NIR_STAGE_FRAGMENT) {
      out->spi_ps_input_ena = stats.spi_ps_input_ena;
      out->spi_ps_input_addr = stats.spi_ps_input_addr;
      out->spi_ps_in_control = stats.spi_ps_in_control;
      out->spi_shader_col_format = stats.spi_shader_col_format;
      out->cb_shader_mask = stats.cb_shader_mask;
      out->spi_baryc_cntl = stats.spi_baryc_cntl;
      out->db_shader_control = stats.db_shader_control;
      out->spi_ps_input_cntl_count = stats.n_ps_input_cntl;
      for (unsigned i = 0; i < stats.n_ps_input_cntl && i < NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL; i++)
         out->spi_ps_input_cntl[i] = stats.ps_input_cntl[i];
   }

   air_nir_free(sh);
   return NULLARC_AIR_NIR_OK;
}

void
nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *out)
{
   if (!out)
      return;
   free(out->isa);
   memset(out, 0, sizeof *out);
}
