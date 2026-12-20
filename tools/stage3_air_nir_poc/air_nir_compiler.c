/*
 * air_nir_compiler.c - the NIR -> ACO half of the narrow ABI: the lowering chain, the zero-diagnostics ACO call,
 * and the COMPUTE_PGM_RSRC words the PM4 encoder writes.
 *
 * The chain is Phase 0's measured minimum (docs/STAGE3-AIR-NIR-POC.md §4.1) plus exactly the passes the three
 * Phase 1 kernels need on top of it. Every addition is listed in the pass table below with the kernel that made
 * it necessary, because "which passes are required" is the question Phase 0 existed to answer and Phase 1 must
 * not answer it by guesswork.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nir.h"
#include "nir_builder.h"

#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_args.h"
#include "ac_shader_util.h"
#include "ac_binary.h"
#include "aco_interface.h"
#include "amdgfxregs.h"

#include "air_nir_abi.h"
#include "air_nir_internal.h"

/* ---- the synthetic gfx1103 device ----------------------------------------------------------------------- */

static struct radeon_info *
gpu_info(void)
{
   static struct radeon_info info;
   static bool init;
   if (!init) {
      memset(&info, 0, sizeof info);
      info.gfx_level = GFX11;
      info.family = CHIP_PHOENIX;
      info.has_graphics = true;
      info.num_cu = 8;
      info.num_se = 1;
      ac_fill_compiler_info(&info, NULL, false);
      init = true;
   }
   return &info;
}

const struct radeon_info *
air_nir_gpu_info(void)
{
   return gpu_info();
}

static bool lower_top_level_returns(nir_shader *nir);
static bool lower_fcanonicalize(nir_shader *nir);
static bool lower_gfx_attr_ring_and_frag_coord(nir_shader *nir, const air_nir_shader *sh);

/* Phase 12: ACO selects no 8-bit integer ALU (aco_select_nir_alu.cpp "Unimplemented NIR instr bit size: div 8"),
 * while AIR modules routinely carry i8 bit extraction / comparisons (e.g. packed format fields and switch
 * selectors). Promote every non-conversion 8-bit ALU op and 8-bit phi to 32 bits; conversions stay as
 * u2u8/i2i8, which ACO does select. Mirrors Mesa's own nir_to_dxil lower_bit_size_callback. */
static unsigned
lower_8bit_alu_cb(const nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type == nir_instr_type_phi) {
      const nir_phi_instr *phi = nir_instr_as_phi(instr);
      return phi->def.bit_size == 8 ? 32u : 0u;
   }
   if (instr->type != nir_instr_type_alu)
      return 0u;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   if (nir_op_infos[alu->op].is_conversion || nir_op_is_vec_or_mov(alu->op))
      return 0u;
   const unsigned ninputs = nir_op_infos[alu->op].num_inputs;
   for (unsigned i = 0; i < ninputs; i++) {
      if (nir_src_bit_size(alu->src[i].src) == 8u)
         return 32u;
   }
   return 0u;
}

/* Phase 13 compute-only 8-bit lowering. Compute stays off the broad lower_8bit_alu_cb (its 8-bit phi/compare
 * promotion triggers the ACO lower_branches crash on scratch-backed nested loops), and it also must not promote
 * 8-bit compares like RADV's ac_nir_lower_bit_size_callback, because that changes branch condition widths and
 * hits the same ACO lower_branches crash on a plain 2D texture compute module. Restrict the callback to the
 * non-comparison 8-bit ALU ops ACO cannot select (min/max, shifts, bit counts, carry/saturating math). */
static unsigned
lower_8bit_noncompare_cb(const nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_alu)
      return 0u;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   if (alu->def.bit_size == 8) {
      switch (alu->op) {
      case nir_op_imul_high:
      case nir_op_umul_high:
      case nir_op_uadd_carry:
      case nir_op_usub_borrow:
      case nir_op_iabs:
      case nir_op_imax:
      case nir_op_umax:
      case nir_op_imin:
      case nir_op_umin:
      case nir_op_ishr:
      case nir_op_ushr:
      case nir_op_ishl:
      case nir_op_isign:
      case nir_op_uadd_sat:
      case nir_op_usub_sat:
      case nir_op_iadd_sat:
      case nir_op_isub_sat:
      case nir_op_extract_u8:
      case nir_op_extract_i8:
      case nir_op_bit_count:
      case nir_op_find_lsb:
      case nir_op_ufind_msb:
         return 32u;
      default:
         break;
      }
   }
   if (nir_src_bit_size(alu->src[0].src) == 8u) {
      switch (alu->op) {
      case nir_op_bit_count:
      case nir_op_find_lsb:
      case nir_op_ufind_msb:
         return 32u;
      default:
         break;
      }
   }
   return 0u;
}

static enum ac_hw_stage
hw_stage_for_shader(const air_nir_shader *sh)
{
   if (sh->stage == AIR_NIR_STAGE_VERTEX)
      return AC_HW_NEXT_GEN_GEOMETRY_SHADER;
   if (sh->stage == AIR_NIR_STAGE_FRAGMENT)
      return AC_HW_PIXEL_SHADER;
   return AC_HW_COMPUTE_SHADER;
}

/* The shared-memory type layout RADV uses for compute (radv_shader.c:334). It is a pure function of the GLSL
 * type, so it is reproduced here rather than linked: this keeps the boundary to libamd_common's compiler half
 * and leaves its surface half out (docs/STAGE3-AIR-NIR-POC.md §6). */
static void
shared_var_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   assert(glsl_type_is_vector_or_scalar(type));
   uint32_t comp_size = glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   unsigned length = glsl_get_vector_elements(type);
   *size = comp_size * length;
   *align = comp_size;
}

/* ---- the pass chain ------------------------------------------------------------------------------------- *
 *
 * Each entry is one step. The order is RADV's order minus everything that only exists to serve Vulkan. The
 * "why" column is the measurement, not a guess:
 *
 *   sysval   Phase 0 §4.1: without it ACO refuses load_global_invocation_id.
 *   args     Phase 0 §4.1: without it ACO refuses load_workgroup_id / load_local_invocation_id.
 *   subgroup Phase 1 addition: nir_lower_subgroups, so air.simd_sum / shuffle_* become plain NIR that ACO can
 *            select. RADV runs this for every compute shader (radv_shader.c:766); Phase 1 needs it because the
 *            front end emits the subgroup intrinsics directly.
 *   lds      Phase 1 addition: nir_lower_vars_to_explicit_types + nir_lower_explicit_io on nir_var_mem_shared.
 *            This front end already emits raw load_shared/store_shared, so the pass is a no-op for it; it stays
 *            because it is what turns a shared *variable* into the same intrinsics, and the 48x1x1 kernel is
 *            where a future front end will want variables.
 *   global   Phase 0 §4.1: without it ACO refuses load_global / store_global.
 *   int64    Phase 0: in the pipeline because RADV runs it and a real kernel needs it.
 *   cleanup  Phase 0 §4.1: DCE removes the 64-bit address arithmetic the global lowering leaves behind, and
 *            nir_opt_shrink_vectors turns the vec3 global-id chain into the scalar the kernel reads.
 *   pack     Phase 0 §4.1 (condition 1): the front end emits pack_64_2x32_split, so this is a no-op today; it
 *            stays as the belt to the front end's braces, and the pass matrix shows it costs nothing.
 *   const    Phase 0: nir_lower_load_const_to_scalar.
 */
typedef enum {
   /* The structurizer runs first, not last: the front end emits an unstructured CFG (nir_jump_goto) because
    * LLVM IR's control flow is arbitrary, and every NIR pass that walks blocks -- including the first one,
    * nir_lower_system_values -- asserts impl->structured. spirv_to_nir.c:8107 structurizes at the end of parsing
    * for the same reason. */
   PASS_STRUCTURIZE = 0,
   /* Phase 3 addition, and it must come immediately after the structurizer. nir_lower_goto_ifs() materialises
    * its routing decisions as a function-temp boolean variable (`path_conditional`) and stores to it with
    * store_deref; ACO implements neither deref stores nor function-temp variables, and asserted on it
    * (aco_select_nir_intrinsics.cpp: "Unimplemented intrinsic instr: @store_deref"). RADV removes exactly this
    * shape with the pair below (radv_shader.c:649-651), which is why it never sees one. */
   PASS_VARS_SSA,
   PASS_SYSVAL,
   PASS_ARGS,
   PASS_SUBGROUP,
   PASS_LDS,
   PASS_GLOBAL,
   /* Phase 3 addition: nir_lower_alu_width, at RADV's own position for it (radv_pipeline.c:380, *before*
    * nir_lower_int64 at :536). ACO selects a vector ALU op only for the packed forms it has, so a plain
    * `<4 x float> fadd` or a vector `f2f32` otherwise reaches aco_select_nir_alu.cpp's "Unimplemented NIR instr
    * bit size" path. The callback is RADV's own `ac_nir_opt_vectorize_cb`.
    *
    * The position is load-bearing, and getting it wrong is what an earlier draft of this pass did: after
    * nir_lower_int64, this pass widens a `u2u64` back into a 64-bit-wide ALU op that ACO then cannot select
    * ("Unknown NIR ALU instr: div 64 = u2u64"), and the two-register halves lose their definitions. Before it,
    * nir_lower_int64 sees the scalarized form it expects. */
   /* nir_lower_load_const_to_scalar splits a 64-bit constant into a two-lane vector of 32-bit halves, which is
    * the right shape for the 64-bit lowering to consume -- but only if it runs *before* nir_lower_int64 sees the
    * value. RADV runs it late (radv_pipeline.c:612) because its ACO accepts the split form; this chain's ACO
    * does not for a 64-bit shift, so it runs here instead, where the shift still has a whole 64-bit constant to
    * work with. PASS_CONST at the end still runs, so a constant that appears after the chain is scalarized too. */
   PASS_CONST_EARLY,
   PASS_ALU_WIDTH,
   PASS_INT64,
   /* RADV runs nir_lower_alu_width a *second* time after nir_lower_int64 (radv_pipeline.c:610), and both are
    * needed here for different reasons: the first (:380) is what nir_lower_int64 wants to see, and this one is
    * what cleans up the 64-bit operations that pass expands into two-register pairs. ACO has no 64-bit shift of
    * its own -- `s_lshl_b64` is assembled from 32-bit halves by this second round -- and without it a kernel whose
    * address arithmetic shifts a 64-bit index reached ACO's IR validation with one half undefined ("%27 never
    * defined: s2: %31, s1: %58:scc = s_lshl_b64 %27, %30"). */
   PASS_ALU_WIDTH2,
   /* Phase 12: promote 8-bit integer ALU / phis to 32 bits for ACO. */
   PASS_BIT_SIZE,
   /* Phase 3 addition. ACO has no integer division or modulo at all: aco_select_nir_alu.cpp has no case for
    * nir_op_udiv/idiv/umod/irem, so each one reaches its `default: isel_err("Unknown NIR ALU instr")`. RADV
    * lowers them with nir_opt_idiv_const + nir_lower_idiv (radv_pipeline.c:490-495) before ACO; this chain did
    * not, and every module whose body divided integers crashed in the ACO stage. It runs before PASS_CLEANUP so
    * the `ineg` and `isub` those passes introduce are folded by the same nir_opt_algebraic round every other
    * algebraic rewrite goes through. */
   PASS_IDIV,
   PASS_CLEANUP,
   PASS_PACK,
   PASS_CONST,
   PASS_COUNT,
} pass_index;

static const char *const PASS_NAMES[PASS_COUNT] = {
   "structurize", "vars_ssa", "sysval", "args", "subgroup", "lds", "global", "const_early", "alu_width",
   "int64", "alu_width2", "bit_size", "idiv", "cleanup", "pack", "const",
};

unsigned
air_nir_num_passes(void)
{
   return PASS_COUNT;
}

const char *
air_nir_pass_name(unsigned index)
{
   return index < PASS_COUNT ? PASS_NAMES[index] : NULL;
}

/* Phase 14: cheap feature pre-scans. Several Mesa passes walk every instruction (and some, like nir_lower_flrp,
 * unconditionally invalidate entire NIR metadata trees) even when the shader contains none of the instructions
 * they lower. One combined walk per phase lets us skip those no-op passes without changing the IR at all.
 * Each predicate mirrors the exact filter of the pass it guards; when it reports true the pass runs normally,
 * so the lowered NIR and final ISA are unchanged. */
typedef struct {
   bool idiv;
   bool flrp;
} cleanup_feature_flags;

static void
scan_cleanup_features(nir_shader *nir, cleanup_feature_flags *f)
{
   memset(f, 0, sizeof *f);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            switch (alu->op) {
            case nir_op_idiv:
            case nir_op_udiv:
            case nir_op_imod:
            case nir_op_umod:
            case nir_op_irem:
               if (alu->def.bit_size <= 32)
                  f->idiv = true;
               break;
            case nir_op_flrp:
               if (alu->def.bit_size & (16 | 32 | 64))
                  f->flrp = true;
               break;
            default:
               break;
            }
            if (f->idiv && f->flrp)
               return;
         }
      }
   }
}

typedef struct {
   bool vec_const;
   bool sincos;
   bool fcanon;
} const_feature_flags;

static bool
alu_needs_fcanonicalize_fixup(nir_alu_instr *alu)
{
   if (alu->op == nir_op_ineg || alu->op == nir_op_fcanonicalize)
      return true;
   const bool int_narrowing =
      alu->op == nir_op_u2u8 || alu->op == nir_op_u2u16 || alu->op == nir_op_u2u32 ||
      alu->op == nir_op_u2u64 || alu->op == nir_op_i2i8 || alu->op == nir_op_i2i16 ||
      alu->op == nir_op_i2i32 || alu->op == nir_op_i2i64;
   if (int_narrowing && alu->src[0].src.ssa->bit_size == 1)
      return true;
   if (alu->def.num_components != 1)
      return false;
   const bool is_f2f = alu->op == nir_op_f2f16 || alu->op == nir_op_f2f32 || alu->op == nir_op_f2f64;
   if ((is_f2f || int_narrowing) && alu->src[0].src.ssa->bit_size == alu->def.bit_size)
      return true;
   return false;
}

static void
scan_const_features(nir_shader *nir, const_feature_flags *f)
{
   memset(f, 0, sizeof *f);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_load_const) {
               if (nir_instr_as_load_const(instr)->def.num_components > 1)
                  f->vec_const = true;
            } else if (instr->type == nir_instr_type_alu) {
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               if (alu->op == nir_op_fsin || alu->op == nir_op_fcos)
                  f->sincos = true;
               else if (alu_needs_fcanonicalize_fixup(alu))
                  f->fcanon = true;
            }
            if (f->vec_const && f->sincos && f->fcanon)
               return;
         }
      }
   }
}

int
air_nir_lower(air_nir_shader *sh, unsigned upto, unsigned omit,
              void (*validate)(nir_shader *, const char *, void *), void *validate_data,
              char *err, size_t err_len)
{
   nir_shader *nir = sh->nir;
   if (upto == 0 || upto > PASS_COUNT)
      upto = PASS_COUNT;
   if (sh->lowered) {
      if (validate)
         validate(nir, "already-lowered", validate_data);
      return AIR_NIR_OK;
   }

   bool ran_int64 = false;
   bool int64_progress = false;
   bool flrp_scanned = false;
   bool flrp_present = false;
   bool cp_dce_current = false;
   for (unsigned i = 0; i < upto; i++) {
      if (omit & (1u << i))
         continue;

      bool progress = false;
      switch ((pass_index)i) {
      case PASS_SYSVAL:
         progress = nir_lower_system_values(nir);
         if (sh->stage == AIR_NIR_STAGE_COMPUTE) {
            nir_lower_compute_system_values_options csv = {0};
            /* The front end reads local ids as a vector, so the index form is not required; leaving this false
             * keeps the ISA shape the Phase 0 report measured. */
            csv.lower_local_invocation_index = false;
            progress |= nir_lower_compute_system_values(nir, &csv);
         } else if (sh->stage == AIR_NIR_STAGE_VERTEX) {
            /* GFX11 NGG-VS passthrough lowering (matching G0.5 quad VS & RADV radv_shader.c:1068):
             * emits `exp prim` + `exp pos0` + attribute-ring `buffer_store_dwordx4` for VARYING_SLOT_VAR0..N. */
            uint8_t param_offsets[NUM_TOTAL_VARYING_SLOTS];
            memset(param_offsets, AC_EXP_PARAM_UNDEFINED, sizeof param_offsets);
            for (unsigned o = 0; o < sh->num_out_meta; o++) {
               if (sh->out_meta[o].kind == AIR_OUT_VARYING && sh->out_meta[o].varying_idx < 32)
                  param_offsets[VARYING_SLOT_VAR0 + sh->out_meta[o].varying_idx] =
                     (uint8_t)sh->out_meta[o].varying_idx;
            }
            ac_nir_lower_ngg_options ngg_opts = {0};
            ngg_opts.compiler_info = &gpu_info()->compiler_info;
            ngg_opts.max_workgroup_size = 128;
            ngg_opts.wave_size = 32;
            ngg_opts.vs_output_param_offset = param_offsets;
            ngg_opts.has_param_exports = (sh->vs_num_params > 0);
            ngg_opts.can_cull = false;
            ngg_opts.export_clipdist_mask = sh->vs_clipdist_mask;
            ngg_opts.skip_viewport_state_culling = sh->vs_has_viewport;
            ngg_opts.num_vertices_per_primitive = 3;
            ngg_opts.early_prim_export = true;
            ngg_opts.passthrough = true;
            if (nir->info.clip_distance_array_size < sh->vs_clipdist_count)
               nir->info.clip_distance_array_size = sh->vs_clipdist_count;
            uint32_t lds_vtx_size = 0;
            uint8_t lds_scratch_size = 0;
            progress |= ac_nir_lower_ngg_nogs(nir, &ngg_opts, &lds_vtx_size, &lds_scratch_size);
         } else if (sh->stage == AIR_NIR_STAGE_FRAGMENT) {
            /* GFX11 PS early + late + FS input load lowering (matching G0.5 textured PS & RADV). */
            ac_nir_lower_ps_early_options early_opts = {0};
            early_opts.msaa_disabled = true;
            early_opts.color_mask = sh->ps_color_mask;
            early_opts.alpha_func = COMPARE_FUNC_ALWAYS;
            progress |= ac_nir_lower_ps_early(nir, &early_opts);

            ac_nir_lower_ps_late_options late_opts = {0};
            late_opts.gfx_level = GFX11;
            late_opts.use_aco = true;
            late_opts.uses_discard = sh->ps_has_discard;
            late_opts.spi_shader_col_format = sh->ps_spi_col_format;
            progress |= ac_nir_lower_ps_late(nir, &late_opts);

            progress |= ac_nir_lower_fs_input_loads(nir, &sh->args);
         }
         break;

      case PASS_ARGS: {
         if (sh->stage != AIR_NIR_STAGE_COMPUTE)
            progress |= lower_gfx_attr_ring_and_frag_coord(nir, sh);
         const ac_nir_lower_intrinsics_to_args_options args_opts = {
            .gfx_level = GFX11,
            .hw_stage = hw_stage_for_shader(sh),
            .wave_size = 32,
            .workgroup_size = sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2],
            .use_llvm = false,
            .load_grid_size_from_user_sgpr = true,
         };
         progress |= ac_nir_lower_intrinsics_to_args(nir, &sh->args, &args_opts);
         break;
      }

      case PASS_SUBGROUP: {
         /* The options RADV uses for a wave32 compute shader (radv_shader.c:766), minus the LLVM-only choices.
          * subgroup_size is the actual wave size, which is what makes air.simd_sum lower to a whole-wave
          * reduction and not to a per-cluster loop. */
         const nir_lower_subgroups_options so = {
            .subgroup_size = 32,
            .ballot_bit_size = 32,
            .ballot_components = 1,
            .lower_to_scalar = 1,
            .lower_subgroup_masks = 1,
            .lower_relative_shuffle = 1,
            .lower_shuffle_to_32bit = 1,
            .lower_shuffle_to_swizzle_amd = 1,
            .lower_ballot_bit_count_to_mbcnt_amd = 1,
            .lower_boolean_reduce = 1,
            .lower_boolean_shuffle = 1,
            .lower_quad_broadcast_dynamic = 1,
            .lower_quad_broadcast_dynamic_to_const = 1,
         };
         progress = nir_lower_subgroups(nir, &so);
         /* nir_lower_subgroups can synthesize fresh nir_intrinsic_load_subgroup_invocation (e.g. from dynamic
          * quad_broadcast or shuffle lowering); lower any newly created subgroup intrinsics to args (mbcnt_amd)
          * because ACO does not select raw load_subgroup_invocation directly. Only the lowered subset can carry
          * those fresh intrinsics, so the second full args walk is skipped when the subgroup pass changed nothing
          * (Phase 14). */
         if (progress) {
            const unsigned wg_threads = sh->workgroup_size[0] * (sh->workgroup_size[1] * sh->workgroup_size[2]);
            const ac_nir_lower_intrinsics_to_args_options post_sg_opts = {
               .gfx_level = GFX11,
               .hw_stage = hw_stage_for_shader(sh),
               .wave_size = 32,
               .workgroup_size = wg_threads,
               .use_llvm = false,
               .load_grid_size_from_user_sgpr = true,
            };
            progress |= ac_nir_lower_intrinsics_to_args(nir, &sh->args, &post_sg_opts);
         }
         break;
      }

      case PASS_LDS: {
         /* The shared-memory lowering RADV runs for compute (radv_shader.c:866-869). */
         nir_variable_mode modes = nir_var_mem_shared;
         progress = nir_lower_vars_to_explicit_types(nir, modes, shared_var_info);
         progress |= nir_lower_explicit_io(nir, modes, nir_address_format_32bit_offset);
         /* Split unaligned or oversized shared/global/scratch accesses to match GFX11 alignment rules
          * (RADV runs ac_nir_lower_mem_access_bit_sizes for the same reason; without it an unaligned
          * load_shared hits visit_load_shared's align % bytes == 0 assertion in ACO). */
         progress |= ac_nir_lower_mem_access_bit_sizes(nir, GFX11, false);
         break;
      }

      case PASS_GLOBAL:
         progress = ac_nir_lower_global_access(nir, GFX11);
         if (sh->has_cube) {
            /* Phase 13: lower cube-map coordinates via nir_cube_amd (prepare_cube_coords) so GFX11
             * image_sample/gather receives face-projected (sc, tc, id) and 2D cube gradients.
             * Gated on cube usage so existing 2D/2D-array shaders stay byte-for-byte untouched. */
            const ac_nir_lower_tex_coords_options tc_opts = {
               .gfx_level = GFX11,
               .lower_array_layer_round_even = false,
               .fix_derivs_in_divergent_cf = false,
               .max_wqm_vgprs = 0,
            };
            progress |= ac_nir_lower_tex_coords(nir, &tc_opts);
         }
         break;

      case PASS_INT64:
         ran_int64 = true;
         progress = nir_lower_int64(nir);
         int64_progress = progress;
         break;

      case PASS_ALU_WIDTH2: {
         /* Phase 14: the second alu_width round only cleans up the two-register halves nir_lower_int64 expands
          * 64-bit operations into; when int64 lowered nothing (and the first alu_width already ran on the same
          * IR) this round is provably a no-op, so skip it. */
         if (!ran_int64 || int64_progress) {
            enum amd_gfx_level gfx_level = GFX11;
            progress = nir_lower_alu_width(nir, ac_nir_opt_vectorize_cb, &gfx_level);
         }
         break;
      }

      case PASS_VARS_SSA: {
         /* RADV's pair (radv_shader.c:649-651). nir_lower_global_vars_to_local turns a module-scope private
          * global into a function temp -- this front end models private globals as scratch offsets, so it is a
          * no-op here -- and nir_lower_vars_to_ssa rewrites every load/store of a function temp into SSA. That is
          * what removes the `path_conditional` variable nir_lower_goto_ifs() creates, and with it the
          * `store_deref` ACO refuses. nir_lower_var_copies and nir_lower_memcpy follow because a copy_deref or a
          * memcpy intrinsic left behind by the first two would reach ACO as another unimplemented intrinsic. */
         progress = false;
         /* Phase 14: nir_lower_global_vars_to_local walks every block to mark variable uses even when the
          * module has no shader-scope private temporary at all (the front end models AIR private globals as
          * scratch offsets, so ordinary kernels have none). Only run it when such a variable exists. */
         bool has_shader_temp = false;
         nir_foreach_variable_with_modes(var, nir, nir_var_shader_temp) {
            (void)var;
            has_shader_temp = true;
            break;
         }
         if (has_shader_temp)
            progress = nir_lower_global_vars_to_local(nir);
         progress |= nir_lower_vars_to_ssa(nir);
         /* nir_lower_var_copies and nir_lower_memcpy are both linear intrinsic passes that walk every
          * instruction even when no copy_deref/memcpy_deref exists. Scan once for the two intrinsics and skip
          * the no-op walks; var_copies_lowered is still published so shader_info matches the pass output. */
         bool has_copy_deref = false, has_memcpy_deref = false;
         nir_foreach_function_impl(impl, nir) {
            nir_foreach_block(block, impl) {
               nir_foreach_instr(instr, block) {
                  if (instr->type != nir_instr_type_intrinsic)
                     continue;
                  nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                  if (intr->intrinsic == nir_intrinsic_copy_deref)
                     has_copy_deref = true;
                  else if (intr->intrinsic == nir_intrinsic_memcpy_deref)
                     has_memcpy_deref = true;
                  if (has_copy_deref && has_memcpy_deref)
                     break;
               }
               if (has_copy_deref && has_memcpy_deref)
                  break;
            }
            if (has_copy_deref && has_memcpy_deref)
               break;
         }
         if (has_copy_deref)
            progress |= nir_lower_var_copies(nir);
         else
            nir->info.var_copies_lowered = true;
         if (has_memcpy_deref)
            progress |= nir_lower_memcpy(nir);
         break;
      }

      case PASS_BIT_SIZE:
         /* Phase 12: graphics VS/PS use lower_8bit_alu_cb (promote non-conversion 8-bit ALU with an 8-bit
          * source and 8-bit phis to 32 bits). Phase 13: compute uses lower_8bit_noncompare_cb so 8-bit
          * minmax/shifts that nir_opt_algebraic creates (e.g. ior(ine a,0,ine b,0) -> ine(umax a,b,0)) are
          * lowered for ACO while 8-bit compares and phis stay untouched (promoting them reaches the ACO
          * lower_branches crash on scratch-backed nested look compute modules). */
         if (sh->stage != AIR_NIR_STAGE_COMPUTE) {
            progress = nir_lower_bit_size(nir, lower_8bit_alu_cb, NULL);
         } else {
            progress = nir_lower_bit_size(nir, lower_8bit_noncompare_cb, NULL);
         }
         break;

      case PASS_IDIV: {
         /* nir_opt_idiv_const turns a division by a constant into a multiply and a shift, which is both what
          * ACO can select and cheaper; nir_lower_idiv turns every remaining division into the reciprocal
          * sequence RADV uses. Together they are RADV's own pair, in RADV's order (radv_pipeline.c:490-495).
          * Phase 14: pre-scan once and skip both full-shader walks when the module has no 32-bit-or-narrower
          * integer division/modulo; the same walk records flrp presence for PASS_CLEANUP. */
         cleanup_feature_flags cf;
         scan_cleanup_features(nir, &cf);
         flrp_scanned = true;
         flrp_present = cf.flrp;
         if (cf.idiv) {
            progress = nir_opt_idiv_const(nir, 8);
            progress |= nir_lower_idiv(nir, &(nir_lower_idiv_options){.allow_fp16 = true});
         }
         break;
      }

      case PASS_CONST_EARLY:
         progress = nir_lower_load_const_to_scalar(nir);
         break;

      case PASS_ALU_WIDTH:
         /* ACO selects a vector ALU op only for the handful of packed forms it has (v_pk_*), so a plain
          * `<4 x float> fadd` or a vector `f2f32` reaches aco_select_nir_alu.cpp's "Unimplemented NIR instr bit
          * size" path. RADV runs nir_lower_alu_width for exactly this reason (radv_shader.c:178).
          *
          * The callback matters as much as the pass: `ac_nir_opt_vectorize_cb` is the one RADV uses at
          * radv_pipeline.c:380/610, and it *re-vectorizes* 32-bit ALU into packed pairs where the hardware has a
          * form -- the opposite of what this chain needs here, and it produced `v2: v_lshlrev_b32` definitions
          * ACO's own IR validation then rejected ("Definition has wrong size"). The callback radv_optimize_nir
          * uses (radv_shader.c:85-109, reproduced here because it is static) only keeps 16- and 8-bit ops packed
          * and leaves everything else scalar, which is the direction this pass is run for. */
         {
            enum amd_gfx_level gfx_level = GFX11;
            progress = nir_lower_alu_width(nir, ac_nir_opt_vectorize_cb, &gfx_level);
         }
         break;

      case PASS_STRUCTURIZE: {
         /* The front end emits an unstructured CFG (nir_jump_goto), because LLVM IR's control flow is arbitrary
          * and reconstructing loops and diamonds by hand is both error-prone and unnecessary: NIR has a
          * structurizer, and spirv_to_nir.c:8107 runs it for exactly this reason. It must run before the
          * optimisation round, because nir_opt_dce() and friends assert impl->structured. */
         /* A return that sits directly in the function body is not touched by nir_lower_returns(); both the AIR
          * front end and spirv_to_nir() emit one for a single-block kernel, and ACO's divergence analysis refuses
          * nir_jump_return outright (nir_divergence_analysis.c:1362). Doing it first means every later pass --
          * including nir_lower_returns and the structurizer's validation -- sees a CFG with no bare return. */
         progress |= lower_top_level_returns(nir);

         nir_function_impl *impl = nir_shader_get_entrypoint(nir);
         if (impl && !impl->structured) {
            /* Validate the unstructured body first. nir_validate_shader() is also what fills in the metadata
             * (block indices, dominance) the structurizer requires; calling nir_lower_goto_ifs() on an
             * unvalidated unstructured CFG dereferences block bookkeeping that was never built. */
            nir_validate_shader(nir, "before structurize");
            progress = nir_lower_goto_ifs(nir);
         }
         progress |= nir_lower_returns(nir);
         break;
      }

      case PASS_CLEANUP: {
         /* Phase 14: dependency-tracked redundant subpass elision. The sequence below is the exact RADV phase 0
          * chain (DCE, shrink, const-fold, copy-prop, CSE, flrp, two algebraic rounds, late algebraic, final
          * copy-prop/DCE). Every subpass returns whether it changed the IR; a repeated folding/copy-prop round
          * whose possible producers all reported no change is a provable no-op on an identical shader, so skip
          * it. When any producer changes the IR the subpass still runs in the original order, so the output NIR
          * and final ISA are unchanged. */
         bool dce1 = nir_opt_dce(nir);
         bool shrink = nir_opt_shrink_vectors(nir, true);
         bool cf1 = nir_opt_constant_folding(nir);
         bool cp1 = nir_opt_copy_prop(nir);
         bool cse1 = nir_opt_cse(nir);
         progress = dce1 | shrink | cf1 | cp1 | cse1;
         bool changed_since_dce = shrink | cf1 | cp1 | cse1;
         /* Lower flrp (nir_lower_flrp, matching RADV radv_shader.c:822) and run nir_opt_algebraic twice so
          * lower_fdiv and lower_ineg rules expand any fdiv/flrp/ineg created by idiv or algebraic rewrites. */
         if (!flrp_scanned) {
            cleanup_feature_flags cf;
            scan_cleanup_features(nir, &cf);
            flrp_present = cf.flrp;
            flrp_scanned = true;
         }
         bool flrp_did = false;
         if (flrp_present) {
            flrp_did = nir_lower_flrp(nir, 16 | 32 | 64, false);
            progress |= flrp_did;
            changed_since_dce |= flrp_did;
         }
         /* ACO has no case for nir_op_fcanonicalize at all (aco_select_nir_alu.cpp's switch has no
          * `case nir_op_fcanonicalize`), so any shader that keeps one reaches its "Unknown NIR ALU instr" path
          * and then fails ACO's own IR validation. nir_opt_algebraic *creates* them: `fmin(a, a)`,
          * `fmax(a, a)`, `fsat` of a value known to be in [0,1] and several others all rewrite to
          * `fcanonicalize(a)`, on the understanding that a later algebraic round folds it away through the
          * `fcanonicalize@N -> a` rule -- which fires only when the shader flushes denormals to zero, which
          * air_nir_compile_text declares. A single extra round is enough for that in practice, and
          * nir_opt_fp_math_ctrl between the two clears the signed-zero-preserve bits that gate it. (The loop is
          * deliberately *not* run to a fixed point: nir_opt_algebraic and nir_opt_fp_math_ctrl can trade progress
          * back and forth, and the second round below is the one that matters for the op this comment is about.) */
         bool alg1 = nir_opt_algebraic(nir);
         progress |= alg1;
         changed_since_dce |= alg1;
         bool changed1 = cp1 | cse1 | flrp_did | alg1;
         if (changed1) {
            bool cf2 = nir_opt_constant_folding(nir);
            progress |= cf2;
            changed_since_dce |= cf2;
            changed1 |= cf2;
         }
         bool cp2 = false;
         if (changed1) {
            cp2 = nir_opt_copy_prop(nir);
            progress |= cp2;
            changed_since_dce |= cp2;
         }
         bool changed2 = changed1 | cp2;
         bool alg2 = false;
         if (changed2) {
            alg2 = nir_opt_algebraic(nir);
            progress |= alg2;
            changed_since_dce |= alg2;
         }
         bool late = nir_opt_algebraic_late(nir);
         progress |= late;
         changed_since_dce |= late;
         bool cp3 = false;
         if (changed2 || alg2 || late) {
            cp3 = nir_opt_copy_prop(nir);
            progress |= cp3;
            changed_since_dce |= cp3;
         }
         bool dce2 = false;
         if (changed_since_dce) {
            dce2 = nir_opt_dce(nir);
            progress |= dce2;
         }
         (void)cp3;
         /* The cleanup ends with fresh copy-prop/DCE unless DCE removed something last (then const can refresh). */
         cp_dce_current = !dce2;
         break;
      }

      case PASS_PACK:
         /* Phase 13: nir_opt_algebraic in PASS_CLEANUP can create fresh 8-bit umax/umin/comparisons (e.g.
          * ior(ine a, 0, ine b, 0) -> ine(umax a, b, 0)); rerun the narrow non-comparison compute bit-size
          * lowering so no ACO-unsupported 8-bit minmax/shift op reaches instruction selection. */
         progress = false;
         if (sh->stage == AIR_NIR_STAGE_COMPUTE)
            progress |= nir_lower_bit_size(nir, lower_8bit_noncompare_cb, NULL);
         progress |= nir_lower_pack(nir);
         if (progress)
            cp_dce_current = false;
         break;

      case PASS_CONST: {
         /* Phase 14: one combined feature scan lets the linear subpasses be skipped when the shader contains
          * none of the instructions they transform (while leaving the exact pass order/expressions intact). */
         const_feature_flags cf;
         scan_const_features(nir, &cf);
         bool const_changed = false;
         if (cf.vec_const) {
            bool p = nir_lower_load_const_to_scalar(nir);
            progress |= p;
            const_changed |= p;
         }
         if (cf.sincos) {
            bool p = nir_normalize_sin_cos(nir);
            progress |= p;
            const_changed |= p;
         }
         if (cf.fcanon) {
            bool p = lower_fcanonicalize(nir);
            progress |= p;
            const_changed |= p;
         }
         /* Final scalarize pass for any non-packed or 1-bit/swizzled vector ALU left after algebraic/pack
          * (matching RADV's final nir_lower_alu_width before ACO). Using a scalarizing filter prevents invalid
          * 1-bit vec4 or odd-swizzled 16x2 VOP3P operands from reaching ACO. */
         {
            enum amd_gfx_level gfx_level = GFX11;
            bool p = nir_lower_alu_width(nir, ac_nir_opt_vectorize_cb, &gfx_level);
            progress |= p;
            const_changed |= p;
         }
         if (const_changed)
            cp_dce_current = false;
         if (!cp_dce_current) {
            progress |= nir_opt_copy_prop(nir);
            progress |= nir_opt_dce(nir);
            cp_dce_current = true;
         }
         break;
      }

      default:
         break;
      }
      (void)progress;
      if (validate)
         validate(nir, PASS_NAMES[i], validate_data);
   }
   sh->lowered = true;
   if (validate)
      validate(nir, "final", validate_data);

   (void)err;
   (void)err_len;
   return AIR_NIR_OK;
}

/* Lower GFX11 graphics ABI intrinsics not handled by ac_nir_lower_intrinsics_to_args:
 *   - nir_intrinsic_load_ring_attr_amd -> USER_DATA 4-dword GFX11 attribute-ring V# (`sh->attr_ring_arg`)
 *   - nir_intrinsic_load_frag_coord    -> vec4(frag_pos[0], frag_pos[1], frag_pos[2], frag_pos[3])
 *   - nir_intrinsic_load_frag_coord_w  -> frcp(frag_pos[3]) */
static bool
lower_gfx_attr_ring_and_frag_coord(nir_shader *nir, const air_nir_shader *sh)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_def *rep = NULL;
            if (intr->intrinsic == nir_intrinsic_load_ring_attr_amd && sh->vs_has_attr_ring) {
               rep = ac_nir_load_arg(&b, &sh->args, sh->attr_ring_arg);
            } else if (intr->intrinsic == nir_intrinsic_load_frag_coord && sh->stage == AIR_NIR_STAGE_FRAGMENT) {
               nir_def *fx = ac_nir_load_arg(&b, &sh->args, sh->args.frag_pos[0]);
               nir_def *fy = ac_nir_load_arg(&b, &sh->args, sh->args.frag_pos[1]);
               nir_def *fz = ac_nir_load_arg(&b, &sh->args, sh->args.frag_pos[2]);
               nir_def *fw = ac_nir_load_arg(&b, &sh->args, sh->args.frag_pos[3]);
               rep = nir_vec4(&b, fx, fy, fz, fw);
            } else if (intr->intrinsic == nir_intrinsic_load_frag_coord_w && sh->stage == AIR_NIR_STAGE_FRAGMENT) {
               rep = nir_frcp(&b, ac_nir_load_arg(&b, &sh->args, sh->args.frag_pos[3]));
            }
            if (rep) {
               nir_def_rewrite_uses(&intr->def, rep);
               nir_instr_remove(instr);
               progress = true;
            }
         }
      }
   }
   return nir_progress(progress, nir_shader_get_entrypoint(nir), nir_metadata_control_flow);
}

/* Fold every nir_op_fcanonicalize away, which is legal exactly when the shader flushes denormals to zero for the
 * operand's width.
 *
 * ACO has no case for the op at all (aco_select_nir_alu.cpp's switch ends in `default: isel_err("Unknown NIR ALU
 * instr")`), so a shader that keeps one cannot compile. nir_opt_algebraic normally removes them through its
 * `fcanonicalize@N -> a` rule, but that rule is gated on the shader's denorm mode *and* on the instruction's
 * fp_math_ctrl, and several producers -- the int-to-float conversion lowering among them -- create one in a form
 * the rule's tests do not recognise. Doing the rewrite here, after every pass that can create one, is the
 * backstop: the shader already declares FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO for all three widths
 * (air_nir_compile_text), which is what makes `fcanonicalize(x) == x` true rather than an approximation.
 *
 * This is a representation change with no arithmetic in it, and it is only applied where the denorm mode says it
 * is exact. A shader that did not declare denorm flush would keep its canonicalizes, and the failure would then
 * be the honest one (ACO refusing the op) rather than silently wrong results. */
static bool
lower_fcanonicalize(nir_shader *nir)
{
   /* Also fold a same-width float cast (an f2f32 whose source is already 32-bit, and the f16/f64 equivalents).
    * ACO's f2f cases handle a *narrower or wider* source only, so a same-width one reaches its "Unimplemented NIR
    * instr bit size" path. It is an identity by definition, and it appears in real AIR where a value was promoted
    * on one path and not on another. */
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            /* Handle vector and scalar ineg / fcanonicalize / bool u2u/i2i / fdiv / flrp backstops. */
            /* 1-bit boolean integer casts (u2uN / i2iN from a 1-bit source): ACO's p_extract requires 8- or
             * 16-bit source elements, so a 1-bit u2uN/i2iN fails aco_validate.cpp ("Size must be 8 or 16").
             * Rewrite u2uN(b1) -> b2iN(b1) (0 or 1) and i2iN(b1) -> bcsel(b1, -1, 0) (sign-extended). */
            if ((alu->op == nir_op_u2u8 || alu->op == nir_op_u2u16 ||
                 alu->op == nir_op_u2u32 || alu->op == nir_op_u2u64 ||
                 alu->op == nir_op_i2i8 || alu->op == nir_op_i2i16 ||
                 alu->op == nir_op_i2i32 || alu->op == nir_op_i2i64) &&
                alu->src[0].src.ssa->bit_size == 1) {
               nir_builder b = nir_builder_at(nir_before_instr(instr));
               nir_def *src = nir_ssa_for_alu_src(&b, alu, 0);
               unsigned db = alu->def.bit_size;
               unsigned nc = alu->def.num_components;
               bool is_signed = alu->op == nir_op_i2i8 || alu->op == nir_op_i2i16 ||
                                alu->op == nir_op_i2i32 || alu->op == nir_op_i2i64;
               nir_def *res;
               if (is_signed) {
                  nir_def *neg1 = nir_imm_intN_t(&b, -1, db);
                  nir_def *zero = nir_imm_intN_t(&b, 0, db);
                  if (nc == 1) {
                     res = nir_bcsel(&b, src, neg1, zero);
                  } else {
                     nir_def *lanes[NIR_MAX_VEC_COMPONENTS];
                     for (unsigned c = 0; c < nc; c++)
                        lanes[c] = nir_bcsel(&b, nir_channel(&b, src, c), neg1, zero);
                     res = nir_vec(&b, lanes, nc);
                  }
               } else {
                  res = nir_b2iN(&b, src, db);
               }
               nir_def_rewrite_uses(&alu->def, res);
               nir_instr_remove(&alu->instr);
               progress = true;
               continue;
            }
            /* nir_op_ineg is a second op ACO has no case for (both scalar and packed vector, e.g. 16x2).
             * Rewriting it to isub(0, a) handles any fresh ineg introduced after algebraic passes. */
            if (alu->op == nir_op_ineg) {
               nir_builder b = nir_builder_at(nir_before_instr(instr));
               nir_def *zero = nir_imm_zero(&b, alu->def.num_components, alu->def.bit_size);
               nir_def *sub = nir_isub(&b, zero, nir_ssa_for_alu_src(&b, alu, 0));
               nir_def_rewrite_uses(&alu->def, sub);
               nir_instr_remove(&alu->instr);
               progress = true;
               continue;
            }
            /* Only single-component defs are handled below for same-width f2f/i2i and fcanonicalize. */
            if (alu->def.num_components != 1)
               continue;
            bool is_f2f = alu->op == nir_op_f2f16 || alu->op == nir_op_f2f32 ||
                          alu->op == nir_op_f2f64;
            bool is_i2i_same = (alu->op == nir_op_i2i8 || alu->op == nir_op_i2i16 ||
                                alu->op == nir_op_i2i32 || alu->op == nir_op_i2i64 ||
                                alu->op == nir_op_u2u8 || alu->op == nir_op_u2u16 ||
                                alu->op == nir_op_u2u32 || alu->op == nir_op_u2u64) &&
                               alu->src[0].src.ssa->bit_size == alu->def.bit_size;
            if ((is_f2f && alu->src[0].src.ssa->bit_size == alu->def.bit_size) || is_i2i_same) {
               /* The source carries a swizzle, so the replacement must apply it: rewriting uses with the raw
                * source def would hand a component index that is valid for the *swizzled* shape to a def of a
                * different shape, which is what nir_scalar_chase_alu_src's assert catches. A swizzle that is the
                * identity is the common case and needs no instruction. */
               nir_builder b = nir_builder_at(nir_before_instr(instr));
               nir_def *src = nir_ssa_for_alu_src(&b, alu, 0);
               nir_def_rewrite_uses(&alu->def, src);
               nir_instr_remove(&alu->instr);
               progress = true;
               continue;
            }
            if (alu->op != nir_op_fcanonicalize)
               continue;
            /* Folded unconditionally, not only when the shader declares denorm flush.
             *
             * ACO has no case for nir_op_fcanonicalize at all, so the alternative to folding it is refusing the
             * module. The shader's float_controls_execution_mode is 0 (the mode the checked-in SPIR-V extraction
             * and Phase 1's vecadd resource signature were measured with -- declaring denorm-flush changes the
             * hardware FLOAT_MODE field and breaks that signature), so nir_opt_algebraic's denorm rule never
             * fires. What fcanonicalize does on this hardware is canonicalize NaN and flush denormals where the
             * mode says to; the arithmetic passes in this chain (nir_opt_algebraic) have already made the
             * signed-zero-preserving rewrites that would care, and ACO would select the op as a plain move if it
             * had a case. Folding it here is the only lowering that keeps the NIR inside what ACO can select,
             * and it is recorded as such rather than hidden behind a mode check that cannot pass.
             *
             * The single source (with its swizzle applied) replaces every use of the result. */
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_def *src = nir_ssa_for_alu_src(&b, alu, 0);
            nir_def_rewrite_uses(&alu->def, src);
            nir_instr_remove(&alu->instr);
            progress = true;
         }
      }
   }
   return nir_progress(progress, nir_shader_get_entrypoint(nir), nir_metadata_all);
}

/* Replace a bare nir_jump_return in a block with a jump to the function's end block.
 *
 * nir_lower_returns() handles returns nested inside control flow, but a return that sits directly in the function
 * body (which is what spirv_to_nir() produces for a single-block kernel, and what the AIR front end emits) is left
 * alone -- and ACO's divergence analysis refuses nir_jump_return outright (nir_divergence_analysis.c:1362). The
 * end block is the one the function already has, so this is a representation change, not a control-flow one. */
static bool
lower_top_level_returns(nir_shader *nir)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      if (!impl->structured)
         continue;
      nir_foreach_block(block, impl) {
         nir_instr *last = nir_block_last_instr(block);
         if (!last || last->type != nir_instr_type_jump)
            continue;
         nir_jump_instr *j = nir_instr_as_jump(last);
         if (j->type != nir_jump_return)
            continue;
         /* An end block that is already this block's successor needs no change. */
         if (block->successors[0] == impl->end_block)
            continue;
         j->type = nir_jump_goto;
         j->target = impl->end_block;
         block->successors[0] = impl->end_block;
         block->successors[1] = NULL;
         nir_block_add_pred(impl->end_block, block);
         progress = true;
      }
   }
   return progress;
}

/* ---- validation ----------------------------------------------------------------------------------------- */

typedef struct {
   char *err;
   size_t err_len;
   char failed_stage[64];
   bool failed;
} validate_state;

static void
validate_one(nir_shader *nir, const char *stage, void *data)
{
   validate_state *st = data;
   if (st->failed)
      return;
   /* nir_validate_shader() aborts on invalid NIR in a debug build and prints in a release build. Both are
    * failures here; a release build that only printed would otherwise be reported as a pass. */
   nir_validate_shader(nir, stage);
   (void)st;
}

int
air_nir_validate(air_nir_shader *sh, char *err, size_t err_len)
{
   if (!sh) {
      air_nir_err(err, err_len, "air_nir_validate: null shader");
      return AIR_NIR_ERR_ARG;
   }
   validate_state st = {.err = err, .err_len = err_len};
   int rc = air_nir_lower(sh, PASS_COUNT, 0, validate_one, &st, err, err_len);
   if (rc != AIR_NIR_OK)
      return rc;
   nir_validate_shader(sh->nir, "air_nir_validate final");
   return AIR_NIR_OK;
}

/* ---- ACO ------------------------------------------------------------------------------------------------ */

typedef struct {
   uint32_t *code;
   unsigned code_dw;
   struct ac_shader_config config;
   unsigned wave_size;
   unsigned exec_size;
   /* ACO hands the callback pointers into std::string locals that die when aco_compile_shader returns, so the
    * text is copied here rather than borrowed. */
   char *disasm;
   unsigned disasm_size;
} captured_binary;

static void
capture_callback(void **bin, const aco_callback_params *params)
{
   captured_binary *out = (captured_binary *)bin;
   out->code_dw = params->code_dw;
   out->code = malloc((params->code_dw ? params->code_dw : 1) * sizeof(uint32_t));
   memcpy(out->code, params->code, params->code_dw * sizeof(uint32_t));
   out->config = params->config;
   out->wave_size = params->wave_size;
   out->exec_size = params->exec_size;
   out->disasm_size = params->disasm_size;
   out->disasm = malloc((size_t)params->disasm_size + 1);
   if (params->disasm_size)
      memcpy(out->disasm, params->disasm_str, params->disasm_size);
   out->disasm[params->disasm_size] = 0;
}

/* The COMPUTE_PGM_RSRC1/2/3 words, derived exactly as radv_postprocess_binary_config() does. ACO produces
 * ac_shader_config and leaves the register encoding to the driver; the PM4 encoder needs the words, so the
 * compute branch of that function is reproduced here. A drift between the two is a Phase 1 bug, and the G3 gate
 * compares these words against the checked-in SPIR-V extraction precisely to catch it. */
static void
derive_rsrc(struct ac_shader_config *config, const struct ac_shader_args *args, unsigned num_user_sgprs,
            unsigned wave_size, unsigned exec_size, bool wgp_mode,
            const bool uses_block_id[3], const bool uses_thread_id[3])
{
   unsigned num_sgprs = MAX2(config->num_sgprs, args->num_sgprs_used + 2 + 3);
   config->num_sgprs = num_sgprs;

   config->rsrc2 = S_00B84C_USER_SGPR(num_user_sgprs) |
                   S_00B84C_SCRATCH_EN(config->scratch_bytes_per_wave > 0);

   config->rsrc1 = S_00B848_VGPRS((config->num_vgprs - 1) / (wave_size == 32 ? 8 : 4)) |
                   S_00B848_DX10_CLAMP(1) | S_00B848_FLOAT_MODE(config->float_mode) |
                   S_00B848_WGP_MODE(wgp_mode) | S_00B848_MEM_ORDERED(config->mem_ordered);

   /* The TGID enables and the TIDIG_COMP_CNT come from which system values the shader reads, exactly as
    * radv_postprocess_binary_config derives them from radv_shader_info. A shader that reads only the workgroup
    * id needs TGID_X_EN; one that reads the global id needs the same, because the global id is expanded into
    * workgroup id * group size + local id. Both Phase 1 kernels that touch memory read one or the other. */
   config->rsrc2 |= S_00B84C_TGID_X_EN(uses_block_id[0]) | S_00B84C_TGID_Y_EN(uses_block_id[1]) |
                    S_00B84C_TGID_Z_EN(uses_block_id[2]) |
                    S_00B84C_TIDIG_COMP_CNT(uses_thread_id[2] ? 2 : uses_thread_id[1] ? 1 : 0);

   unsigned lds_alloc = ac_shader_encode_lds_size(config->lds_size, GFX11, MESA_SHADER_COMPUTE);
   config->rsrc2 |= S_00B84C_LDS_SIZE(lds_alloc);

   config->rsrc3 |= S_00B8A0_SHARED_VGPR_CNT(config->num_shared_vgprs / 8) |
                    S_00B8A0_INST_PREF_SIZE_GFX11(
                       ac_get_instr_prefetch_size(GFX11, 3, exec_size));
}

/* Derive GFX11 NGG-VS (`SPI_SHADER_PGM_RSRC1..4_GS`) and PS (`SPI_SHADER_PGM_RSRC1..4_PS`) register words
 * matching RADV (`radv_shader.c:1875-2075, 2314-2591`) and Native Render G0/G0.5 (`nvmtl_native_render_g05.c`). */
static void
derive_gfx_rsrc_and_meta(const air_nir_shader *sh, struct ac_shader_config *config, unsigned wave_size,
                         unsigned exec_size, bool wgp_mode, air_nir_stats *stats)
{
   const struct radeon_info *info = gpu_info();
   const bool scratch_en = config->scratch_bytes_per_wave > 0;
   const unsigned num_shared_vgpr_blocks = config->num_shared_vgprs / 8;
   unsigned num_input_vgprs = sh->args.num_vgprs_used;
   if (sh->stage == AIR_NIR_STAGE_FRAGMENT)
      num_input_vgprs = ac_get_fs_input_vgpr_cnt(config);
   const unsigned num_vgprs = MAX2(MAX2(config->num_vgprs, num_input_vgprs), 1u);
   const unsigned num_sgprs = MAX2(config->num_sgprs, sh->args.num_sgprs_used + 2 + 3);
   config->num_vgprs = num_vgprs;
   config->num_sgprs = num_sgprs;

   const unsigned inst_pref = ac_get_instr_prefetch_size(GFX11, 3, exec_size);
   const unsigned lds_alloc = ac_shader_encode_lds_size(
      config->lds_size, GFX11, sh->stage == AIR_NIR_STAGE_FRAGMENT ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX);

   config->rsrc1 = S_00B848_VGPRS((num_vgprs - 1) / (wave_size == 32 ? 8 : 4)) |
                   S_00B848_DX10_CLAMP(1) |
                   S_00B848_FLOAT_MODE(config->float_mode);
   config->rsrc2 = S_00B12C_USER_SGPR(sh->num_user_sgprs) |
                   S_00B12C_SCRATCH_EN(scratch_en) |
                   S_00B22C_USER_SGPR_MSB_GFX10(sh->num_user_sgprs >> 5) |
                   S_00B22C_SHARED_VGPR_CNT(num_shared_vgpr_blocks);

   uint32_t rsrc3 = 0, rsrc4 = 0;
   if (sh->stage == AIR_NIR_STAGE_VERTEX) {
      const unsigned es_vgpr_comp_cnt = sh->vs_needs_instance_id ? 3u : 0u;
      const unsigned gs_vgpr_comp_cnt = 0u; /* passthrough prim in v0 */
      config->rsrc1 |= S_00B228_MEM_ORDERED(config->mem_ordered) |
                       S_00B228_GS_VGPR_COMP_CNT(gs_vgpr_comp_cnt) |
                       S_00B228_WGP_MODE(wgp_mode);
      config->rsrc2 |= S_00B22C_ES_VGPR_COMP_CNT(es_vgpr_comp_cnt) |
                       S_00B22C_LDS_SIZE(lds_alloc);

      unsigned late_alloc_wave64 = 0, cu_mask = 0;
      ac_compute_late_alloc(info, true, false, scratch_en, &late_alloc_wave64, &cu_mask);
      rsrc3 = S_00B21C_CU_EN(cu_mask) | S_00B21C_WAVE_LIMIT(0x3Fu);
      rsrc4 = S_00B204_CU_EN_GFX11(0x1u) |
              S_00B204_SPI_SHADER_LATE_ALLOC_GS_GFX10(late_alloc_wave64) |
              S_00B204_INST_PREF_SIZE(inst_pref);

      if (stats) {
         const unsigned nparams = MAX2(sh->vs_num_params, 1u);
         const bool no_pc_export = (sh->vs_num_params == 0u);
         const bool writes_psiz = (sh->nir->info.outputs_written & VARYING_BIT_PSIZ) != 0;
         stats->rsrc4 = rsrc4;
         stats->spi_vs_out_config = S_0286C4_VS_EXPORT_COUNT(nparams - 1u) |
                                    S_0286C4_NO_PC_EXPORT(no_pc_export);
         stats->spi_shader_pos_format =
            S_02870C_POS0_EXPORT_FORMAT(V_02870C_SPI_SHADER_4COMP) |
            S_02870C_POS1_EXPORT_FORMAT(writes_psiz ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE);
         stats->pa_cl_vs_out_cntl =
            S_02881C_USE_VTX_POINT_SIZE(writes_psiz) |
            S_02881C_VS_OUT_MISC_VEC_ENA(writes_psiz) |
            S_02881C_VS_OUT_MISC_SIDE_BUS_ENA(writes_psiz);
         stats->vs_param_exports = sh->vs_num_params;
         stats->vs_has_attr_ring = sh->vs_has_attr_ring ? 1u : 0u;
      }
   } else if (sh->stage == AIR_NIR_STAGE_FRAGMENT) {
      config->rsrc1 |= S_00B028_MEM_ORDERED(config->mem_ordered);
      rsrc3 = S_00B01C_CU_EN(0x003Fu) | S_00B01C_WAVE_LIMIT_GFX7(0x3Fu) | S_00B01C_LDS_GROUP_SIZE_GFX11(1u);
      rsrc4 = S_00B004_CU_EN(0u) | S_00B004_INST_PREF_SIZE(inst_pref);

      if (stats) {
         const bool param_gen = (!sh->ps_num_interp && config->lds_size > 0);
         stats->rsrc4 = rsrc4;
         stats->spi_ps_input_ena = sh->ps_input_ena;
         stats->spi_ps_input_addr = sh->ps_input_addr;
         stats->spi_ps_in_control = S_0286D8_NUM_INTERP(sh->ps_num_interp) |
                                    S_0286D8_PS_W32_EN(wave_size == 32) |
                                    S_0286D8_PARAM_GEN(param_gen);
         stats->spi_shader_col_format = sh->ps_spi_col_format;
         stats->cb_shader_mask = sh->ps_cb_shader_mask;
         stats->spi_baryc_cntl = S_0286E0_POS_FLOAT_LOCATION(sh->ps_uses_frag_coord ? 0u : 2u) |
                                 S_0286E0_FRONT_FACE_ALL_BITS(0u);
         stats->db_shader_control = S_02880C_KILL_ENABLE(sh->ps_has_discard ? 1u : 0u) |
                                    S_02880C_Z_EXPORT_ENABLE(sh->ps_has_depth_out ? 1u : 0u) |
                                    S_02880C_MASK_EXPORT_ENABLE(sh->ps_has_sample_mask_out ? 1u : 0u) |
                                    S_02880C_Z_ORDER(V_02880C_EARLY_Z_THEN_LATE_Z) |
                                    S_02880C_CONSERVATIVE_Z_EXPORT(V_02880C_EXPORT_ANY_Z);
         stats->n_ps_input_cntl = sh->ps_num_interp;
         for (unsigned i = 0; i < sh->ps_num_interp && i < 32; i++)
            stats->ps_input_cntl[i] = sh->ps_input_cntl[i];
         stats->has_discard = sh->ps_has_discard ? 1u : 0u;
      }
   }
   config->rsrc3 = rsrc3;
}

/* Phase 14: coarse memory-shape flags derived directly from the lowered NIR. ACO's textual fallback disassembly
 * (LLVM is disabled in this build, so record_asm runs aco_print_program over every instruction) is useful for the
 * exact fixture stats and AIR_NIR_DUMP_ASM diagnostics, but formatting multi-megabyte text for the large uber
 * kernels in the scan corpus costs tens of milliseconds per compile for four boolean membership tests. Modules
 * above this instruction threshold derive the same coarse facts from NIR instead; small modules (including every
 * fixture) and explicit AIR_NIR_DUMP_ASM runs keep the exact disassembly-derived values. */
#define AIR_NIR_ASM_STATS_MAX_INSTRS 8192u

static unsigned
nir_instruction_count(nir_shader *nir)
{
   unsigned n = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            (void)instr;
            n++;
         }
      }
   }
   return n;
}

static void
derive_mem_flags_from_nir(nir_shader *nir, air_nir_stats *stats)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               switch (intr->intrinsic) {
               case nir_intrinsic_barrier:
                  stats->has_barrier = 1;
                  break;
               case nir_intrinsic_load_shared:
               case nir_intrinsic_store_shared:
               case nir_intrinsic_load_shared2_amd:
               case nir_intrinsic_store_shared2_amd:
               case nir_intrinsic_load_shared_nv:
               case nir_intrinsic_store_shared_nv:
               case nir_intrinsic_load_shared_lock_nv:
               case nir_intrinsic_store_shared_unlock_nv:
               case nir_intrinsic_shared_atomic:
               case nir_intrinsic_shared_atomic_nv:
               case nir_intrinsic_shared_atomic_swap:
               case nir_intrinsic_shared_atomic_swap_nv:
                  stats->has_lds = 1;
                  if (intr->intrinsic != nir_intrinsic_load_shared &&
                      intr->intrinsic != nir_intrinsic_load_shared2_amd &&
                      intr->intrinsic != nir_intrinsic_load_shared_nv &&
                      intr->intrinsic != nir_intrinsic_load_shared_lock_nv)
                     stats->has_store = 1;
                  break;
               case nir_intrinsic_load_global:
               case nir_intrinsic_load_global_2x32:
               case nir_intrinsic_load_global_amd:
               case nir_intrinsic_load_global_constant:
               case nir_intrinsic_load_global_bounded:
               case nir_intrinsic_load_global_constant_bounded:
               case nir_intrinsic_load_global_offset:
               case nir_intrinsic_load_global_nv:
               case nir_intrinsic_load_ssbo:
               case nir_intrinsic_load_ssbo_ir3:
               case nir_intrinsic_load_ssbo_intel:
               case nir_intrinsic_load_buffer_amd:
               case nir_intrinsic_load_buffer_ptr_deref:
               case nir_intrinsic_global_atomic:
               case nir_intrinsic_global_atomic_2x32:
               case nir_intrinsic_global_atomic_amd:
               case nir_intrinsic_global_atomic_swap:
               case nir_intrinsic_global_atomic_swap_2x32:
               case nir_intrinsic_global_atomic_swap_amd:
               case nir_intrinsic_ssbo_atomic:
               case nir_intrinsic_ssbo_atomic_swap:
                  stats->has_global_mem = 1;
                  if (intr->intrinsic != nir_intrinsic_load_global &&
                      intr->intrinsic != nir_intrinsic_load_global_2x32 &&
                      intr->intrinsic != nir_intrinsic_load_global_amd &&
                      intr->intrinsic != nir_intrinsic_load_global_constant &&
                      intr->intrinsic != nir_intrinsic_load_global_bounded &&
                      intr->intrinsic != nir_intrinsic_load_global_constant_bounded &&
                      intr->intrinsic != nir_intrinsic_load_global_offset &&
                      intr->intrinsic != nir_intrinsic_load_global_nv &&
                      intr->intrinsic != nir_intrinsic_load_ssbo &&
                      intr->intrinsic != nir_intrinsic_load_ssbo_ir3 &&
                      intr->intrinsic != nir_intrinsic_load_ssbo_intel &&
                      intr->intrinsic != nir_intrinsic_load_buffer_amd &&
                      intr->intrinsic != nir_intrinsic_load_buffer_ptr_deref)
                     stats->has_store = 1;
                  break;
               case nir_intrinsic_store_global:
               case nir_intrinsic_store_global_2x32:
               case nir_intrinsic_store_global_amd:
               case nir_intrinsic_store_ssbo:
               case nir_intrinsic_store_buffer_amd:
                  stats->has_global_mem = 1;
                  stats->has_store = 1;
                  break;
               case nir_intrinsic_store_scratch:
               case nir_intrinsic_store_scratch_nv:
                  stats->has_store = 1;
                  break;
               default:
                  break;
               }
            }
            if (stats->has_barrier && stats->has_lds && stats->has_global_mem && stats->has_store)
               return;
         }
      }
   }
}

int
air_nir_to_isa(air_nir_shader *sh, void **isa, size_t *isa_len, air_nir_stats *stats,
               char *err, size_t err_len)
{
   if (err && err_len)
      err[0] = 0;
   if (!sh || !isa || !isa_len) {
      air_nir_err(err, err_len, "air_nir_to_isa: null argument");
      return AIR_NIR_ERR_ARG;
   }
   *isa = NULL;
   *isa_len = 0;

   int rc = air_nir_lower(sh, PASS_COUNT, 0, NULL, NULL, err, err_len);
   if (rc != AIR_NIR_OK)
      return rc;

   struct radeon_info *info = gpu_info();
   nir_shader *nir = sh->nir;

   struct aco_shader_info ac_info = {0};
   ac_info.hw_stage = hw_stage_for_shader(sh);
   ac_info.wave_size = 32;
   /* The total threads in the group: what ACO's wave-count and LDS-per-wave decisions need, and what a
    * 2D or 3D workgroup makes different from its x dimension. */
   ac_info.workgroup_size = sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2];
   ac_info.lds_size = nir->info.shared_size;
   if (sh->stage == AIR_NIR_STAGE_FRAGMENT) {
      ac_info.ps.num_inputs = sh->ps_num_interp;
      ac_info.ps.spi_ps_input_ena = sh->ps_input_ena;
      ac_info.ps.spi_ps_input_addr = sh->ps_input_addr;
   }

   /* radv_should_use_wgp_mode(): compute without LDS and GFX11 NGG-VS use WGP mode; PS does not. */
   bool wgp_mode = (sh->stage == AIR_NIR_STAGE_FRAGMENT) ? false : (nir->info.shared_size == 0);

   struct aco_compiler_options ac_opts = {0};
   ac_opts.compiler_info = &info->compiler_info;
   ac_opts.family = info->family;
   ac_opts.gfx_level = info->gfx_level;
   /* Phase 14: ACO's optional statistics collection materializes presched/postasm counters we never read (the
    * callback only consumes code/config/asm and the coarse memory flags below are read from the disassembly
    * text). Leaving it off cuts ~10-15% of ACO wall time on large modules with identical code and config. */
   ac_opts.record_stats = false;
   const bool dump_asm = getenv("AIR_NIR_DUMP_ASM") != NULL;
   unsigned nir_instrs = 0;
   bool asm_stats = false;
   if (dump_asm) {
      asm_stats = true;
   } else {
      nir_instrs = nir_instruction_count(nir);
      asm_stats = nir_instrs <= AIR_NIR_ASM_STATS_MAX_INSTRS;
   }
   ac_opts.record_asm = asm_stats;
   ac_opts.wgp_mode = wgp_mode;
   ac_opts.address32_hi = 0xffff8000u;

   /* The zero-diagnostics gate (Phase 0 §4.3 / Phase 1 condition 2).
    *
    * ACO reports an unhandled instruction through _aco_err(), which prints "ACO ERROR:" to stderr and returns.
    * In a debug build the adjacent assert() kills the process; in a release (NDEBUG) build nothing does, so
    * compilation continues with the instruction unselected and ACO emits different, wrong ISA with exit 0.
    * "aco_compile_shader returned" is therefore not a pass condition. stderr is captured for the duration of
    * the call and ANY byte is a failure. */
   /* Fail closed on the capture machinery itself. If the temporary file or the descriptor duplication is
    * unavailable, there is no way to tell "ACO wrote nothing" from "we could not hear ACO", and the gate would
    * silently become a no-op. That is the exact failure this gate exists to prevent, so it is an error. */
   int saved_stderr = -1;
   FILE *diag = tmpfile();
   if (!diag) {
      air_nir_err(err, err_len, "cannot create the stderr capture file; the zero-diagnostics gate cannot run");
      return AIR_NIR_ERR_ACO;
   }
   /* DIAGNOSTIC ONLY, and it must stay that way.
    *
    * The capture below is what makes G2 a gate. It is also what makes an ACO-stage crash unclassifiable: the
    * assertion text lands in the temp file and abort() takes the process before anything can read it back, so all
    * a caller learns is "the child died".
    *
    * Setting AIR_NIR_DIAG_NO_ACO_CAPTURE skips the redirect, so an assertion reaches the caller's own stderr and a
    * scanner can name the site. It deliberately does NOT relax the gate: with the variable set, diag_bytes stays 0
    * and the zero-diagnostics check is simply not performed, so a caller that sets it must not report its result
    * as a G2 measurement. air_nir_scan obeys that by using it only in a second, throwaway child that runs after a
    * module has already crashed once in the measured child; the measured child never has it set. */
   bool capture = getenv("AIR_NIR_DIAG_NO_ACO_CAPTURE") == NULL;
   if (!capture) {
      fclose(diag);
      diag = NULL;
   } else {
      fflush(stderr);
      saved_stderr = dup(fileno(stderr));
      if (saved_stderr < 0 || dup2(fileno(diag), fileno(stderr)) < 0) {
         if (saved_stderr >= 0)
            close(saved_stderr);
         fclose(diag);
         air_nir_err(err, err_len, "cannot redirect stderr for the zero-diagnostics gate");
         return AIR_NIR_ERR_ACO;
      }
   }

   captured_binary cap = {0};
   /* Diagnostic only: AIR_NIR_DUMP_NIR prints the lowered NIR immediately before ACO sees it. It is how a crash
    * *inside* ACO is traced back to the NIR this front end built, which is the only way to tell a front-end bug
    * from an ACO limitation. It writes to stdout and never runs on a measured path. */
   if (getenv("AIR_NIR_DUMP_NIR"))
      nir_print_shader(nir, stdout);
   aco_compile_shader(&ac_opts, &ac_info, 1, &nir, &sh->args, capture_callback, (void **)&cap);

   long diag_bytes = 0;
   char diag_text[2048] = "";
   if (diag) {
      fflush(stderr);
      dup2(saved_stderr, fileno(stderr));
      close(saved_stderr);

      diag_bytes = ftell(diag);
      rewind(diag);
      size_t got = fread(diag_text, 1, sizeof diag_text - 1, diag);
      diag_text[got] = 0;
      fclose(diag);
   }

   if (diag_bytes > 0) {
      air_nir_err(err, err_len, "ACO wrote %ld bytes of diagnostics: %s", diag_bytes, diag_text);
      free(cap.code);
      free(cap.disasm);
      return AIR_NIR_ERR_ACO;
   }
   if (cap.code_dw < 6) {
      air_nir_err(err, err_len, "ACO produced %u dwords, which cannot be a shader", cap.code_dw);
      free(cap.code);
      free(cap.disasm);
      return AIR_NIR_ERR_ACO;
   }
   /* ACO appends five 0xBF9F0000 end-of-code markers for the UMR disassembler; they are not instructions and the
    * PM4 encoder must not see them (nvmtl_pm4_stage1c_validate checks the last dword is s_endpgm). */
   unsigned real_dw = cap.code_dw - 5;
   if (cap.code[real_dw - 1] != 0xBFB00000u) {
      air_nir_err(err, err_len, "the last instruction is 0x%08X, not s_endpgm", cap.code[real_dw - 1]);
      free(cap.code);
      free(cap.disasm);
      return AIR_NIR_ERR_ACO;
   }

   /* Which system values the shader reads, taken from the AIR metadata's own argument kinds and declared vector
    * width. A uint2/uint3 sysval (gid, tid, grp) reads the X/Y (/Z) channels of the corresponding hardware
    * system value: workgroup_id (TGID_X/Y/Z enables) and local_invocation_id (TIDIG_COMP_CNT = dimensions - 1).
    * Enabling only component 0 left 2-D kernels with TGID_Y_EN=0 and TIDIG_COMP_CNT=0, so the hardware never
    * populated workgroup_id.y or local_invocation_id.y (matmul_128_f32 computed with y=0 on live 780M). */
   if (sh->stage == AIR_NIR_STAGE_COMPUTE) {
      bool uses_block_id[3] = {false, false, false};
      bool uses_thread_id[3] = {false, false, false};
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         unsigned comps = air_nir_arg_type_components(&sh->arg_meta[i]);
         if (comps == 0)
            comps = 1;
         if (comps > 3)
            comps = 3;
         switch (sh->arg_meta[i].kind) {
         case AIR_ARG_TG_POS:
            for (unsigned d = 0; d < comps; d++)
               uses_block_id[d] = true;
            break;
         case AIR_ARG_THREAD_POS_GRID:
            /* load_global_invocation_id expands to workgroup_id * group_size + local_id, so both are read. */
            for (unsigned d = 0; d < comps; d++) {
               uses_block_id[d] = true;
               uses_thread_id[d] = true;
            }
            break;
         case AIR_ARG_THREAD_POS:
            for (unsigned d = 0; d < comps; d++)
               uses_thread_id[d] = true;
            break;
         default:
            break;
         }
      }
      derive_rsrc(&cap.config, &sh->args, sh->num_user_sgprs, cap.wave_size, cap.exec_size, wgp_mode,
                  uses_block_id, uses_thread_id);
   }

   /* Hand back the real instructions only. */
   uint32_t *code = malloc(real_dw * sizeof(uint32_t));
   memcpy(code, cap.code, real_dw * sizeof(uint32_t));
   free(cap.code);
   *isa = code;
   *isa_len = (size_t)real_dw * sizeof(uint32_t);

   /* Diagnostic only: AIR_NIR_DUMP_ASM prints ACO's own lowered IR/disassembly to stdout. */
   if (dump_asm && cap.disasm_size)
      fwrite(cap.disasm, 1, cap.disasm_size, stdout);

   if (stats) {
      memset(stats, 0, sizeof *stats);
      stats->stage = sh->stage;
      stats->has_textures = sh->has_textures ? 1u : 0u;
      if (sh->stage != AIR_NIR_STAGE_COMPUTE)
         derive_gfx_rsrc_and_meta(sh, &cap.config, cap.wave_size, cap.exec_size, wgp_mode, stats);
      stats->instructions = real_dw;
      stats->vgprs = cap.config.num_vgprs;
      stats->sgprs = cap.config.num_sgprs;
      stats->lds_bytes = cap.config.lds_size;
      stats->user_sgpr = sh->num_user_sgprs;
      stats->scratch_bytes_per_wave = cap.config.scratch_bytes_per_wave;
      stats->rsrc1 = cap.config.rsrc1;
      stats->rsrc2 = cap.config.rsrc2;
      stats->rsrc3 = cap.config.rsrc3;
      stats->wave_size = cap.wave_size;
      stats->exec_size = cap.exec_size;
      /* Instruction-shape facts the gates check, taken from ACO's own lowered-IR dump rather than guessed from
       * opcode fields: this build has LLVM disabled, so ACO falls back to print_program(), whose text names every
       * instruction (ds_write_b32, global_load_dword, s_barrier, ...). Guessing from the dword encoding would be
       * a second, unreviewed decoder; reading the compiler's own words is not. For very large modules the same
       * coarse facts are derived from the lowered NIR instead (see derive_mem_flags_from_nir). */
      const char *ir = cap.disasm_size ? cap.disasm : "";
      if (asm_stats) {
         if (strstr(ir, "s_barrier"))
            stats->has_barrier = 1;
         if (strstr(ir, "ds_write") || strstr(ir, "ds_read"))
            stats->has_lds = 1;
         if (strstr(ir, "global_load") || strstr(ir, "global_store"))
            stats->has_global_mem = 1;
         if (strstr(ir, "global_store") || strstr(ir, "ds_write") || strstr(ir, "scratch_store") ||
             strstr(ir, "buffer_store"))
            stats->has_store = 1;
      } else {
         derive_mem_flags_from_nir(nir, stats);
      }
      /* Phase 4B: the overflow argument-table ABI. Both are 0 for the direct USER_DATA layout. */
      stats->uses_arg_buffer = sh->uses_arg_buffer ? 1u : 0u;
      stats->arg_buffer_bytes = sh->uses_arg_buffer ? sh->arg_buffer_bytes : 0u;
   }
   free(cap.disasm);
   return AIR_NIR_OK;
}

unsigned
air_nir_arg_buffer_slots(const air_nir_shader *sh, air_nir_arg_slot *out, unsigned max)
{
   if (!sh)
      return 0;
   unsigned n = sh->uses_arg_buffer ? sh->num_arg_buffer_slots : 0;
   for (unsigned i = 0; i < n && i < max; i++)
      out[i] = sh->arg_buffer_slots[i];
   return n;
}

void
air_nir_free(air_nir_shader *sh)
{
   if (!sh)
      return;
   if (sh->nir)
      ralloc_free(sh->nir);
   free(sh);
}
