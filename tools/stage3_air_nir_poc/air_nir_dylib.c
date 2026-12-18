/*
 * air_nir_dylib.c - Stage 3 Phase 5: the narrow C ABI implementation exported by libnullarc_air_nir.dylib.
 *
 * This translation unit is the only bridge between the AIR -> NIR -> ACO front end and the versioned C ABI in
 * src/nmplugin/nvmtl_air_nir_abi.h. It has no IOKit, no Vulkan, no Metal and no device dependency: it links the
 * host-only compiler libraries and exposes exactly three symbols (-fvisibility=hidden plus an export list enforced
 * by tools/stage3_air_nir_poc/build_dylib.sh):
 *
 *   nullarc_air_nir_abi_version
 *   nullarc_air_nir_compile
 *   nullarc_air_nir_result_free
 *
 * Every failure is fail-closed: a parse refusal, an unsupported construct, a NIR validation failure, an ACO
 * diagnostic, or an ISA that does not end in s_endpgm returns a negative status and leaves out->isa NULL. The
 * caller (src/nmplugin/nvmtl_air_nir_loader.c) then falls back to the existing SPIR-V/RADV path.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define NULLARC_AIR_NIR_BUILDING_DYLIB 1
#include "../../src/nmplugin/nvmtl_air_nir_abi.h"

#include <stdlib.h>
#include <string.h>

#include "air_nir_abi.h"
#include "air_nir_internal.h"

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
      return;
   }

   /* Direct USER_DATA: compute the word offsets the front end registered with ac_add_arg(). */
   unsigned nb = 0, ns = 0;
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      if (sh->arg_meta[i].kind == AIR_ARG_BUFFER)
         nb++;
      else if (sh->arg_meta[i].kind == AIR_ARG_SCALAR)
         ns++;
   }
   unsigned bidx = 0, sidx = 0;
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      const air_arg_kind k = sh->arg_meta[i].kind;
      if (k != AIR_ARG_BUFFER && k != AIR_ARG_SCALAR)
         continue;
      if (out->n_arg_slots >= NULLARC_AIR_NIR_MAX_SLOTS)
         break;
      nullarc_air_nir_arg_slot *dst = &out->arg_slots[out->n_arg_slots++];
      if (k == AIR_ARG_BUFFER) {
         dst->kind = NULLARC_AIR_NIR_SLOT_BUFFER;
         dst->index = bidx;
         dst->offset = bidx * 2u;
         dst->size = 2u;
         bidx++;
      } else {
         dst->kind = NULLARC_AIR_NIR_SLOT_SCALAR;
         dst->index = sidx;
         dst->offset = nb * 2u + sidx;
         dst->size = 1u;
         sidx++;
      }
   }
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
   if (opts->struct_size != (uint32_t)sizeof *opts) {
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
   if (opts->flags != 0u) {
      copy_diag(out, "air_nir_compile: reserved flags must be 0");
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
   /* Fail-closed contract (Phase 7): standard dylib calls compile pure-buffer kernels only and reject
    * texture/sampler kernels by default. Test harnesses may opt in explicitly via NULLARC_AIR_NIR_ENABLE_TEXTURES=1
    * without modifying the versioned v1 C ABI or affecting live NVMTLDriver callers. */
   const char *tex_env = getenv("NULLARC_AIR_NIR_ENABLE_TEXTURES");
   if (tex_env && tex_env[0] == '1' && tex_env[1] == '\0')
      ai.flags |= AIR_NIR_OPT_ALLOW_TEXTURES;

   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &ai, &sh, diag, sizeof diag);
   if (rc != AIR_NIR_OK) {
      copy_diag(out, diag);
      return rc;
   }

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
   if (stats.uses_arg_buffer &&
       (stats.arg_buffer_bytes == 0 || stats.arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
        stats.user_sgpr != 2u)) {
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
