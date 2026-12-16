/*
 * air_nir_poc.c - Stage 3 Phase 0: compute-only NIR -> ACO (gfx1103, Wave32) offline harness.
 *
 * WHAT THIS PROVES, AND WHAT IT DOES NOT.
 *
 * This binary builds a compute shader with nir_builder in the shape an AIR compute kernel would lower to
 * (two 64-bit buffer device addresses in user SGPRs, a workgroup id, a packed local invocation id, a global
 * load and a global store), validates it with nir_validate_shader(), feeds it to aco_compile_shader() with
 * AC_HW_COMPUTE_SHADER / wave_size 32 / GFX11, and prints the resulting ISA, the ACO statistics and the
 * COMPUTE_PGM_RSRC1/2/3 words.
 *
 * It is host-only. It links Mesa's libnir and libaco as static libraries, never opens an IOKit service, never
 * creates a Vulkan device, never allocates a BO and never submits a command. Nothing here touches the live
 * NVMTLDriver.bundle, NMTrustList.kext, AuxKC, EFI, NVRAM, SIP or AMFI.
 *
 * The interesting part is not the shader: it is the pass pipeline in front of ACO. docs/AIR-TO-NIR-FEASIBILITY.md
 * §7.2 names the open risk as "how much of RADV's compute lowering must be reproduced before ACO accepts the
 * shader". `--upto` and `--omit` exist so that question is answered by measurement rather than by reading:
 * the driver script runs one process per configuration and records exactly which stage ACO refuses without.
 *
 * Usage:
 *   air_nir_poc                       run the full pipeline, print ISA + RSRC
 *   air_nir_poc --upto=<stage>        stop after <stage> (see pipeline_stage)
 *   air_nir_poc --omit=<pass,...>     skip named passes from the full pipeline
 *   air_nir_poc --list-stages         print the stage names, in order
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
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

/* ---- the ACO callback ------------------------------------------------------------------------------------- */

typedef struct {
   uint32_t *code;
   uint32_t code_dw;
   struct ac_shader_config config;
   unsigned wave_size;
   unsigned exec_size;
   const char *ir;
   unsigned ir_size;
   const char *disasm;
   unsigned disasm_size;
} captured_binary;

static void
capture_callback(void **bin, const aco_callback_params *params)
{
   captured_binary *out = (captured_binary *)bin;
   out->code_dw = params->code_dw;
   out->code = malloc(params->code_dw * sizeof(uint32_t));
   memcpy(out->code, params->code, params->code_dw * sizeof(uint32_t));
   out->config = params->config;
   out->wave_size = params->wave_size;
   out->exec_size = params->exec_size;
   out->ir = params->ir_str;
   out->ir_size = params->ir_size;
   out->disasm = params->disasm_str;
   out->disasm_size = params->disasm_size;
}

/* ---- COMPUTE_PGM_RSRC1/2/3 -------------------------------------------------------------------------------- *
 *
 * ACO does NOT produce these three words. It produces `ac_shader_config` (num_sgprs, num_vgprs, float_mode,
 * lds_size, mem_ordered, wgp_mode, ...) and leaves the register encoding to the driver: RADV derives RSRC1/2/3
 * in radv_postprocess_binary_config() from the ACO config, the declared shader args and radv_shader_info.
 *
 * This function reproduces the compute branch of that function, because the PoC has to compare its words with
 * the checked-in extracted headers (src/nmplugin/nvmtl_gfx1103_vecadd_u32.h) and those headers carry RSRC.
 * Every field below cites the RADV line it mirrors; a drift between the two is a Phase 1 bug, not a PoC bug.
 *
 *   RSRC1: S_00B848_VGPRS((vgprs-1)/(wave32?8:4)) | DX10_CLAMP | FLOAT_MODE | WGP_MODE | MEM_ORDERED
 *   RSRC2: USER_SGPR | SCRATCH_EN | TGID_X/Y/Z_EN | TIDIG_COMP_CNT | TG_SIZE_EN | LDS_SIZE
 *   RSRC3: SHARED_VGPR_CNT | INST_PREF_SIZE_GFX11
 */
typedef struct {
   unsigned num_user_sgprs;
   bool scratch_enabled;
   bool uses_block_id[3];
   bool uses_thread_id[3];
   bool uses_local_invocation_idx;
   bool wgp_mode;
   unsigned lds_size;
} rsrc_inputs;

static void
derive_rsrc(struct ac_shader_config *config, const struct ac_shader_args *args, const rsrc_inputs *in,
            unsigned wave_size, unsigned exec_size)
{
   /* radv_postprocess_binary_config: "+2 for the ring offsets, +3 for scratch wave offset and VCC" */
   unsigned num_sgprs = MAX2(config->num_sgprs, args->num_sgprs_used + 2 + 3);
   config->num_sgprs = num_sgprs;

   config->rsrc2 = S_00B84C_USER_SGPR(in->num_user_sgprs) | S_00B84C_SCRATCH_EN(in->scratch_enabled);

   config->rsrc1 = S_00B848_VGPRS((config->num_vgprs - 1) / (wave_size == 32 ? 8 : 4)) |
                   S_00B848_DX10_CLAMP(1) | S_00B848_FLOAT_MODE(config->float_mode) |
                   S_00B848_WGP_MODE(in->wgp_mode) | S_00B848_MEM_ORDERED(config->mem_ordered);

   unsigned lds_alloc = ac_shader_encode_lds_size(in->lds_size, GFX11, MESA_SHADER_COMPUTE);
   config->rsrc2 |= S_00B84C_TGID_X_EN(in->uses_block_id[0]) | S_00B84C_TGID_Y_EN(in->uses_block_id[1]) |
                    S_00B84C_TGID_Z_EN(in->uses_block_id[2]) |
                    S_00B84C_TIDIG_COMP_CNT(in->uses_thread_id[2] ? 2 : in->uses_thread_id[1] ? 1 : 0) |
                    S_00B84C_TG_SIZE_EN(in->uses_local_invocation_idx) | S_00B84C_LDS_SIZE(lds_alloc);

   config->rsrc3 |= S_00B8A0_SHARED_VGPR_CNT(config->num_shared_vgprs / 8) |
                    S_00B8A0_INST_PREF_SIZE_GFX11(
                       ac_get_instr_prefetch_size(GFX11, 3 /* ac_gpu_info.c: gfx_level >= GFX10 */, exec_size));
}

/* Command-line switches that change how the shader is built or how the pipeline is run. Declared here so
 * run_pipeline() can read them; parsed in main(). */
static bool use_split_pack;
static bool cleanup_min;

/* ---- the lowering pipeline ------------------------------------------------------------------------------- *
 *
 * Each entry is one step of the pipeline this PoC found sufficient. The names are the --omit tokens and the
 * --upto targets. The order is the order RADV uses, minus everything that only exists to serve Vulkan
 * (descriptor sets, push-constant upload, the address table, NGG, IO, images, samplers, robustness).
 */
typedef enum {
   STAGE_BUILT = 0,       /* nir_builder output, validated, no lowering at all */
   STAGE_SYSVAL,          /* nir_lower_system_values + nir_lower_compute_system_values */
   STAGE_ARGS,            /* ac_nir_lower_intrinsics_to_args: workgroup id / local id become arg loads */
   STAGE_GLOBAL,          /* ac_nir_lower_global_access: load_global -> load_global_amd (base+offset) */
   STAGE_INT64,           /* nir_lower_int64 */
   STAGE_CLEANUP,         /* the optimisation round RADV runs after the lowering */
   STAGE_PACK,            /* nir_lower_pack: pack_64_2x32 -> shifts/ors (ACO has no pack_64_2x32) */
   STAGE_CONST,           /* nir_lower_load_const_to_scalar */
   STAGE_DONE,            /* ready for ACO */
} pipeline_stage;

static const char *const stage_names[] = {
   [STAGE_BUILT] = "built",
   [STAGE_SYSVAL] = "sysval",
   [STAGE_ARGS] = "args",
   [STAGE_GLOBAL] = "global",
   [STAGE_INT64] = "int64",
   [STAGE_CLEANUP] = "cleanup",
   [STAGE_PACK] = "pack",
   [STAGE_CONST] = "const",
   [STAGE_DONE] = "done",
};

/* Every omit token, in pipeline order, paired with its bit and the stage it skips. A table rather than a struct
 * of bools so the token list, the --omit parser and the "one pass omitted" matrix cannot drift apart. */
typedef struct {
   const char *name;
   unsigned bit;
   pipeline_stage stage;
} omit_pass;

static const omit_pass omit_passes[] = {
   {"sysval", 1u << STAGE_SYSVAL, STAGE_SYSVAL},
   {"args", 1u << STAGE_ARGS, STAGE_ARGS},
   {"global", 1u << STAGE_GLOBAL, STAGE_GLOBAL},
   {"int64", 1u << STAGE_INT64, STAGE_INT64},
   {"cleanup", 1u << STAGE_CLEANUP, STAGE_CLEANUP},
   {"pack", 1u << STAGE_PACK, STAGE_PACK},
   {"const", 1u << STAGE_CONST, STAGE_CONST},
};
#define NUM_OMIT_PASSES (sizeof(omit_passes) / sizeof(omit_passes[0]))

/* Returns the number of steps that actually ran. Validation runs after every step, so a lowering that produced
 * invalid NIR fails here rather than inside ACO. */
static void
run_pipeline(nir_shader *nir, const struct ac_shader_args *args, pipeline_stage upto, unsigned omit,
             bool verbose)
{
   bool p;

#define STEP(stage, label, expr)                                                                        \
   do {                                                                                                 \
      if ((stage) > upto || (omit & (1u << (stage)))) {                                                 \
         if (verbose)                                                                                   \
            printf("   [skip] %-8s\n", (label));                                                        \
         break;                                                                                         \
      }                                                                                                 \
      p = (expr);                                                                                       \
      if (verbose)                                                                                      \
         printf("   [run ] %-8s progress=%d\n", (label), p);                                            \
      nir_validate_shader(nir, (label));                                                                \
   } while (false)

   STEP(STAGE_SYSVAL, "sysval", nir_lower_system_values(nir));
   if ((STAGE_SYSVAL) <= upto && !(omit & (1u << STAGE_SYSVAL))) {
      nir_lower_compute_system_values_options csv = {0};
      p = nir_lower_compute_system_values(nir, &csv);
      if (verbose)
         printf("   [run ] %-8s progress=%d (compute)\n", "sysval", p);
      nir_validate_shader(nir, "lower_compute_system_values");
   }

   STEP(STAGE_ARGS, "args",
        ac_nir_lower_intrinsics_to_args(
           nir, args,
           &(ac_nir_lower_intrinsics_to_args_options){
              .gfx_level = GFX11,
              .hw_stage = AC_HW_COMPUTE_SHADER,
              .wave_size = 32,
              .workgroup_size = 64,
              .use_llvm = false,
              .load_grid_size_from_user_sgpr = true,
           }));

   STEP(STAGE_GLOBAL, "global", ac_nir_lower_global_access(nir, GFX11));
   STEP(STAGE_INT64, "int64", nir_lower_int64(nir));

   if (STAGE_CLEANUP <= upto && !(omit & (1u << STAGE_CLEANUP))) {
      /* Two separate reasons this round exists; --cleanup-min isolates the second from the first.
       *
       * (a) DCE. ac_nir_lower_global_access() rewrites load_global -> load_global_amd(addr, offset) but leaves
       *     the original 64-bit address arithmetic in place. ACO's nir_op_iadd selection for a 64-bit dest
       *     asserts unless both sources are 2-component (aco_select_nir_alu.cpp:1350), and the now-dead
       *     64-bit iadds are exactly that shape once their uses are gone.
       *
       * (b) The vector cleanup. The lowered global-id chain is a vec3 (workgroup id xyz + local id xyz), and
       *     ACO's visit_load_const() asserts that every load_const is scalar
       *     (aco_select_nir.cpp:29, "Vector load_const should be lowered to scalar"). nir_opt_shrink_vectors
       *     plus constant folding and algebraic turn the vec3 into the single scalar channel the kernel reads,
       *     which is what RADV's postprocess round does too.
       *
       * Both are ordinary NIR optimisation passes, not RADV-private lowering: the PoC needs the same passes
       * RADV runs, but not RADV's descriptor/push-constant/address-table layer. */
      p = nir_opt_dce(nir);
      p |= nir_opt_shrink_vectors(nir, true);
      if (!cleanup_min) {
         p |= nir_opt_constant_folding(nir);
         p |= nir_opt_copy_prop(nir);
         p |= nir_opt_cse(nir);
         p |= nir_opt_algebraic(nir);
         p |= nir_opt_dce(nir);
      }
      if (verbose)
         printf("   [run ] %-8s progress=%d%s\n", "cleanup", p, cleanup_min ? " (DCE + shrink only)" : "");
      nir_validate_shader(nir, "cleanup");
   } else if (verbose) {
      printf("   [skip] %-8s\n", "cleanup");
   }

   STEP(STAGE_PACK, "pack", nir_lower_pack(nir));
   STEP(STAGE_CONST, "const", nir_lower_load_const_to_scalar(nir));

#undef STEP
}

/* ---- the shader ------------------------------------------------------------------------------------------ *
 *
 * C[tid] = A[tid] + B[tid] for tid < count, workgroup_size = {64,1,1}: the same kernel as the Stage 1C
 * reference (tools/native_compute_kernels/vecadd_u32.comp), built directly in NIR with the exact Stage 1C ABI:
 *
 *   USER_DATA_0:1 = A (64-bit GPUVM buffer device address)
 *   USER_DATA_2:3 = B
 *   USER_DATA_4:5 = C
 *   USER_DATA_6   = count
 *   system SGPR   = workgroup id x
 *   VGPR0         = packed local invocation id (gfx11: 10 bits per component)
 *
 * That is the layout the native PM4 path already writes (nvmtl_pm4_build_bda_user_data), so the resulting ISA
 * and RSRC words are directly comparable with src/nmplugin/nvmtl_gfx1103_vecadd_u32.h.
 */
#define NIR_POC_NUM_USER_SGPRS 7u

/* Two ways to assemble a 64-bit address from the two 32-bit user-data words. This matters, and it is the one
 * place the PoC's answer to §7.2 depends on how the NIR was built rather than on ACO:
 *
 *   pack_64_2x32        the "convenience" form. ACO has NO case for it (aco_select_nir_alu.cpp:3980,
 *                       "Unknown NIR ALU instr"), so nir_lower_pack() is mandatory.
 *   pack_64_2x32_split  the form RADV's own SPIR-V path produces for a 64-bit value
 *                       (spirv_to_nir.c:7479, vtn_alu.c). ACO handles it directly
 *                       (aco_select_nir_alu.cpp:3170 -> p_create_vector), so nir_lower_pack() is optional.
 *
 * --split-pack selects the second. The pass matrix runs both, so the report can state which requirement is a
 * property of ACO and which is a property of the NIR producer. */


static nir_def *
pack_addr(nir_builder *b, nir_def *words)
{
   if (!use_split_pack)
      return nir_pack_64_2x32(b, words);
   return nir_pack_64_2x32_split(b, nir_channel(b, words, 0), nir_channel(b, words, 1));
}

static nir_shader *
build_shader(const nir_shader_compiler_options *options, struct ac_shader_args *args)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "air_nir_poc");
   nir_shader *nir = b.shader;
   nir->info.workgroup_size[0] = 64;
   nir->info.workgroup_size[1] = 1;
   nir->info.workgroup_size[2] = 1;

   /* Three BDAs are three 64-bit push-constant members; ac_add_arg gives each one its own arg slot so the
    * NIR loads are three separate load_scalar_arg_amd, exactly as a 64-bit PhysicalStorageBuffer member
    * lowers. The scalar count is the fourth. */
   ac_add_arg(args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &args->push_constants);   /* A: user data 0:1 */
   ac_add_arg(args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &args->view_index);       /* B: user data 2:3 (reused slot) */
   ac_add_arg(args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &args->scratch_offset);   /* C: user data 4:5 (reused slot) */
   ac_add_arg(args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args->tg_size);          /* count: user data 6 */
   ac_add_arg(args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args->workgroup_ids[0]);
   ac_add_arg(args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args->local_invocation_ids_packed);

   nir_def *a_ptr = pack_addr(&b, ac_nir_load_arg(&b, args, args->push_constants));
   nir_def *b_ptr = pack_addr(&b, ac_nir_load_arg(&b, args, args->view_index));
   nir_def *c_ptr = pack_addr(&b, ac_nir_load_arg(&b, args, args->scratch_offset));
   nir_def *count = ac_nir_load_arg(&b, args, args->tg_size);

   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *idx = nir_channel(&b, gid, 0);

   nir_push_if(&b, nir_ult(&b, idx, count));
   {
      nir_def *off = nir_u2u64(&b, nir_imul_imm(&b, idx, 4));
      nir_def *a = nir_load_global(&b, 1, 32, nir_iadd(&b, a_ptr, off), .align_mul = 4);
      nir_def *bv = nir_load_global(&b, 1, 32, nir_iadd(&b, b_ptr, off), .align_mul = 4);
      nir_store_global(&b, nir_iadd(&b, a, bv), nir_iadd(&b, c_ptr, off), .align_mul = 4);
   }
   nir_pop_if(&b, NULL);

   return nir;
}

static void
usage(void)
{
   fprintf(stderr,
           "usage: air_nir_poc [--upto=<stage>] [--omit=<pass,...>] [--split-pack] [--cleanup-min]\n"
           "                   [--list-stages] [--dump-nir] [--disasm-hex=<file>]\n"
           "  stages: built sysval args global int64 cleanup pack const done\n"
           "  omit:   sysval args global int64 cleanup pack const\n"
           "  --disasm-hex  decode a checked-in ISA dump (hex dwords) with ACO's printer\n"
           "                own printer, so a comparison against the SPIR-V path uses the same disassembler\n");
}

/* Decode a checked-in ISA dword list through ACO's printer. This exists so the report can compare the NIR path
 * with the SPIR-V path using one disassembler rather than two: the checked-in header was extracted from a live
 * vkGetPipelineCacheData(), and aco_print_asm() is what the compiler itself uses to describe the same bytes.
 * The five trailing 0xBF9F0000 words in the header are UMR end-of-code markers, not instructions; they are
 * dropped before printing so the two disassemblies line up. */
static int
disasm_hex(const char *path)
{
   FILE *f = fopen(path, "r");
   if (!f) {
      fprintf(stderr, "air_nir_poc: cannot open %s\n", path);
      return 2;
   }

   uint32_t *code = NULL;
   unsigned count = 0, cap = 0;
   char line[512];
   while (fgets(line, sizeof line, f)) {
      const char *p = line;
      while (*p) {
         if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            char *end;
            unsigned long v = strtoul(p, &end, 16);
            if (end == p + 2)
               break;
            if (count == cap) {
               cap = cap ? cap * 2 : 64;
               code = realloc(code, cap * sizeof(uint32_t));
            }
            code[count++] = (uint32_t)v;
            p = end;
         } else {
            p++;
         }
      }
   }
   fclose(f);

   if (count < 6) {
      fprintf(stderr, "air_nir_poc: %s: only %u dwords found\n", path, count);
      free(code);
      return 2;
   }
   while (count > 0 && code[count - 1] == 0xBF9F0000u)
      count--;

   struct radeon_info info = {0};
   info.gfx_level = GFX11;
   info.family = CHIP_PHOENIX;
   info.has_graphics = true;
   info.num_cu = 8;
   info.num_se = 1;
   ac_fill_compiler_info(&info, NULL, false);

   printf("%s: %u real dwords\n", path, count);
   aco_print_asm(&info, 32, code, count);
   free(code);
   return 0;
}

int
main(int argc, char **argv)
{
   pipeline_stage upto = STAGE_DONE;
   unsigned omit = 0;
   bool dump_nir = false;
   bool list = false;
   const char *hex_path = NULL;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strncmp(a, "--disasm-hex=", 13) == 0) {
         hex_path = a + 13;
      } else if (strncmp(a, "--upto=", 7) == 0) {
         const char *want = a + 7;
         bool found = false;
         for (unsigned s = 0; s <= STAGE_DONE; s++) {
            if (strcmp(want, stage_names[s]) == 0) {
               upto = (pipeline_stage)s;
               found = true;
               break;
            }
         }
         if (!found) {
            fprintf(stderr, "air_nir_poc: unknown stage '%s'\n", want);
            return 2;
         }
      } else if (strncmp(a, "--omit=", 7) == 0) {
         char *copy = strdup(a + 7);
         for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
            bool known = false;
            for (unsigned k = 0; k < NUM_OMIT_PASSES; k++) {
               if (strcmp(tok, omit_passes[k].name) == 0) {
                  omit |= omit_passes[k].bit;
                  known = true;
                  break;
               }
            }
            if (!known) {
               fprintf(stderr, "air_nir_poc: unknown pass '%s'\n", tok);
               return 2;
            }
         }
         free(copy);
      } else if (strcmp(a, "--split-pack") == 0) {
         use_split_pack = true;
      } else if (strcmp(a, "--cleanup-min") == 0) {
         cleanup_min = true;
      } else if (strcmp(a, "--dump-nir") == 0) {
         dump_nir = true;
      } else if (strcmp(a, "--list-stages") == 0) {
         list = true;
      } else {
         usage();
         return 2;
      }
   }

   if (list) {
      for (unsigned s = 0; s <= STAGE_DONE; s++)
         printf("%s\n", stage_names[s]);
      return 0;
   }

   if (hex_path)
      return disasm_hex(hex_path);

   /* A synthetic gfx1103 radeon_info. ac_fill_compiler_info() only reads gfx_level, family and has_graphics;
    * it opens nothing. The numbers it derives (max waves per SIMD, SGPR/VGPR granularity, LDS per workgroup)
    * are the same ones the live driver uses, because they are a pure function of the chip family. */
   struct radeon_info info = {0};
   info.gfx_level = GFX11;
   info.family = CHIP_PHOENIX;
   info.has_graphics = true;
   info.num_cu = 8;
   info.num_se = 1;
   ac_fill_compiler_info(&info, NULL, false);

   nir_shader_compiler_options options;
   ac_nir_set_options(&info.compiler_info, false, &options);

   glsl_type_singleton_init_or_ref();

   struct ac_shader_args args = {0};
   nir_shader *nir = build_shader(&options, &args);

   /* G1a: the shader as built, before any lowering. */
   nir_validate_shader(nir, "air_nir_poc built");
   printf("G1 nir_validate_shader(built): PASS\n");

   run_pipeline(nir, &args, upto, omit, true);

   nir_validate_shader(nir, "air_nir_poc final");
   printf("G1 nir_validate_shader(final): PASS\n");

   if (dump_nir)
      nir_print_shader(nir, stderr);

   struct aco_shader_info ac_info = {0};
   ac_info.hw_stage = AC_HW_COMPUTE_SHADER;
   ac_info.wave_size = 32;
   ac_info.workgroup_size = 64;

   struct aco_compiler_options ac_opts = {0};
   ac_opts.compiler_info = &info.compiler_info;
   ac_opts.family = info.family;
   ac_opts.gfx_level = info.gfx_level;
   ac_opts.record_asm = true;
   ac_opts.record_stats = true;
   ac_opts.wgp_mode = true; /* radv_should_use_wgp_mode(): compute with no LDS -> WGP mode */
   ac_opts.address32_hi = 0xffff8000u;

   /* ACO has two failure modes and they differ by Mesa build type.
    *
    *   debug   (asserts enabled): an unhandled case hits assert()/unreachable and the process dies. The
    *           pass matrix sees a non-zero exit.
    *   release (NDEBUG): the same case calls _isel_err()/_aco_err(), which only *prints* "ACO ERROR:" to
    *           program->debug.output (stderr) and returns. Selection continues with that instruction
    *           unselected and ACO emits DIFFERENT, silently wrong ISA, with exit status 0.
    *
    * That is measured, not hypothetical: with a release Mesa, --omit=pack exits 0 and emits a 22-dword
    * shader whose USER_DATA_2/4 high dwords are gone, because pack_64_2x32 was never lowered. So "the
    * function returned" is not a pass condition. This redirects stderr to a temporary file for the duration of
    * the call and fails if ACO wrote anything at all. G2 therefore means "compiled with zero diagnostics",
    * which is the only definition that holds in both build types. */
   int saved_stderr = -1;
   FILE *diag = tmpfile();
   if (diag) {
      fflush(stderr);
      saved_stderr = dup(fileno(stderr));
      dup2(fileno(diag), fileno(stderr));
   }

   captured_binary cap = {0};
   aco_compile_shader(&ac_opts, &ac_info, 1, &nir, &args, capture_callback, (void **)&cap);

   bool aco_diagnostics = false;
   if (diag) {
      fflush(stderr);
      if (saved_stderr >= 0) {
         dup2(saved_stderr, fileno(stderr));
         close(saved_stderr);
      }
      long n = ftell(diag);
      rewind(diag);
      char buf[4096];
      size_t got = fread(buf, 1, sizeof buf - 1, diag);
      buf[got] = 0;
      fclose(diag);
      if (n > 0) {
         aco_diagnostics = true;
         fprintf(stderr, "G2 aco_diagnostics=FAIL (%ld bytes on stderr)\n%s\n", n, buf);
      }
   }
   if (aco_diagnostics)
      return 1;

   printf("G2 aco_compile_shader: PASS code_dw=%u wave_size=%u exec_size=%u diagnostics=none\n",
          cap.code_dw, cap.wave_size, cap.exec_size);

   /* ACO appends five 0xBF9F0000 words as end-of-code markers for the UMR disassembler; they are not
    * instructions. The last real dword must be s_endpgm. */
   if (cap.code_dw < 6) {
      fprintf(stderr, "air_nir_poc: suspiciously short ISA (%u dwords)\n", cap.code_dw);
      return 1;
   }
   unsigned real_dw = cap.code_dw - 5;
   printf("G2 real_instructions=%u last_dword=0x%08X s_endpgm=%s\n", real_dw, cap.code[real_dw - 1],
          cap.code[real_dw - 1] == 0xBFB00000u ? "PASS" : "FAIL");
   if (cap.code[real_dw - 1] != 0xBFB00000u)
      return 1;

   rsrc_inputs rin = {
      .num_user_sgprs = NIR_POC_NUM_USER_SGPRS,
      .scratch_enabled = false,
      .uses_block_id = {true, false, false},
      .uses_thread_id = {true, false, false},
      .uses_local_invocation_idx = false,
      .wgp_mode = true,
      .lds_size = cap.config.lds_size,
   };
   derive_rsrc(&cap.config, &args, &rin, cap.wave_size, cap.exec_size);

   printf("G2 wave_size=%u vgprs=%u sgprs=%u lds=%u\n", cap.wave_size, cap.config.num_vgprs,
          cap.config.num_sgprs, cap.config.lds_size);
   printf("G2 RSRC1=0x%08X RSRC2=0x%08X RSRC3=0x%08X\n", cap.config.rsrc1, cap.config.rsrc2,
          cap.config.rsrc3);

   /* The Wave32 encoding is (vgprs - 1) / 8, and USER_SGPR must equal the words the BDA block lowers to.
    * Both are the same invariants tests/test_native_compute_backend.c asserts for the SPIR-V kernels. */
   unsigned vgprs_field = cap.config.rsrc1 & 0x3F;
   unsigned user_sgpr_field = (cap.config.rsrc2 & 0x3E) >> 1;
   printf("G2 rsrc1.vgprs_field=%u expected=%u %s\n", vgprs_field, (cap.config.num_vgprs - 1) / 8,
          vgprs_field == (cap.config.num_vgprs - 1) / 8 ? "PASS" : "FAIL");
   printf("G2 rsrc2.user_sgpr=%u expected=%u %s\n", user_sgpr_field, NIR_POC_NUM_USER_SGPRS,
          user_sgpr_field == NIR_POC_NUM_USER_SGPRS ? "PASS" : "FAIL");
   if (vgprs_field != (cap.config.num_vgprs - 1) / 8 || user_sgpr_field != NIR_POC_NUM_USER_SGPRS)
      return 1;

   printf("---- ISA (%u dwords, last 5 are UMR end-of-code markers) ----\n", cap.code_dw);
   for (unsigned i = 0; i < cap.code_dw; i++)
      printf("0x%08X%s", cap.code[i], (i % 6 == 5) ? ",\n" : ", ");
   printf("\n---- ACO IR after lowering to hardware instructions ----\n%s\n",
          cap.disasm_size ? cap.disasm : "(not recorded)");

   /* G3-lite: the NIR path must agree with the SPIR-V path on the shader's *resource signature*. The ISA is
    * allowed to differ (a different IR means different instruction selection, §7.4 G3), but a different VGPR
    * count, SGPR count, LDS size or USER_SGPR count would mean the two paths describe different ABIs to the
    * PM4 encoder, and that is not a quality difference, it is a bug. The expected values are the checked-in
    * SPIR-V extraction for the same kernel: src/nmplugin/nvmtl_gfx1103_vecadd_u32.h. */
   const unsigned want_vgprs = 16, want_sgprs = 108, want_lds = 0;
   const unsigned want_rsrc1 = 0x202C0001u, want_rsrc2 = 0x0000008Eu, want_rsrc3 = 0x00000030u;
   bool abi_match = cap.config.num_vgprs == want_vgprs && cap.config.num_sgprs == want_sgprs &&
                    cap.config.lds_size == want_lds && cap.config.rsrc1 == want_rsrc1 &&
                    cap.config.rsrc2 == want_rsrc2 && cap.config.rsrc3 == want_rsrc3;
   printf("G3 abi_match_vs_spirv_path=%s (nir vgprs=%u sgprs=%u lds=%u rsrc=%08X/%08X/%08X)\n",
          abi_match ? "PASS" : "FAIL", cap.config.num_vgprs, cap.config.num_sgprs, cap.config.lds_size,
          cap.config.rsrc1, cap.config.rsrc2, cap.config.rsrc3);
   if (!abi_match) {
      printf("G3 expected (nvmtl_gfx1103_vecadd_u32.h): vgprs=%u sgprs=%u lds=%u rsrc=%08X/%08X/%08X\n",
             want_vgprs, want_sgprs, want_lds, want_rsrc1, want_rsrc2, want_rsrc3);
      glsl_type_singleton_decref();
      return 1;
   }

   glsl_type_singleton_decref();
   return 0;
}
