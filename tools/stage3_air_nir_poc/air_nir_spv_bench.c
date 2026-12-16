/*
 * air_nir_spv_bench.c - Stage 3 Phase 2 deliverable B: the same-process SPIR-V -> NIR -> ACO baseline.
 *
 * Phase 1 left G3 and G4 PARTIAL for one reason: there was no SPIR-V baseline in the same process, so there was no
 * ratio to report and no instruction-count comparison to make (docs/STAGE3-AIR-NIR-PHASE1.md §5). This harness
 * closes that gap by running both front ends in one process, against one ACO backend, on one synthetic gfx1103
 * device, and printing the two results side by side.
 *
 * What it is NOT: a Vulkan driver. It calls spirv_to_nir() -- the SPIR-V front end alone, from libvtn.a -- and then
 * a hand-written lowering chain that mirrors the one radv_shader.c runs for a compute shader, stopping at the point
 * where RADV's descriptor layer would begin. That boundary is stated in docs/STAGE3-AIR-NIR-PHASE2.md §5 along with
 * exactly which RADV passes are and are not reproduced, because the honesty of the comparison depends on it.
 *
 * Host-only. Links libvtn.a, libnir, libaco and the compiler half of libamd_common. No IOKit service, no Vulkan
 * instance, no VkDevice, no BO, no queue, no submission. GPU submission count: 0.
 *
 * Usage:
 *   air_nir_spv_bench [--repeat=50] [--spv-dir=<dir>] [--keep-spv] [--json] [--dump-isa]
 *
 * The .spv files are produced at run time by glslangValidator from the .comp fixtures in tests/fixtures/stage3_air into a
 * temporary directory, and removed afterwards: no compiled SPIR-V is committed, because the GLSL source is the
 * reviewed artifact and the binary is reproducible from it.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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
#include "nir_spirv.h"
#include "glsl_types.h"

#include "air_nir_abi.h"

/*
 * spirv_to_nir.c's MESA_SPIRV_READ_PATH / dump path references spirv_print_asm(), which libvtn.a resolves out of
 * SPIRV-Tools' disassembler. Linking libSPIRV-Tools.dylib would put a fourth shared library in `otool -L` and break
 * the host-only link boundary this phase is required to keep (libc++.1 / libSystem.B / libz.1 only).
 *
 * Defining it here is the correct fix rather than a workaround: the function only prints SPIR-V disassembly for a
 * debug dump, this harness never enables that dump, and a stub that says so is more honest than a link that
 * silently grows the dependency surface. Because a strong definition exists in this translation unit, the linker
 * never pulls vtn_debug.c.o out of the archive at all.
 */
void
spirv_print_asm(FILE *fp, const uint32_t *words, size_t word_count)
{
   (void)fp;
   (void)words;
   (void)word_count;
   fprintf(stderr, "air_nir_spv_bench: spirv_print_asm is stubbed out; enable it only with SPIRV-Tools linked\n");
}

/* ---- the synthetic gfx1103 device ----------------------------------------------------------------------- *
 *
 * The same one air_nir_compiler.c builds, so both paths compile for the same device and the same
 * nir_shader_compiler_options. Never opens a device.
 */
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

/* ---- timing --------------------------------------------------------------------------------------------- */

static double
ms_between(const struct timespec *a, const struct timespec *b)
{
   return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1e6;
}

static int
cmp_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y ? 1 : 0;
}

/* ---- shared-memory type layout -------------------------------------------------------------------------- *
 *
 * RADV's own helper (radv_shader.c:334), reproduced because it is a pure function of the GLSL type and linking
 * radv_shader.c would drag in the whole Vulkan driver. */
static void
shared_var_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   assert(glsl_type_is_vector_or_scalar(type));
   uint32_t comp_size = glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   unsigned length = glsl_get_vector_elements(type);
   *size = comp_size * length;
   *align = comp_size;
}

/* ---- results -------------------------------------------------------------------------------------------- */

typedef struct {
   bool ok;
   char err[1024];

   unsigned instructions;
   unsigned vgprs;
   unsigned sgprs;
   unsigned lds_bytes;
   unsigned user_sgpr;
   unsigned scratch_bytes;
   unsigned rsrc1, rsrc2, rsrc3;
   unsigned wave_size;
   unsigned exec_size;
   bool has_barrier;
   bool has_lds;
   bool has_global_mem;
   bool has_store;

   /* The ISA, kept for the --dump-isa path and freed by the caller. */
   uint32_t *isa;
   unsigned isa_dw;

   /* G4: the two phases, measured separately. frontend = the text/SPIR-V front end, backend = the NIR lowering
    * chain plus aco_compile_shader(). */
   double frontend_ms;
   double backend_ms;
   double total_ms;
} bench_result;

static void
bench_result_free(bench_result *r)
{
   free(r->isa);
   r->isa = NULL;
}

/* The ACO callback. Same shape as air_nir_compiler.c's, so the two paths are captured identically. */
typedef struct {
   uint32_t *code;
   unsigned code_dw;
   struct ac_shader_config config;
   unsigned wave_size;
   unsigned exec_size;
   char *ir;
   unsigned ir_size;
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
   out->ir_size = params->disasm_size;
   out->ir = malloc((size_t)params->disasm_size + 1);
   if (params->disasm_size)
      memcpy(out->ir, params->disasm_str, params->disasm_size);
   out->ir[params->disasm_size] = 0;
}

/* ---- the SPIR-V path's lowering chain -------------------------------------------------------------------- *
 *
 * This is radv_shader.c's compute path minus the Vulkan layer, in the same order. Every pass here is one RADV
 * runs; nothing is added that RADV would not run, and the two omissions are named:
 *
 *   NOT reproduced: radv_nir_lower_descriptors (the descriptor heap / push-constant-to-USER_SGPR rewriting) and
 *   the pipeline-layout half of the descriptor lowering. They are replaced by the small local pass below, which
 *   does the one thing the comparison needs: it turns the push-constant block into the same AC_ARG USER_SGPR
 *   words the AIR path uses, so both paths present the same user-data layout to ACO.
 *
 *   NOT reproduced: nir_opt_access / nir_opt_find_array_copies / nir_opt_memcpy and the rest of radv_optimize_nir,
 *   because they are optimisations, not lowering, and their absence can only make the SPIR-V path longer, never
 *   shorter. That direction is deliberate: a baseline that is accidentally worse than the real driver would flatter
 *   the AIR path, so the report says so rather than presenting the ratio as if it were against the shipping
 *   compiler.
 *
 * The G1/G2 gates are the same as the AIR path's: nir_validate_shader after every step, and aco_compile_shader with
 * stderr captured and any byte treated as a failure.
 */

typedef struct {
   struct ac_shader_args args;
   unsigned num_user_sgprs;
   bool has_wg_id;
   bool has_tg_size;
   unsigned pc_dwords;
} spv_args;

/*
 * Replace `load_push_constant` with the AC_ARG words the dispatch supplies.
 *
 * The push constant block is a flat dword array in USER_DATA after the buffer/scalar words, which is exactly the
 * Stage 1C ABI: the harness hands ACO a 2-word AC_ARG per 64-bit push-constant dword pair. A load at a constant
 * offset becomes the matching AC_ARG; a load at a non-constant offset is a failure, not a guess, because the
 * runtime never supplies an indexed push-constant block and lowering it silently would compare two different
 * contracts.
 */
static bool
spv_lower_push_constants(nir_shader *nir, spv_args *sa)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl)
      return false;

   bool progress = false;
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
         if (intrin->intrinsic != nir_intrinsic_load_push_constant)
            continue;

         unsigned base = nir_intrinsic_base(intrin);
         if (!nir_src_is_const(intrin->src[0])) {
            /* A dynamic offset into the push-constant block. The runtime ABI is a fixed word list, so there is
             * nothing correct to lower this to; fail rather than emit a load of the wrong word. */
            return false;
         }
         unsigned offset = base + nir_src_as_uint(intrin->src[0]);
         unsigned bit_size = intrin->def.bit_size;
         unsigned comps = intrin->def.num_components;
         /* One 32-bit USER_DATA word per 32 bits of loaded value: a 64-bit scalar is two words, a v2i64 is four. */
         unsigned words_per_comp = bit_size / 32;
         unsigned nw = comps * words_per_comp;

         if (nw > 8 || offset % 4 != 0)
            return false;

         b.cursor = nir_before_instr(instr);
         nir_def *words[8];
         for (unsigned i = 0; i < nw; i++) {
            unsigned word = offset / 4 + i;
            if (word >= sa->pc_dwords) {
               /* Past the end of what the harness supplies: an undefined read is a bug, not a value. */
               return false;
            }
            words[i] = ac_nir_load_arg(&b, &sa->args, sa->args.inline_push_consts[word]);
         }

         nir_def *v;
         if (bit_size == 64) {
            /* Pack each 64-bit component from its two 32-bit words with the split form, which is the same
             * condition-1 habit the AIR front end follows (never nir_pack_64_2x32). */
            nir_def *defs[4];
            for (unsigned i = 0; i < comps; i++)
               defs[i] = nir_pack_64_2x32_split(&b, words[i * 2], words[i * 2 + 1]);
            v = comps == 1 ? defs[0] : nir_vec(&b, defs, comps);
         } else {
            v = nw == 1 ? words[0] : nir_vec(&b, words, nw);
         }
         nir_def_replace(&intrin->def, v);
         progress = true;
      }
   }
   return progress;
}

/* Count the USER_DATA words the push-constant block needs, from the shader's own variable. */
static unsigned
push_constant_dwords(nir_shader *nir)
{
   unsigned dwords = 0;
   nir_foreach_variable_with_modes (var, nir, nir_var_mem_push_const) {
      unsigned size = glsl_get_explicit_size(var->type, false);
      unsigned words = (size + 3) / 4;
      if (words > dwords)
         dwords = words;
   }
   return dwords;
}

/* The push-constant half of the argument layout, registered before the push-constant lowering so the words the
 * block reads exist as AC_ARGs. This is the first half of USER_DATA: buffer/scalar words in metadata order. */
static void
spv_setup_push_constants(nir_shader *nir, spv_args *sa)
{
   memset(sa, 0, sizeof *sa);

   sa->pc_dwords = push_constant_dwords(nir);
   if (sa->pc_dwords > AC_MAX_INLINE_PUSH_CONSTS)
      sa->pc_dwords = AC_MAX_INLINE_PUSH_CONSTS;
   for (unsigned i = 0; i < sa->pc_dwords; i++)
      ac_add_arg(&sa->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sa->args.inline_push_consts[i]);
}

/* The system-value half, registered after nir_lower_system_values and nir_lower_compute_system_values have run.
 *
 * It must run there and not earlier. Before those passes a sysval is a `load_deref` on a system-value variable,
 * and after them it is a plain `load_workgroup_id` / `load_workgroup_size` / `load_local_invocation_id`; scanning
 * for the second form in the first state finds nothing, which is exactly the bug this ordering fixes. Registering
 * them second also keeps USER_DATA in the AIR path's order: push constants, then threads_per_threadgroup, then
 * workgroup id, then the packed local id.
 */
static void
spv_setup_sysvals(nir_shader *nir, spv_args *sa)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         switch (nir_instr_as_intrinsic(instr)->intrinsic) {
         case nir_intrinsic_load_workgroup_size:
            sa->has_tg_size = true;
            break;
         case nir_intrinsic_load_workgroup_id:
         case nir_intrinsic_load_num_workgroups:
            sa->has_wg_id = true;
            break;
         default:
            break;
         }
      }
   }

   if (sa->has_tg_size)
      ac_add_arg(&sa->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sa->args.tg_size);
   if (sa->has_wg_id)
      ac_add_arg(&sa->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sa->args.workgroup_ids[0]);
   ac_add_arg(&sa->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sa->args.local_invocation_ids_packed);

   sa->num_user_sgprs = sa->pc_dwords + (sa->has_tg_size ? 1 : 0) + (sa->has_wg_id ? 1 : 0);
}

/* The COMPUTE_PGM_RSRC words, derived exactly as air_nir_compiler.c does so the two paths' words are comparable. */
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

   config->rsrc2 |= S_00B84C_TGID_X_EN(uses_block_id[0]) | S_00B84C_TGID_Y_EN(uses_block_id[1]) |
                    S_00B84C_TGID_Z_EN(uses_block_id[2]) |
                    S_00B84C_TIDIG_COMP_CNT(uses_thread_id[2] ? 2 : uses_thread_id[1] ? 1 : 0);

   unsigned lds_alloc = ac_shader_encode_lds_size(config->lds_size, GFX11, MESA_SHADER_COMPUTE);
   config->rsrc2 |= S_00B84C_LDS_SIZE(lds_alloc);

   config->rsrc3 |= S_00B8A0_SHARED_VGPR_CNT(config->num_shared_vgprs / 8) |
                    S_00B8A0_INST_PREF_SIZE_GFX11(ac_get_instr_prefetch_size(GFX11, 3, exec_size));
}

/* Which sysvals the shader reads, from its own intrinsics. */
static void
scan_sysvals(nir_shader *nir, bool uses_block_id[3], bool uses_thread_id[3])
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         switch (nir_instr_as_intrinsic(instr)->intrinsic) {
         case nir_intrinsic_load_workgroup_id:
         case nir_intrinsic_load_num_workgroups:
         case nir_intrinsic_load_global_invocation_id:
         case nir_intrinsic_load_global_invocation_index:
            uses_block_id[0] = true;
            break;
         case nir_intrinsic_load_local_invocation_id:
         case nir_intrinsic_load_local_invocation_index:
            uses_thread_id[0] = true;
            break;
         default:
            break;
         }
      }
   }
}

/*
 * Run the whole SPIR-V path once: parse -> lower -> ACO.
 *
 * `validate` is the G1 flag and must be false for a timed iteration: nir_validate_shader() is a full IR walk per
 * step and including it in the timing would measure the gate, not the compiler. It is true for the one evidence
 * run, and it is true in the AIR path's harness for exactly the same reason.
 */
static void
run_spv(const uint32_t *words, size_t word_count, const char *entry, unsigned tg_total, bool validate,
        bench_result *r)
{
   memset(r, 0, sizeof *r);
   struct radeon_info *info = gpu_info();

   nir_shader_compiler_options nir_options;
   ac_nir_set_options(&info->compiler_info, false, &nir_options);

   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);

   const struct spirv_to_nir_options spirv_options = {
      .environment = NIR_SPIRV_VULKAN,
      .amd_gcn_shader = true,
      .amd_shader_ballot = true,
      .amd_trinary_minmax = true,
      .ubo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .ssbo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_logical,
      .shared_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global,
      .skip_os_break_in_debug_build = true,
   };

   nir_shader *nir = spirv_to_nir(words, word_count, NULL, MESA_SHADER_COMPUTE, entry, &spirv_options,
                                  &nir_options);
   if (!nir) {
      snprintf(r->err, sizeof r->err, "spirv_to_nir returned NULL");
      return;
   }
   clock_gettime(CLOCK_MONOTONIC, &t1);
   r->frontend_ms = ms_between(&t0, &t1);

   clock_gettime(CLOCK_MONOTONIC, &t0);

   if (validate)
      nir_validate_shader(nir, "after spirv_to_nir");

   /* Which sysvals the shader reads, recorded before the lowering rewrites them into AC_ARG loads: after
    * ac_nir_lower_intrinsics_to_args every one of them is a load_scalar_arg_amd and the distinction is gone. */
   bool uses_block_id[3] = {false, false, false};
   bool uses_thread_id[3] = {false, false, false};
   scan_sysvals(nir, uses_block_id, uses_thread_id);

   /* ---- the lowering chain, RADV's order (radv_shader.c:760-880) ---- */
   nir_lower_subgroups_options subgroup_options = {
      .subgroup_size = 32,
      .ballot_bit_size = 32,
      .ballot_components = 1,
      .lower_to_scalar = 1,
      .lower_subgroup_masks = 1,
      .lower_relative_shuffle = 1,
      .lower_shuffle_to_32bit = 1,
      .lower_vote_feq = 1,
      .lower_vote_ieq = 1,
      .lower_vote_bool_eq = 1,
      .lower_quad_broadcast_dynamic = 1,
      .lower_shuffle_to_swizzle_amd = 1,
      .lower_ballot_bit_count_to_mbcnt_amd = 1,
      .lower_boolean_reduce = 1,
      .lower_boolean_shuffle = 1,
   };

   /* RADV's own pre-inlining pair (radv_shader.c:569-570). nir_lower_returns() is what removes the structured
    * CFG's final return; without it ACO's divergence analysis refuses the leftover nir_jump_return outright
    * (nir_divergence_analysis.c:1362). The AIR path needs a local helper for the same reason but a different
    * shape: its CFG is unstructured, so it rewrites the return as a goto and lets the structurizer take it. */
   nir_lower_variable_initializers(nir, nir_var_function_temp);
   nir_lower_returns(nir);
   if (validate)
      nir_validate_shader(nir, "after nir_lower_returns");

   nir_lower_global_vars_to_local(nir);
   if (validate)
      nir_validate_shader(nir, "after nir_lower_global_vars_to_local");
   nir_remove_dead_variables(nir, nir_var_function_temp, NULL);

   /* Function temporaries become SSA first, which is what RADV does (radv_shader.c:802) and what removes the
    * allocas a front end emits for plain locals. Whatever survives that is genuine private storage; it is then
    * lowered to scratch, which is the same model the AIR front end uses for addrspace(0). */
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_opt_deref(nir);
   /* RADV's own order (radv_shader.c:763-764, 802-809): dead temporaries are removed before anything decides
    * whether private storage is needed at all. Without this a variable that SSA could not eliminate (a dead
    * local a front end emitted) is counted as scratch, which inflates this path's private-storage footprint and
    * would make the comparison wrong in the AIR path's favour. */
   nir_opt_dce(nir);
   nir_remove_dead_variables(nir, nir_var_function_temp, NULL);
   if (validate)
      nir_validate_shader(nir, "after nir_lower_vars_to_ssa");

   nir_variable_mode local_modes = nir_var_function_temp;
   nir_lower_vars_to_explicit_types(nir, local_modes, glsl_get_natural_size_align_bytes);
   nir_lower_explicit_io(nir, local_modes, nir_address_format_32bit_offset);
   if (validate)
      nir_validate_shader(nir, "after function-temp lowering");


   nir_lower_load_const_to_scalar(nir);
   nir_opt_shrink_stores(nir, false);

   nir_lower_subgroups(nir, &subgroup_options);
   if (validate)
      nir_validate_shader(nir, "after nir_lower_subgroups");

   /* The push-constant block becomes the AC_ARG words the dispatch supplies, which is what makes the two paths'
    * USER_DATA layouts the same contract. Order matters: the deref-to-intrinsic pass has to run first, because
    * spirv_to_nir() with push_const_addr_format = logical leaves the block as a variable and a deref chain, and
    * nir_intrinsic_load_push_constant only exists after that chain is lowered. */
   spv_args sa;
   spv_setup_push_constants(nir, &sa);
   nir_lower_explicit_io(nir, nir_var_mem_push_const, nir_address_format_32bit_offset);
   /* The offsets SPIR-V produces arrive as `iadd 0, 24` rather than as a literal, and the lowering below needs a
    * constant offset to know which USER_DATA word it is reading. Folding first is what turns that into one. */
   nir_opt_constant_folding(nir);
   nir_opt_algebraic(nir);
   if (validate)
      nir_validate_shader(nir, "after push-constant deref lowering");
   if (!spv_lower_push_constants(nir, &sa)) {
      snprintf(r->err, sizeof r->err,
               "a push-constant load could not be lowered to a fixed USER_DATA word");
      ralloc_free(nir);
      return;
   }
   if (validate)
      nir_validate_shader(nir, "after push-constant lowering");

   /* Shared memory: the same two passes RADV runs for compute (radv_shader.c:866-869). */
   nir_variable_mode shared_modes = nir_var_mem_shared;
   nir_lower_vars_to_explicit_types(nir, shared_modes, shared_var_info);
   nir_lower_explicit_io(nir, shared_modes, nir_address_format_32bit_offset);
   if (validate)
      nir_validate_shader(nir, "after shared lowering");

   /* Global memory: RADV lowers global/constant derefs to 64-bit global addresses, then AC rewrites the accesses
    * into the form ACO selects. */
   nir_lower_explicit_io(nir, nir_var_mem_global | nir_var_mem_constant, nir_address_format_64bit_global);
   ac_nir_lower_global_access(nir, GFX11);
   if (validate)
      nir_validate_shader(nir, "after global lowering");

   nir_lower_system_values(nir);
   {
      nir_lower_compute_system_values_options csv = {0};
      csv.lower_local_invocation_index = false;
      nir_lower_compute_system_values(nir, &csv);
   }
   if (validate)
      nir_validate_shader(nir, "after nir_lower_system_values");

   /* The sysval args can only be discovered once the sysvals have been lowered to their intrinsic forms, so the
    * lowering runs first and the args are registered immediately after it. */
   spv_setup_sysvals(nir, &sa);

   ac_nir_lower_intrinsics_to_args(nir, &sa.args,
                                   &(ac_nir_lower_intrinsics_to_args_options){
                                      .gfx_level = GFX11,
                                      .hw_stage = AC_HW_COMPUTE_SHADER,
                                      .wave_size = 32,
                                      .workgroup_size = tg_total,
                                      .use_llvm = false,
                                      .load_grid_size_from_user_sgpr = true,
                                   });
   if (validate)
      nir_validate_shader(nir, "after ac_nir_lower_intrinsics_to_args");

   nir_lower_int64(nir);

   /* The same cleanup round the AIR path runs, so neither side is measured with un-optimised IR. */
   nir_opt_dce(nir);
   nir_opt_shrink_vectors(nir, true);
   nir_opt_constant_folding(nir);
   nir_opt_copy_prop(nir);
   nir_opt_cse(nir);
   nir_opt_algebraic(nir);
   nir_opt_dce(nir);
   nir_lower_pack(nir);
   nir_lower_load_const_to_scalar(nir);
   if (validate)
      nir_validate_shader(nir, "final");
   if (getenv("SPV_DUMP"))
      nir_print_shader(nir, stderr);

   /* ---- ACO ---- */
   nir->info.workgroup_size[0] = tg_total;
   nir->info.workgroup_size[1] = 1;
   nir->info.workgroup_size[2] = 1;

   struct aco_shader_info ac_info = {0};
   ac_info.hw_stage = AC_HW_COMPUTE_SHADER;
   ac_info.wave_size = 32;
   ac_info.workgroup_size = tg_total;
   ac_info.lds_size = nir->info.shared_size;

   bool wgp_mode = nir->info.shared_size == 0;

   struct aco_compiler_options ac_opts = {0};
   ac_opts.compiler_info = &info->compiler_info;
   ac_opts.family = info->family;
   ac_opts.gfx_level = info->gfx_level;
   ac_opts.record_asm = true;
   ac_opts.record_stats = true;
   ac_opts.wgp_mode = wgp_mode;
   ac_opts.address32_hi = 0xffff8000u;

   /* The same zero-diagnostics gate the AIR path uses, and it fails closed the same way: if stderr cannot be
    * captured, the gate cannot run, so the compile is an error rather than a silent pass. */
   FILE *diag = tmpfile();
   if (!diag) {
      snprintf(r->err, sizeof r->err, "cannot create the stderr capture file");
      ralloc_free(nir);
      return;
   }
   fflush(stderr);
   int saved = dup(fileno(stderr));
   if (saved < 0 || dup2(fileno(diag), fileno(stderr)) < 0) {
      if (saved >= 0)
         close(saved);
      fclose(diag);
      snprintf(r->err, sizeof r->err, "cannot redirect stderr for the zero-diagnostics gate");
      ralloc_free(nir);
      return;
   }

   captured_binary cap = {0};
   aco_compile_shader(&ac_opts, &ac_info, 1, &nir, &sa.args, capture_callback, (void **)&cap);

   fflush(stderr);
   dup2(saved, fileno(stderr));
   close(saved);

   long diag_bytes = ftell(diag);
   char diag_text[2048] = "";
   rewind(diag);
   size_t got = fread(diag_text, 1, sizeof diag_text - 1, diag);
   diag_text[got] = 0;
   fclose(diag);

   if (diag_bytes > 0) {
      snprintf(r->err, sizeof r->err, "ACO wrote %ld bytes of diagnostics: %s", diag_bytes, diag_text);
      free(cap.code);
      free(cap.ir);
      ralloc_free(nir);
      return;
   }
   if (cap.code_dw < 6) {
      snprintf(r->err, sizeof r->err, "ACO produced %u dwords", cap.code_dw);
      free(cap.code);
      free(cap.ir);
      ralloc_free(nir);
      return;
   }
   unsigned real_dw = cap.code_dw - 5;
   if (cap.code[real_dw - 1] != 0xBFB00000u) {
      snprintf(r->err, sizeof r->err, "the last instruction is 0x%08X, not s_endpgm", cap.code[real_dw - 1]);
      free(cap.code);
      free(cap.ir);
      ralloc_free(nir);
      return;
   }

   derive_rsrc(&cap.config, &sa.args, sa.num_user_sgprs, cap.wave_size, cap.exec_size, wgp_mode,
               uses_block_id, uses_thread_id);

   clock_gettime(CLOCK_MONOTONIC, &t1);
   r->backend_ms = ms_between(&t0, &t1);
   r->total_ms = r->frontend_ms + r->backend_ms;

   r->isa = malloc(real_dw * sizeof(uint32_t));
   memcpy(r->isa, cap.code, real_dw * sizeof(uint32_t));
   r->isa_dw = real_dw;

   r->instructions = real_dw;
   r->vgprs = cap.config.num_vgprs;
   r->sgprs = cap.config.num_sgprs;
   r->lds_bytes = cap.config.lds_size;
   r->user_sgpr = sa.num_user_sgprs;
   r->scratch_bytes = cap.config.scratch_bytes_per_wave;
   r->rsrc1 = cap.config.rsrc1;
   r->rsrc2 = cap.config.rsrc2;
   r->rsrc3 = cap.config.rsrc3;
   r->wave_size = cap.wave_size;
   r->exec_size = cap.exec_size;

   const char *ir = cap.ir_size ? cap.ir : "";
   r->has_barrier = strstr(ir, "s_barrier") != NULL;
   r->has_lds = strstr(ir, "ds_write") || strstr(ir, "ds_read");
   r->has_global_mem = strstr(ir, "global_load") || strstr(ir, "global_store");
   r->has_store = strstr(ir, "global_store") || strstr(ir, "ds_write") || strstr(ir, "scratch_store");

   free(cap.code);
   free(cap.ir);
   ralloc_free(nir);
   r->ok = true;
}

/* ---- the AIR path, for the side-by-side numbers --------------------------------------------------------- */

static char *
read_file(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   char *buf = malloc((size_t)n + 1);
   if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
      free(buf);
      buf = NULL;
   }
   if (buf) {
      buf[n] = 0;
      *len = (size_t)n;
   }
   fclose(f);
   return buf;
}

static void
run_air(const char *ll, unsigned tg[3], bool validate, bench_result *r)
{
   memset(r, 0, sizeof *r);
   air_nir_opts opts = {.stage = 1, .wave_size = 32, .tg = {tg[0], tg[1], tg[2]}, .flags = 0};

   air_nir_shader *sh = NULL;
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   int rc = air_nir_compile_text(ll, &opts, &sh, r->err, sizeof r->err);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   r->frontend_ms = ms_between(&t0, &t1);
   if (rc != AIR_NIR_OK)
      return;

   if (validate) {
      rc = air_nir_validate(sh, r->err, sizeof r->err);
      if (rc != AIR_NIR_OK) {
         air_nir_free(sh);
         return;
      }
      /* G1 consumed the lowering chain; rebuild for the timed compile below. */
      air_nir_free(sh);
      sh = NULL;
      rc = air_nir_compile_text(ll, &opts, &sh, r->err, sizeof r->err);
      if (rc != AIR_NIR_OK)
         return;
   }

   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats st;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   rc = air_nir_to_isa(sh, &isa, &isa_len, &st, r->err, sizeof r->err);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   r->backend_ms = ms_between(&t0, &t1);
   r->total_ms = r->frontend_ms + r->backend_ms;

   if (rc != AIR_NIR_OK) {
      free(isa);
      air_nir_free(sh);
      return;
   }

   r->instructions = st.instructions;
   r->vgprs = st.vgprs;
   r->sgprs = st.sgprs;
   r->lds_bytes = st.lds_bytes;
   r->user_sgpr = st.user_sgpr;
   r->scratch_bytes = st.scratch_bytes_per_wave;
   r->rsrc1 = st.rsrc1;
   r->rsrc2 = st.rsrc2;
   r->rsrc3 = st.rsrc3;
   r->wave_size = st.wave_size;
   r->exec_size = st.exec_size;
   r->has_barrier = st.has_barrier;
   r->has_lds = st.has_lds;
   r->has_global_mem = st.has_global_mem;
   r->has_store = st.has_store;
   r->isa = isa;
   r->isa_dw = (unsigned)(isa_len / 4);
   r->ok = true;
   air_nir_free(sh);
}

/* ---- the comparison ------------------------------------------------------------------------------------- */

typedef struct {
   double total_median, total_p10, total_p90, total_mean;
   double frontend_median, backend_median;
} timing;

static void
summarise(const double *total, const double *front, const double *back, unsigned n, timing *t)
{
   double *a = malloc(n * sizeof(double)), *b = malloc(n * sizeof(double)), *c = malloc(n * sizeof(double));
   double ts = 0;
   for (unsigned i = 0; i < n; i++) {
      a[i] = total[i];
      b[i] = front[i];
      c[i] = back[i];
      ts += total[i];
   }
   qsort(a, n, sizeof(double), cmp_double);
   qsort(b, n, sizeof(double), cmp_double);
   qsort(c, n, sizeof(double), cmp_double);
   t->total_median = a[n / 2];
   t->total_p10 = a[n / 10];
   t->total_p90 = a[(n * 9) / 10];
   t->total_mean = ts / n;
   t->frontend_median = b[n / 2];
   t->backend_median = c[n / 2];
   free(a);
   free(b);
   free(c);
}

static double
pct_diff(unsigned a, unsigned b)
{
   if (b == 0)
      return a == 0 ? 0.0 : 100.0;
   return 100.0 * ((double)a - (double)b) / (double)b;
}

static void
print_isa(const char *label, const uint32_t *code, unsigned n)
{
   printf("---- %s ISA (%u dwords) ----\n", label, n);
   for (unsigned i = 0; i < n; i++)
      printf("0x%08X%s", code[i], (i % 6 == 5) ? ",\n" : ", ");
   printf("\n");
}

static bool
run_command(const char *const argv[])
{
   pid_t pid = fork();
   if (pid == 0) {
      execvp(argv[0], (char *const *)argv);
      _exit(127);
   }
   if (pid < 0)
      return false;
   int status = 0;
   if (waitpid(pid, &status, 0) < 0)
      return false;
   return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static uint32_t *
load_spirv(const char *path, size_t *word_count)
{
   size_t len = 0;
   uint32_t *words = (uint32_t *)read_file(path, &len);
   if (!words)
      return NULL;
   if (len < 20 || (len % 4) != 0) {
      free(words);
      return NULL;
   }
   *word_count = len / 4;
   return words;
}

typedef struct {
   const char *name;
   const char *air_ll;
   const char *glsl;
   unsigned tg[3];
} pair;

int
main(int argc, char **argv)
{
   unsigned repeat = 50;
   const char *spv_dir = NULL;
   bool keep_spv = false, dump_isa = false, json = false;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strncmp(a, "--repeat=", 9) == 0)
         repeat = (unsigned)strtoul(a + 9, NULL, 10);
      else if (strncmp(a, "--spv-dir=", 10) == 0)
         spv_dir = a + 10;
      else if (strcmp(a, "--keep-spv") == 0)
         keep_spv = true;
      else if (strcmp(a, "--dump-isa") == 0)
         dump_isa = true;
      else if (strcmp(a, "--json") == 0)
         json = true;
      else {
         fprintf(stderr, "usage: air_nir_spv_bench [--repeat=N] [--spv-dir=<dir>] [--keep-spv] "
                         "[--dump-isa] [--json]\n");
         return 2;
      }
   }
   if (repeat == 0)
      repeat = 1;

   char tmpdir[512] = "";
   if (!spv_dir) {
      snprintf(tmpdir, sizeof tmpdir, "/tmp/air_nir_spv_bench.XXXXXX");
      if (!mkdtemp(tmpdir)) {
         fprintf(stderr, "air_nir_spv_bench: cannot create a temporary directory\n");
         return 2;
      }
      spv_dir = tmpdir;
   }

   const char *glslang = getenv("GLSLANG_VALIDATOR");
   if (!glslang || !*glslang)
      glslang = "/opt/local/bin/glslangValidator";

   static const pair PAIRS[] = {
      {"vecadd", "tests/fixtures/stage3_air/vecadd.ll", "tests/fixtures/stage3_air/vecadd.comp", {64, 1, 1}},
      {"simdgroup_reduce", "tests/fixtures/stage3_air/simdgroup_reduce.ll",
       "tests/fixtures/stage3_air/simdgroup_reduce.comp", {64, 1, 1}},
      {"simdgroup_reduce", "tests/fixtures/stage3_air/simdgroup_reduce.ll",
       "tests/fixtures/stage3_air/simdgroup_reduce.comp", {48, 1, 1}},
   };
   const unsigned num_pairs = sizeof PAIRS / sizeof PAIRS[0];

   /* spirv_to_nir() and the shared-memory type layout both use the GLSL type cache, which is a refcounted
    * singleton that a standalone host program has to take a reference on. Without this the first glsl_interface_type
    * call asserts (glsl_types.c:1684, users == 0). */
   glsl_type_singleton_init_or_ref();

   int failures = 0;
   printf("G5 host-only SPIR-V baseline: no device, no Vulkan instance, no submission\n");

   for (unsigned p = 0; p < num_pairs; p++) {
      const pair *pr = &PAIRS[p];
      char spv_path[600];
      snprintf(spv_path, sizeof spv_path, "%s/%s_%ux%ux%u.spv", spv_dir, pr->name, pr->tg[0], pr->tg[1],
               pr->tg[2]);
      if (pr->tg[0] == 64 && p > 0 && strcmp(pr->name, "simdgroup_reduce") == 0)
         snprintf(spv_path, sizeof spv_path, "%s/%s_48x1x1.spv", spv_dir, pr->name);

      char label[96];
      snprintf(label, sizeof label, "%s@%ux%ux%u", pr->name, pr->tg[0], pr->tg[1], pr->tg[2]);

      /* glslangValidator emits one .spv next to the source by default; -o puts it where the harness wants it.
       * An existing file is reused rather than recompiled, so a run can be repeated against a fixed SPIR-V binary
       * (and so the --spv-dir path works on a machine without glslang). */
      struct stat spv_stat;
      bool have_spv = stat(spv_path, &spv_stat) == 0 && spv_stat.st_size > 20;
      if (!have_spv) {
      const char *const cmd[] = {glslang, "-V", "--target-env", "vulkan1.3", "-o", spv_path, pr->glsl, NULL};
      if (!run_command(cmd)) {
         printf("G3 %-22s FAIL glslangValidator could not compile %s\n", label, pr->glsl);
         failures++;
         continue;
      }
      }

      size_t words = 0;
      uint32_t *spirv = load_spirv(spv_path, &words);
      if (!spirv) {
         printf("G3 %-22s FAIL cannot read %s\n", label, spv_path);
         failures++;
         continue;
      }

      /* One evidence run per path, with G1 on: this is the run whose numbers are compared. */
      size_t ll_len = 0;
      char *ll = read_file(pr->air_ll, &ll_len);
      if (!ll) {
         printf("G3 %-22s FAIL cannot read %s\n", label, pr->air_ll);
         free(spirv);
         failures++;
         continue;
      }
      bench_result air_ev, spv_ev;
      run_air(ll, (unsigned *)pr->tg, /*validate=*/true, &air_ev);
      run_spv(spirv, words, "main", pr->tg[0] * pr->tg[1] * pr->tg[2], /*validate=*/true, &spv_ev);

      if (!air_ev.ok || !spv_ev.ok) {
         printf("G3 %-22s FAIL air=%s spv=%s\n", label,
                air_ev.ok ? "ok" : air_ev.err, spv_ev.ok ? "ok" : spv_ev.err);
         failures++;
         free(ll);
         free(spirv);
         bench_result_free(&air_ev);
         bench_result_free(&spv_ev);
         continue;
      }

      printf("\n== %s ==\n", label);
      printf("G2 %-22s AIR  insn=%u vgprs=%u sgprs=%u lds=%u user_sgpr=%u scratch=%u\n", label,
             air_ev.instructions, air_ev.vgprs, air_ev.sgprs, air_ev.lds_bytes, air_ev.user_sgpr,
             air_ev.scratch_bytes);
      printf("G2 %-22s SPV  insn=%u vgprs=%u sgprs=%u lds=%u user_sgpr=%u scratch=%u\n", label,
             spv_ev.instructions, spv_ev.vgprs, spv_ev.sgprs, spv_ev.lds_bytes, spv_ev.user_sgpr,
             spv_ev.scratch_bytes);
      printf("G3 %-22s insn_delta=%+.1f%% vgpr=%u/%u sgpr=%u/%u lds=%u/%u user_sgpr=%u/%u\n", label,
             pct_diff(air_ev.instructions, spv_ev.instructions), air_ev.vgprs, spv_ev.vgprs, air_ev.sgprs,
             spv_ev.sgprs, air_ev.lds_bytes, spv_ev.lds_bytes, air_ev.user_sgpr, spv_ev.user_sgpr);
      printf("G3 %-22s rsrc AIR %08X/%08X/%08X  SPV %08X/%08X/%08X\n", label, air_ev.rsrc1, air_ev.rsrc2,
             air_ev.rsrc3, spv_ev.rsrc1, spv_ev.rsrc2, spv_ev.rsrc3);
      printf("G3 %-22s flags AIR barrier=%d lds=%d global=%d store=%d | SPV barrier=%d lds=%d global=%d store=%d\n",
             label, air_ev.has_barrier, air_ev.has_lds, air_ev.has_global_mem, air_ev.has_store,
             spv_ev.has_barrier, spv_ev.has_lds, spv_ev.has_global_mem, spv_ev.has_store);
      printf("G3 %-22s wave_size AIR=%u SPV=%u\n", label, air_ev.wave_size, spv_ev.wave_size);

      if (dump_isa) {
         print_isa("AIR", air_ev.isa, air_ev.isa_dw);
         print_isa("SPV", spv_ev.isa, spv_ev.isa_dw);
      }

      /* ---- G4: 50 cold compiles each, alternating so a machine-load drift hits both paths equally ---- */
      double *at = malloc(repeat * sizeof(double)), *af = malloc(repeat * sizeof(double));
      double *ab = malloc(repeat * sizeof(double));
      double *st = malloc(repeat * sizeof(double)), *sf = malloc(repeat * sizeof(double));
      double *sb = malloc(repeat * sizeof(double));

      /* One warm-up compile per path, so first-touch page faults of the Mesa libraries do not land on iteration
       * 0 of a 50-iteration median. The warm-up validates; the timed runs do not. */
      bench_result warm;
      run_air(ll, (unsigned *)pr->tg, /*validate=*/true, &warm);
      bench_result_free(&warm);
      run_spv(spirv, words, "main", pr->tg[0] * pr->tg[1] * pr->tg[2], /*validate=*/true, &warm);
      bench_result_free(&warm);

      unsigned ok = 0;
      for (unsigned i = 0; i < repeat; i++) {
         bench_result a_r, s_r;
         /* Alternate the order each iteration: if one path benefits from a warm cache the other just primed,
          * that bias lands on both instead of on whichever ran second every time. */
         if (i & 1) {
            run_spv(spirv, words, "main", pr->tg[0] * pr->tg[1] * pr->tg[2], /*validate=*/false, &s_r);
            run_air(ll, (unsigned *)pr->tg, /*validate=*/false, &a_r);
         } else {
            run_air(ll, (unsigned *)pr->tg, /*validate=*/false, &a_r);
            run_spv(spirv, words, "main", pr->tg[0] * pr->tg[1] * pr->tg[2], /*validate=*/false, &s_r);
         }
         if (!a_r.ok || !s_r.ok) {
            printf("G4 %-22s FAIL air=%s spv=%s\n", label,
                   a_r.ok ? "ok" : a_r.err, s_r.ok ? "ok" : s_r.err);
            failures++;
            bench_result_free(&a_r);
            bench_result_free(&s_r);
            break;
         }
         at[ok] = a_r.total_ms;
         af[ok] = a_r.frontend_ms;
         ab[ok] = a_r.backend_ms;
         st[ok] = s_r.total_ms;
         sf[ok] = s_r.frontend_ms;
         sb[ok] = s_r.backend_ms;
         ok++;
         bench_result_free(&a_r);
         bench_result_free(&s_r);
      }

      if (ok == repeat) {
         timing ta, ts;
         summarise(at, af, ab, ok, &ta);
         summarise(st, sf, sb, ok, &ts);
         printf("G4 %-22s AIR  total=%.3fms p10=%.3f p90=%.3f mean=%.3f frontend=%.3f backend=%.3f\n", label,
                ta.total_median, ta.total_p10, ta.total_p90, ta.total_mean, ta.frontend_median,
                ta.backend_median);
         printf("G4 %-22s SPV  total=%.3fms p10=%.3f p90=%.3f mean=%.3f frontend=%.3f backend=%.3f\n", label,
                ts.total_median, ts.total_p10, ts.total_p90, ts.total_mean, ts.frontend_median,
                ts.backend_median);
         printf("G4 %-22s ratio air/spv total=%.3f backend=%.3f frontend=%.3f (runs=%u)\n", label,
                ta.total_median / ts.total_median, ta.backend_median / ts.backend_median,
                ta.frontend_median / ts.frontend_median, ok);
      }

      free(at);
      free(af);
      free(ab);
      free(st);
      free(sf);
      free(sb);
      free(ll);
      free(spirv);
      bench_result_free(&air_ev);
      bench_result_free(&spv_ev);
      if (!keep_spv)
         unlink(spv_path);
   }

   if (tmpdir[0] && !keep_spv)
      rmdir(tmpdir);
   (void)json;
   glsl_type_singleton_decref();

   printf("\nair_nir_spv_bench: %s\n", failures ? "FAIL" : "OK");
   return failures ? 1 : 0;
}
