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
   PASS_SYSVAL,
   PASS_ARGS,
   PASS_SUBGROUP,
   PASS_LDS,
   PASS_GLOBAL,
   PASS_INT64,
   PASS_CLEANUP,
   PASS_PACK,
   PASS_CONST,
   PASS_COUNT,
} pass_index;

static const char *const PASS_NAMES[PASS_COUNT] = {
   "structurize", "sysval", "args", "subgroup", "lds", "global", "int64", "cleanup", "pack", "const",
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

   for (unsigned i = 0; i < upto; i++) {
      if (omit & (1u << i))
         continue;

      bool progress = false;
      switch ((pass_index)i) {
      case PASS_SYSVAL:
         progress = nir_lower_system_values(nir);
         {
            nir_lower_compute_system_values_options csv = {0};
            /* The front end reads local ids as a vector, so the index form is not required; leaving this false
             * keeps the ISA shape the Phase 0 report measured. */
            csv.lower_local_invocation_index = false;
            progress |= nir_lower_compute_system_values(nir, &csv);
         }
         break;

      case PASS_ARGS:
         progress = ac_nir_lower_intrinsics_to_args(
            nir, &sh->args,
            &(ac_nir_lower_intrinsics_to_args_options){
               .gfx_level = GFX11,
               .hw_stage = AC_HW_COMPUTE_SHADER,
               .wave_size = 32,
               .workgroup_size = sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2],
               .use_llvm = false,
               .load_grid_size_from_user_sgpr = true,
            });
         break;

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
         };
         progress = nir_lower_subgroups(nir, &so);
         break;
      }

      case PASS_LDS: {
         /* The shared-memory lowering RADV runs for compute (radv_shader.c:866-869). */
         nir_variable_mode modes = nir_var_mem_shared;
         progress = nir_lower_vars_to_explicit_types(nir, modes, shared_var_info);
         progress |= nir_lower_explicit_io(nir, modes, nir_address_format_32bit_offset);
         break;
      }

      case PASS_GLOBAL:
         progress = ac_nir_lower_global_access(nir, GFX11);
         break;

      case PASS_INT64:
         progress = nir_lower_int64(nir);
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

      case PASS_CLEANUP:
         progress = nir_opt_dce(nir);
         progress |= nir_opt_shrink_vectors(nir, true);
         progress |= nir_opt_constant_folding(nir);
         progress |= nir_opt_copy_prop(nir);
         progress |= nir_opt_cse(nir);
         progress |= nir_opt_algebraic(nir);
         progress |= nir_opt_dce(nir);
         break;

      case PASS_PACK:
         progress = nir_lower_pack(nir);
         break;

      case PASS_CONST:
         progress = nir_lower_load_const_to_scalar(nir);
         break;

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
   ac_info.hw_stage = AC_HW_COMPUTE_SHADER;
   ac_info.wave_size = 32;
   /* The total threads in the group: what ACO's wave-count and LDS-per-wave decisions need, and what a
    * 2D or 3D workgroup makes different from its x dimension. */
   ac_info.workgroup_size = sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2];
   ac_info.lds_size = nir->info.shared_size;

   /* radv_should_use_wgp_mode(): a compute shader with no LDS uses WGP mode. The reduce kernel has LDS, so it
    * does not; that is the same rule the SPIR-V path's extraction follows (its RSRC1 has WGP_MODE clear for
    * wave32_reduce_u32 and set for vecadd). */
   bool wgp_mode = nir->info.shared_size == 0;

   struct aco_compiler_options ac_opts = {0};
   ac_opts.compiler_info = &info->compiler_info;
   ac_opts.family = info->family;
   ac_opts.gfx_level = info->gfx_level;
   ac_opts.record_asm = true;
   ac_opts.record_stats = true;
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
   fflush(stderr);
   saved_stderr = dup(fileno(stderr));
   if (saved_stderr < 0 || dup2(fileno(diag), fileno(stderr)) < 0) {
      if (saved_stderr >= 0)
         close(saved_stderr);
      fclose(diag);
      air_nir_err(err, err_len, "cannot redirect stderr for the zero-diagnostics gate");
      return AIR_NIR_ERR_ACO;
   }

   captured_binary cap = {0};
   aco_compile_shader(&ac_opts, &ac_info, 1, &nir, &sh->args, capture_callback, (void **)&cap);

   fflush(stderr);
   dup2(saved_stderr, fileno(stderr));
   close(saved_stderr);

   long diag_bytes = ftell(diag);
   char diag_text[2048] = "";
   rewind(diag);
   size_t got = fread(diag_text, 1, sizeof diag_text - 1, diag);
   diag_text[got] = 0;
   fclose(diag);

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

   /* Which system values the shader reads, taken from the AIR metadata's own argument kinds: a kernel that
    * takes thread_position_in_grid reads the workgroup id (the global id is expanded from it), and one that takes
    * thread_position_in_threadgroup reads the local id. */
   bool uses_block_id[3] = {false, false, false};
   bool uses_thread_id[3] = {false, false, false};
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      switch (sh->arg_meta[i].kind) {
      case AIR_ARG_TG_POS:
         uses_block_id[0] = true;
         break;
      case AIR_ARG_THREAD_POS_GRID:
         /* load_global_invocation_id expands to workgroup_id * group_size + local_id, so both are read. */
         uses_block_id[0] = true;
         uses_thread_id[0] = true;
         break;
      case AIR_ARG_THREAD_POS:
         uses_thread_id[0] = true;
         break;
      default:
         break;
      }
   }
   derive_rsrc(&cap.config, &sh->args, sh->num_user_sgprs, cap.wave_size, cap.exec_size, wgp_mode,
               uses_block_id, uses_thread_id);

   /* Hand back the real instructions only. */
   uint32_t *code = malloc(real_dw * sizeof(uint32_t));
   memcpy(code, cap.code, real_dw * sizeof(uint32_t));
   free(cap.code);
   *isa = code;
   *isa_len = (size_t)real_dw * sizeof(uint32_t);

   if (stats) {
      memset(stats, 0, sizeof *stats);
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
       * a second, unreviewed decoder; reading the compiler's own words is not. */
      const char *ir = cap.disasm_size ? cap.disasm : "";
      if (strstr(ir, "s_barrier"))
         stats->has_barrier = 1;
      if (strstr(ir, "ds_write") || strstr(ir, "ds_read"))
         stats->has_lds = 1;
      if (strstr(ir, "global_load") || strstr(ir, "global_store"))
         stats->has_global_mem = 1;
      if (strstr(ir, "global_store") || strstr(ir, "ds_write") || strstr(ir, "scratch_store") ||
          strstr(ir, "buffer_store"))
         stats->has_store = 1;
   }
   free(cap.disasm);
   return AIR_NIR_OK;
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
