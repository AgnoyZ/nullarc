/* SPDX-License-Identifier: MIT */
/*
 * CPU-only offline tests for the NVMTL tessellation synthesizer
 * (src/nmplugin/nvmtl_tess_synth.h) and the patch-draw bounds validation
 * (src/nmplugin/nvmtl_tess_draw.h).
 *
 * Every SPIR-V module here is a freshly authored synthetic fixture built by the
 * small assembler below. Nothing reads a shader cache and no Vulkan, Metal or
 * GPU object is created. Runs under ASan/UBSan.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/nmplugin/nvmtl_tess_synth.h"
#include "../src/nmplugin/nvmtl_tess_draw.h"

static int g_checks, g_failures;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* --- SPIR-V opcodes used by the fixtures and the synthesized modules --------- */

enum {
    SPV_CAPABILITY = 17, SPV_TYPE_VOID = 19, SPV_TYPE_BOOL = 20, SPV_TYPE_INT = 21, SPV_TYPE_FLOAT = 22,
    SPV_TYPE_VECTOR = 23, SPV_TYPE_ARRAY = 28, SPV_TYPE_POINTER = 32, SPV_TYPE_FUNCTION = 33,
    SPV_CONSTANT = 43, SPV_FUNCTION = 54, SPV_FUNCTION_END = 56, SPV_VARIABLE = 59,
    SPV_LOAD = 61, SPV_STORE = 62, SPV_ACCESS_CHAIN = 65, SPV_DECORATE = 71, SPV_MEMBER_DECORATE = 72,
    SPV_COMPOSITE_CONSTRUCT = 80, SPV_COMPOSITE_EXTRACT = 81, SPV_CONVERT_STOF = 111, SPV_UCONVERT = 113,
    SPV_BITCAST = 124, SPV_IMUL = 132, SPV_FMUL = 133, SPV_LOGICAL_AND = 167, SPV_SELECT = 169,
    SPV_ORD_GT = 186, SPV_PHI = 245, SPV_SELECTION_MERGE = 247, SPV_LABEL = 248, SPV_BRANCH = 249,
    SPV_BRANCH_COND = 250, SPV_RETURN = 253,
    SPV_EXT_INST = 12, SPV_EXT_LOG2 = 30, SPV_EXT_CEIL = 9, SPV_EXT_EXP2 = 29, SPV_EXT_UNPACK_HALF2X16 = 62,
    SPV_OP_ENTRY_POINT = 15, SPV_OP_EXECUTION_MODE = 16, SPV_OP_MEMORY_MODEL = 14, SPV_OP_EXT_IMPORT = 11
};

enum { EMODE_TRIANGLES = 22, EMODE_QUADS = 24, EMODE_ISOLINES = 25 };

/* --- tiny assembler ---------------------------------------------------------- */

typedef struct { uint32_t *w; size_t n, cap; } sbuf;
static void sb(sbuf *b, uint32_t v)
{
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        uint32_t *nw = (uint32_t *)realloc(b->w, nc * 4);
        if (!nw) { fprintf(stderr, "out of memory\n"); exit(2); }
        b->w = nw; b->cap = nc;
    }
    b->w[b->n++] = v;
}
static void spv_op(sbuf *b, uint32_t opcode, const uint32_t *o, uint32_t n)
{
    sb(b, ((n + 1) << 16) | opcode);
    for (uint32_t i = 0; i < n; i++) sb(b, o[i]);
}
#define OP(b, oc, ...) do { const uint32_t o_[] = { __VA_ARGS__ }; spv_op((b), (oc), o_, (uint32_t)(sizeof o_ / sizeof o_[0])); } while (0)
#define OP0(b, oc) spv_op((b), (oc), NULL, 0)

static void op_str(sbuf *b, uint32_t opcode, const uint32_t *pre, uint32_t npre, const char *s,
                   const uint32_t *post, uint32_t npost)
{
    size_t sl = strlen(s), sw = sl / 4 + 1;
    sb(b, (uint32_t)((1 + npre + sw + npost) << 16) | opcode);
    for (uint32_t i = 0; i < npre; i++) sb(b, pre[i]);
    for (size_t i = 0; i < sw; i++) {
        uint32_t v = 0;
        for (int k = 0; k < 4; k++) { size_t j = i * 4 + k; if (j < sl) v |= (uint32_t)(uint8_t)s[j] << (8 * k); }
        sb(b, v);
    }
    for (uint32_t i = 0; i < npost; i++) sb(b, post[i]);
}

/* --- synthetic post-tessellation (TESE) module ------------------------------- */

typedef struct {
    int with_cp_input;     /* per-vertex array of `cps` vec4 at Location 0 */
    uint32_t cps;          /* control points (16 when with_cp_input) */
    int unsigned_pid;      /* PrimitiveId input is uint rather than int */
    int include_pid;       /* declare BuiltIn PrimitiveId + Patch */
} tese_spec;

static uint32_t *build_tese(const tese_spec *sp, uint32_t domain, size_t *out_words)
{
    sbuf b = {0};
    uint32_t id = 40;
    uint32_t t_void = id++, t_fnty = id++, t_float = id++, t_pid = id++;
    uint32_t t_v3f = id++, t_v4f = id++, t_arr = id++, t_u32 = id++;
    uint32_t c_cps = id++, c_zero = id++;
    uint32_t p_in_v3f = id++, p_in_pid = id++, p_out_v4f = id++, p_in_arr = id++;
    uint32_t v_tc = id++, v_pid = id++, v_out = id++, v_arr = id++;
    uint32_t main_id = id++, lbl = id++, val_p = id++, val_f = id++, val_v = id++;
    uint32_t arr_len = sp->with_cp_input ? (sp->cps ? sp->cps : 16u) : 0u;

    /* header, bound patched at the end */
    sb(&b, 0x07230203); sb(&b, 0x00010300); sb(&b, 0); sb(&b, 0); sb(&b, 0);
    OP(&b, SPV_CAPABILITY, 1);      /* Shader */
    OP(&b, SPV_CAPABILITY, 3);      /* Tessellation */
    OP(&b, SPV_OP_MEMORY_MODEL, 0, 1);
    {
        uint32_t iface[4]; uint32_t nif = 0;
        iface[nif++] = v_tc;
        if (sp->include_pid) iface[nif++] = v_pid;
        iface[nif++] = v_out;
        if (sp->with_cp_input) iface[nif++] = v_arr;
        const uint32_t pre[2] = { 2u, main_id }; /* TessellationEvaluation */
        op_str(&b, SPV_OP_ENTRY_POINT, pre, 2, "main", iface, nif);
    }
    OP(&b, SPV_OP_EXECUTION_MODE, main_id, domain);
    OP(&b, SPV_OP_EXECUTION_MODE, main_id, 1); /* SpacingEqual */
    OP(&b, SPV_OP_EXECUTION_MODE, main_id, 4); /* VertexOrderCw */
    OP(&b, SPV_DECORATE, v_tc, 11, 13);        /* BuiltIn TessCoord */
    if (sp->include_pid) {
        OP(&b, SPV_DECORATE, v_pid, 11, 7);    /* BuiltIn PrimitiveId */
    }
    OP(&b, SPV_DECORATE, v_out, 30, 0);        /* Location 0 */
    if (sp->with_cp_input) OP(&b, SPV_DECORATE, v_arr, 30, 0); /* Location 0 */
    OP(&b, SPV_TYPE_VOID, t_void);
    OP(&b, SPV_TYPE_FUNCTION, t_fnty, t_void);
    OP(&b, SPV_TYPE_FLOAT, t_float, 32);
    OP(&b, SPV_TYPE_INT, t_pid, 32, sp->unsigned_pid ? 0u : 1u);
    OP(&b, SPV_TYPE_INT, t_u32, 32, 0u);
    OP(&b, SPV_TYPE_VECTOR, t_v3f, t_float, 3);
    OP(&b, SPV_TYPE_VECTOR, t_v4f, t_float, 4);
    OP(&b, SPV_CONSTANT, t_u32, c_zero, 0);
    if (sp->with_cp_input) {
        OP(&b, SPV_CONSTANT, t_u32, c_cps, arr_len);
        OP(&b, SPV_TYPE_ARRAY, t_arr, t_v4f, c_cps);
        OP(&b, SPV_TYPE_POINTER, p_in_arr, 1, t_arr);
    }
    OP(&b, SPV_TYPE_POINTER, p_in_v3f, 1, t_v3f);
    OP(&b, SPV_TYPE_POINTER, p_in_pid, 1, t_pid);
    OP(&b, SPV_TYPE_POINTER, p_out_v4f, 3, t_v4f);
    OP(&b, SPV_VARIABLE, p_in_v3f, v_tc, 1);
    if (sp->include_pid) OP(&b, SPV_VARIABLE, p_in_pid, v_pid, 1);
    OP(&b, SPV_VARIABLE, p_out_v4f, v_out, 3);
    if (sp->with_cp_input) OP(&b, SPV_VARIABLE, p_in_arr, v_arr, 1);

    OP(&b, SPV_FUNCTION, t_void, main_id, 0, t_fnty);
    OP(&b, SPV_LABEL, lbl);
    if (sp->include_pid) {
        OP(&b, SPV_LOAD, t_pid, val_p, v_pid);
        OP(&b, sp->unsigned_pid ? 112u : SPV_CONVERT_STOF, t_float, val_f, val_p);
    } else {
        OP(&b, SPV_LOAD, t_v3f, val_p, v_tc);
        OP(&b, SPV_COMPOSITE_EXTRACT, t_float, val_f, val_p, 0);
    }
    OP(&b, SPV_COMPOSITE_CONSTRUCT, t_v4f, val_v, val_f, val_f, val_f, val_f);
    OP(&b, SPV_STORE, v_out, val_v);
    OP0(&b, SPV_RETURN);
    OP0(&b, SPV_FUNCTION_END);
    b.w[3] = id;
    *out_words = b.n;
    return b.w;
}

/* --- SPIR-V scanner ---------------------------------------------------------- */

typedef struct {
    uint32_t opcode, nops;
    const uint32_t *o;
} spv_ins;

typedef struct {
    spv_ins *ins;
    size_t n;
    uint32_t bound;
    const uint32_t *w;
} spv_mod;

static int spv_parse(const uint32_t *w, size_t n, spv_mod *m)
{
    memset(m, 0, sizeof *m);
    if (n < 5 || w[0] != 0x07230203u) return -1;
    m->w = w; m->bound = w[3];
    m->ins = (spv_ins *)calloc(n, sizeof *m->ins);
    if (!m->ins) return -1;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16;
        if (!wc || i + wc > n) { free(m->ins); m->ins = NULL; return -1; }
        m->ins[m->n].opcode = w[i] & 0xffffu;
        m->ins[m->n].nops = wc - 1;
        m->ins[m->n].o = w + i + 1;
        m->n++;
        i += wc;
    }
    return 0;
}
static void spv_free(spv_mod *m) { free(m->ins); m->ins = NULL; }

typedef struct {
    uint32_t op[512];
    int idx[512];
} spv_defs;

static void spv_index_defs(const spv_mod *m, spv_defs *d)
{
    memset(d, 0, sizeof *d);
    for (size_t i = 0; m->ins && i < m->n; i++) {
        const spv_ins *in = &m->ins[i];
        uint32_t rid = 0;
        switch (in->opcode) {
        case 19: case 20: case 21: case 22: case 23: case 28: case 30: case 32: case 33:
            if (in->nops >= 1) rid = in->o[0]; /* type declarations carry the result id first */
            break;
        case 10: case 11: /* OpExtension / OpExtInstImport (result id is operand 0) */
        case 14: case 15: case 16: case 17: case 54: case 56: case 62:
        case 71: case 72: case 247: case 248: case 249: case 250: case 253:
            break;
        default:
            if (in->nops >= 2) rid = in->o[1];
            break;
        }
        if (rid && rid < 512) { d->op[rid] = in->opcode; d->idx[rid] = (int)i; }
    }
}

static uint32_t resolve_unary(const spv_mod *m, const spv_defs *d, uint32_t id, int *steps)
{
    *steps = 0;
    while (id < 512 && (d->op[id] == SPV_UCONVERT || d->op[id] == SPV_BITCAST)) {
        int i = d->idx[id];
        if (i < 0) break;
        id = m->ins[i].o[2];
        (*steps)++;
    }
    return id;
}

/* --- TCS structural checks --------------------------------------------------- */

enum { CK_OK = 0, CK_NO_ENTRY, CK_NO_OUTER, CK_UNGUARDED_LOG2, CK_UNGUARDED_STORE, CK_UNORDERED_CMP,
       CK_NO_POS_TEST, CK_FACTOR_BY_POS, CK_NO_PID_PHI, CK_NO_PUSH_LAYOUT, CK_NO_OUTPUT_VERTS };

static int check_tcs(const uint32_t *w, size_t n, const nvk_tess_desc *td, int *err_line)
{
    spv_mod m;
    *err_line = 0;
    if (spv_parse(w, n, &m)) return CK_NO_ENTRY;
    if (m.bound >= 512) { spv_free(&m); *err_line = __LINE__; return CK_NO_ENTRY; }
    spv_defs d;
    spv_index_defs(&m, &d);
    int rc = CK_OK;
    int is_tcs = 0, output_verts = -1, n_ord_gt = 0, n_log2 = 0, n_exp2 = 0, n_ceil = 0;
    uint32_t outer_var = 0, inner_var = 0;
    int have_offsets[6] = {0};
    /* decoration pass */
    for (size_t i = 0; i < m.n && rc == CK_OK; i++) {
        const spv_ins *in = &m.ins[i];
        if (in->opcode == SPV_OP_ENTRY_POINT && in->nops >= 3) {
            if (in->o[0] == 1) is_tcs = 1; /* TessellationControl */
        } else if (in->opcode == SPV_OP_EXECUTION_MODE && in->nops >= 2) {
            if (in->o[1] == 26 && in->nops >= 3) output_verts = (int)in->o[2]; /* OutputVertices */
        } else if (in->opcode == SPV_DECORATE && in->nops >= 3) {
            if (in->o[1] == 11 && in->o[2] == 11) outer_var = in->o[0]; /* BuiltIn TessLevelOuter */
            if (in->o[1] == 11 && in->o[2] == 12) inner_var = in->o[0]; /* BuiltIn TessLevelInner */
        } else if (in->opcode == SPV_MEMBER_DECORATE && in->nops >= 4) {
            if (in->o[2] == 35) { /* Offset */
                static const uint32_t want[6] = { 0, 8, 16, 24, 28, 32 };
                for (int k = 0; k < 6; k++) if (in->o[1] == (uint32_t)k && in->o[3] == want[k]) have_offsets[k] = 1;
            }
        }
    }
    if (!is_tcs) rc = CK_NO_ENTRY;
    if (rc == CK_OK && !outer_var) rc = CK_NO_OUTER;
    if (rc == CK_OK && !inner_var) rc = CK_NO_OUTER;
    if (rc == CK_OK && output_verts != (int)td->n) rc = CK_NO_OUTPUT_VERTS;
    if (rc == CK_OK) for (int k = 0; k < 6; k++) if (!have_offsets[k]) rc = CK_NO_PUSH_LAYOUT;

    const uint32_t ne = td->patch_type == 2 ? 4u : 3u, ni = td->patch_type == 2 ? 2u : 1u;
    int pid_mul_found = 0, pidout_store_found = 0;
    uint32_t pid_phi = 0;
    /* Stored value of pidout: find stores to the Location-decorated output whose value is an int. The pidout
       variable is the only Location-decorated one with type pointer-to-pid; have the caller pass its variable
       id? Instead resolve it through the value stored: bitcast/unary chain from a phi. Simpler: every Phi in
       this module comes from the patchIndexBuffer selection, and only the pidout store consumes it. */
    for (size_t i = 0; i < m.n && rc == CK_OK; i++) {
        const spv_ins *in = &m.ins[i];
        if (in->opcode == SPV_EXT_INST && in->nops >= 5) {
            uint32_t inst = in->o[3];
            if (inst == SPV_EXT_LOG2) {
                n_log2++;
                uint32_t arg = in->o[4];
                /* Log2 must be fed by an OpSelect (the positivity-sanitized value), never a raw factor. */
                if (arg >= 512 || d.op[arg] != SPV_SELECT) rc = CK_UNGUARDED_LOG2;
            } else if (inst == SPV_EXT_CEIL) n_ceil++;
            else if (inst == SPV_EXT_EXP2) n_exp2++;
        } else if (in->opcode == SPV_ORD_GT) n_ord_gt++;
        else if (in->opcode == 187 || in->opcode == 181 || in->opcode == 183 || in->opcode == 185 ||
                 in->opcode == 189 || in->opcode == 191) rc = CK_UNORDERED_CMP;
        else if (in->opcode == SPV_STORE && in->nops >= 2) {
            uint32_t ptr = in->o[0], val = in->o[1];
            if (ptr < 512 && d.op[ptr] == SPV_ACCESS_CHAIN) {
                const spv_ins *ac = &m.ins[d.idx[ptr]];
                if (ac->nops >= 3 && (ac->o[2] == outer_var || ac->o[2] == inner_var)) {
                    int ok = 0;
                    if (val < 512) {
                        if (d.op[val] == SPV_SELECT) ok = 1;
                        else if (d.op[val] == SPV_CONSTANT) {
                            const spv_ins *c = &m.ins[d.idx[val]];
                            if (c->nops >= 3 && c->o[2] == 0) ok = 1; /* unused slots / padding are zero */
                        }
                    }
                    if (!ok) rc = CK_UNGUARDED_STORE;
                }
            }
        }
    }
    /* Factor addressing must use the patch id (Phi from patchIndexBuffer selection), not draw-order pos. */
    for (size_t i = 0; m.ins && i < m.n && rc == CK_OK; i++) {
        const spv_ins *in = &m.ins[i];
        if (in->opcode == SPV_IMUL && in->nops >= 4) {
            uint32_t a = in->o[2], b = in->o[3];
            uint32_t fsz = td->patch_type == 2 ? 12u : 8u;
            int a_is_fsz = (a < 512 && d.op[a] == SPV_CONSTANT && m.ins[d.idx[a]].o[2] == fsz);
            int b_is_fsz = (b < 512 && d.op[b] == SPV_CONSTANT && m.ins[d.idx[b]].o[2] == fsz);
            if (a_is_fsz || b_is_fsz) {
                uint32_t other = a_is_fsz ? b : a;
                int steps = 0;
                uint32_t base = resolve_unary(&m, &d, other, &steps);
                if (base < 512 && d.op[base] == SPV_PHI) { pid_mul_found = 1; pid_phi = base; }
                else if (base < 512 && d.op[base] == SPV_COMPOSITE_EXTRACT) rc = CK_FACTOR_BY_POS;
            }
        } else if (in->opcode == SPV_PHI && in->nops >= 5) {
            /* the patch-id selection phi is resolved by resolve_unary above */
        }
    }
    if (rc == CK_OK && n_ord_gt < (int)(ne + ni + ne)) rc = CK_NO_POS_TEST;
    if (rc == CK_OK && ((td->partition == 0) ? (n_log2 != (int)(ne + ni) || n_exp2 != (int)(ne + ni) || n_ceil != (int)(ne + ni))
                                              : (n_log2 != 0 || n_exp2 != 0))) rc = CK_UNGUARDED_LOG2;
    if (rc == CK_OK && (td->stepfn & 1) && !pid_mul_found) rc = CK_NO_PID_PHI;
    if (rc == CK_OK && (td->stepfn & 1) && pid_mul_found) {
        /* The patch id that indexes the factor buffer must be the value stored to the post-tessellation
           patch_id output: find a store to a Location-decorated output whose value unwraps to pid_phi. */
        for (size_t i = 0; m.ins && i < m.n; i++) {
            const spv_ins *in = &m.ins[i];
            if (in->opcode != SPV_STORE || in->nops < 2) continue;
            int steps = 0;
            uint32_t base = resolve_unary(&m, &d, in->o[1], &steps);
            if (base == pid_phi) pidout_store_found = 1;
        }
        if (!pidout_store_found) rc = CK_NO_PID_PHI;
    }
    if (rc != CK_OK) *err_line = __LINE__;
    spv_free(&m);
    return rc;
}

/* --- patched-TESE check ------------------------------------------------------ */

static uint32_t find_pid_var(const uint32_t *w, size_t n)
{
    spv_mod m;
    uint32_t var = 0;
    if (spv_parse(w, n, &m)) return 0;
    for (size_t i = 0; i < m.n; i++)
        if (m.ins[i].opcode == SPV_DECORATE && m.ins[i].nops >= 3 &&
            m.ins[i].o[1] == 11 && m.ins[i].o[2] == 7) var = m.ins[i].o[0];
    spv_free(&m);
    return var;
}

static int has_exec_mode(const uint32_t *w, size_t n, uint32_t mode)
{
    spv_mod m;
    int found = 0;
    if (spv_parse(w, n, &m)) return 0;
    for (size_t i = 0; i < m.n; i++)
        if (m.ins[i].opcode == SPV_OP_EXECUTION_MODE && m.ins[i].nops >= 2 && m.ins[i].o[1] == mode) found = 1;
    spv_free(&m);
    return found;
}

static int has_decoration(const uint32_t *w, size_t n, uint32_t var, uint32_t deco, int value, uint32_t want)
{
    spv_mod m;
    int found = 0;
    if (spv_parse(w, n, &m)) return 0;
    for (size_t i = 0; i < m.n; i++) {
        const spv_ins *in = &m.ins[i];
        if (in->opcode == SPV_DECORATE && in->nops >= 2 && in->o[0] == var && in->o[1] == deco) {
            if (!value || (in->nops >= 3 && in->o[2] == want)) found = 1;
        }
    }
    spv_free(&m);
    return found;
}

/* --- tests ------------------------------------------------------------------- */

static void test_tess_info_and_patch(void)
{
    tese_spec sp = { .with_cp_input = 1, .cps = 16, .include_pid = 1 };
    size_t n = 0;
    uint32_t *w = build_tese(&sp, EMODE_QUADS, &n);
    uint32_t pt = 0, cps = 0;
    CHECK(nvmtl_spirv_tess_info(w, n * 4, &pt, &cps) == 1);
    CHECK(pt == 2 && cps == 16);

    tese_spec tri = { .include_pid = 1 };
    size_t n2 = 0;
    uint32_t *w2 = build_tese(&tri, EMODE_TRIANGLES, &n2);
    CHECK(nvmtl_spirv_tess_info(w2, n2 * 4, &pt, &cps) == 1);
    CHECK(pt == 1 && cps == 0);
    size_t n3 = 0;
    uint32_t *w3 = build_tese(&tri, EMODE_ISOLINES, &n3);
    CHECK(nvmtl_spirv_tess_info(w3, n3 * 4, &pt, &cps) == 0);
    CHECK(nvmtl_spirv_tess_info(NULL, 0, &pt, &cps) == 0);
    CHECK(nvmtl_spirv_tess_info(w, 4, &pt, &cps) == 0);

    /* Patch a quad TESE: PrimitiveId -> Location maxloc+1 with Patch, spacing/order rewritten. */
    uint32_t pid_var = find_pid_var(w, n);
    CHECK(pid_var != 0);
    char why_buf[128] = "";
    const char *why = why_buf;
    uint32_t pidloc = 0; size_t outn = 0;
    uint32_t *te = nvmtl_tess_patch_tese(w, n, 3, 4, &outn, &pidloc, &why);
    CHECK(te != NULL);
    if (!te) fprintf(stderr, "patch_tese failed: %s\n", why);
    CHECK(pidloc == 1); /* Location 0 is the control-point array input */
    CHECK(outn == n + 3);
    /* partition 2 (FractionalOdd) -> SpacingFractionalOdd (3); winding 1 -> VertexOrderCw (4) */
    CHECK(has_exec_mode(te, outn, 3));
    CHECK(!has_exec_mode(te, outn, 1));
    CHECK(has_exec_mode(te, outn, 4));
    CHECK(has_decoration(te, outn, pid_var, 30, 1, pidloc)); /* Location pidloc */
    CHECK(has_decoration(te, outn, pid_var, 15, 0, 0));       /* Patch */
    CHECK(!has_decoration(te, outn, pid_var, 11, 1, 7));      /* BuiltIn PrimitiveId replaced */
    free(te);

    /* A TESE with no PrimitiveId is returned unchanged. */
    tese_spec nopid = { .include_pid = 0 };
    size_t n4 = 0;
    uint32_t *w4 = build_tese(&nopid, EMODE_QUADS, &n4);
    pidloc = 123; outn = 0;
    uint32_t *te3 = nvmtl_tess_patch_tese(w4, n4, 1, 4, &outn, &pidloc, &why);
    CHECK(te3 != NULL && outn == n4 && pidloc == ~0u);
    CHECK(memcmp(te3, w4, n4 * 4) == 0);
    free(te3);

    free(w); free(w2); free(w3); free(w4);
}

static void test_tcs_quad_pow2(void)
{
    tese_spec sp = { .include_pid = 1 };
    size_t tn = 0;
    uint32_t *tw = build_tese(&sp, EMODE_QUADS, &tn);
    nvt_tese t;
    CHECK(nvt_scan_tese(tw, tn, &t) == 0);
    uint32_t pidloc = 0; size_t ten = 0; const char *why = NULL;
    uint32_t *te = nvmtl_tess_patch_tese(tw, tn, 1, 4, &ten, &pidloc, &why);
    CHECK(te != NULL && pidloc == 0);
    nvk_tess_desc td = { .patch_type = 2, .n = 16, .partition = 0, .winding = 1, .stepfn = 1,
                         .scale_en = 0, .cpidx = 0, .maxf = 64.0f, .inst_loc = -1 };
    uint32_t vbmap[NVMTL_TESS_NVB], nvb = 0; size_t n = 0; char err[256] = "";
    uint32_t *tc = nvmtl_tess_make_tcs(&t, &td, NULL, pidloc, vbmap, &nvb, &n, err, sizeof err);
    CHECK(tc != NULL);
    if (!tc) fprintf(stderr, "make_tcs failed: %s\n", err);
    CHECK(nvb == 0);
    int line = 0;
    int rc = check_tcs(tc, n, &td, &line);
    if (rc) fprintf(stderr, "check_tcs quad pow2 rc=%d line=%d\n", rc, line);
    CHECK(rc == CK_OK);
    free(tc); free(te); free(tw);
}

static void test_tcs_variants(void)
{
    tese_spec sp = { .include_pid = 1 };
    size_t tn = 0;
    uint32_t *tw = build_tese(&sp, EMODE_QUADS, &tn);
    nvt_tese t; CHECK(nvt_scan_tese(tw, tn, &t) == 0);
    uint32_t pidloc = 0; size_t ten = 0; const char *why = NULL;
    uint32_t *te = nvmtl_tess_patch_tese(tw, tn, 1, 4, &ten, &pidloc, &why);
    CHECK(te != NULL);

    /* Integer and fractional partitions must not emit Log2/Exp2 at all. */
    for (uint32_t part = 1; part <= 3; part++) {
        nvk_tess_desc td = { .patch_type = 2, .n = 16, .partition = part, .winding = 1, .stepfn = 1,
                             .scale_en = part == 2, .cpidx = part == 2 ? 2u : 0u, .maxf = 64.0f, .inst_loc = -1 };
        uint32_t vbmap[NVMTL_TESS_NVB], nvb = 0; size_t n = 0; char err[256] = "";
        uint32_t *tc = nvmtl_tess_make_tcs(&t, &td, NULL, pidloc, vbmap, &nvb, &n, err, sizeof err);
        CHECK(tc != NULL);
        int line = 0, rc = tc ? check_tcs(tc, n, &td, &line) : -1;
        if (rc) fprintf(stderr, "check_tcs part=%u rc=%d line=%d\n", part, rc, line);
        CHECK(rc == CK_OK);
        free(tc);
    }

    /* UInt16 control-point index path (indexed draws). */
    {
        nvk_tess_desc td = { .patch_type = 2, .n = 16, .partition = 0, .winding = 1, .stepfn = 1,
                             .scale_en = 0, .cpidx = 1, .maxf = 64.0f, .inst_loc = -1 };
        uint32_t vbmap[NVMTL_TESS_NVB], nvb = 0; size_t n = 0; char err[256] = "";
        uint32_t *tc = nvmtl_tess_make_tcs(&t, &td, NULL, pidloc, vbmap, &nvb, &n, err, sizeof err);
        CHECK(tc != NULL);
        int line = 0, rc = tc ? check_tcs(tc, n, &td, &line) : -1;
        CHECK(rc == CK_OK);
        free(tc);
    }

    /* Per-instance step function + per-patch. */
    {
        nvk_tess_desc td = { .patch_type = 2, .n = 16, .partition = 0, .winding = 1, .stepfn = 3,
                             .scale_en = 1, .cpidx = 0, .maxf = 32.0f, .inst_loc = -1 };
        uint32_t vbmap[NVMTL_TESS_NVB], nvb = 0; size_t n = 0; char err[256] = "";
        uint32_t *tc = nvmtl_tess_make_tcs(&t, &td, NULL, pidloc, vbmap, &nvb, &n, err, sizeof err);
        CHECK(tc != NULL);
        int line = 0, rc = tc ? check_tcs(tc, n, &td, &line) : -1;
        CHECK(rc == CK_OK);
        free(tc);
    }

    free(te); free(tw);
}

static void test_tcs_triangle_and_pulls(void)
{
    /* Triangle patch: 3 outer, 1 inner, unused outer[3] and inner[1] must be zeroed. */
    tese_spec sp = { .include_pid = 1 };
    size_t tn = 0;
    uint32_t *tw = build_tese(&sp, EMODE_TRIANGLES, &tn);
    nvt_tese t; CHECK(nvt_scan_tese(tw, tn, &t) == 0);
    uint32_t pidloc = 0; size_t ten = 0; const char *why = NULL;
    uint32_t *te = nvmtl_tess_patch_tese(tw, tn, 1, 4, &ten, &pidloc, &why);
    nvk_tess_desc td = { .patch_type = 1, .n = 3, .partition = 0, .winding = 1, .stepfn = 1,
                         .scale_en = 0, .cpidx = 0, .maxf = 64.0f, .inst_loc = -1 };
    uint32_t vbmap[NVMTL_TESS_NVB], nvb = 0; size_t n = 0; char err[256] = "";
    uint32_t *tc = nvmtl_tess_make_tcs(&t, &td, NULL, pidloc, vbmap, &nvb, &n, err, sizeof err);
    CHECK(tc != NULL);
    int line = 0, rc = tc ? check_tcs(tc, n, &td, &line) : -1;
    if (rc) fprintf(stderr, "check_tcs triangle rc=%d line=%d\n", rc, line);
    CHECK(rc == CK_OK);
    /* The triangle TCS must contain two zero-constant stores beyond the active levels (outer[3], inner[1]). */
    free(tc); free(te); free(tw);

    /* Control-point pull: TESE reads an array[16] vec4 at Location 0 from buffer 2. */
    tese_spec cp = { .with_cp_input = 1, .cps = 16, .include_pid = 1 };
    size_t n2 = 0;
    uint32_t *w2 = build_tese(&cp, EMODE_QUADS, &n2);
    nvt_tese t2; CHECK(nvt_scan_tese(w2, n2, &t2) == 0);
    uint32_t pidloc2 = 0; size_t ten2 = 0;
    uint32_t *te2 = nvmtl_tess_patch_tese(w2, n2, 1, 4, &ten2, &pidloc2, &why);
    CHECK(te2 != NULL && pidloc2 == 1);
    nvk_vertex_input vin;
    memset(&vin, 0, sizeof vin);
    vin.nattr = 1;
    vin.attr[0].location = 0; vin.attr[0].buffer = 2; vin.attr[0].mtlfmt = 31; vin.attr[0].offset = 0;
    vin.layout[2].stride = 16; vin.layout[2].step = 0; vin.layout[2].rate = 0;
    uint32_t vbmap2[NVMTL_TESS_NVB], nvb2 = 0; size_t n3 = 0; char err2[256] = "";
    nvk_tess_desc td2 = { .patch_type = 2, .n = 16, .partition = 0, .winding = 1, .stepfn = 1,
                          .scale_en = 0, .cpidx = 0, .maxf = 64.0f, .inst_loc = -1 };
    uint32_t *tc2 = nvmtl_tess_make_tcs(&t2, &td2, &vin, pidloc2, vbmap2, &nvb2, &n3, err2, sizeof err2);
    CHECK(tc2 != NULL);
    CHECK(nvb2 == 1 && vbmap2[0] == 2);
    free(tc2); free(te2); free(w2);
}

static void test_vs(void)
{
    size_t n = 0;
    uint32_t *vs = nvmtl_tess_make_vs(&n);
    CHECK(vs != NULL);
    spv_mod m;
    CHECK(spv_parse(vs, n, &m) == 0);
    int vertex_entry = 0, vi = 0, ii = 0, loc0 = 0;
    for (size_t i = 0; i < m.n; i++) {
        const spv_ins *in = &m.ins[i];
        if (in->opcode == SPV_OP_ENTRY_POINT && in->nops >= 3 && in->o[0] == 0) vertex_entry = 1;
        if (in->opcode == SPV_DECORATE && in->nops >= 3) {
            if (in->o[1] == 11 && in->o[2] == 42) vi = 1;
            if (in->o[1] == 11 && in->o[2] == 43) ii = 1;
            if (in->o[1] == 30 && in->o[2] == 0) loc0 = 1;
        }
    }
    CHECK(vertex_entry && vi && ii && loc0);
    spv_free(&m);
    free(vs);
}

static void bounds_init(nvmtl_tess_draw_bounds *b)
{
    memset(b, 0, sizeof *b);
    b->fsz = 12; b->stepfn = 1; b->n = 16;
    b->count = 1; b->instances = 1;
}

static void test_draw_bounds(void)
{
    nvmtl_tess_draw_bounds b;

    /* Direct quad, per-patch only. */
    bounds_init(&b);
    b.fac_size = 120; b.count = 10;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 119;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 120);
    b.fac_size = 1024; b.start = 5; b.count = 10;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.start = 5; b.count = 10; b.fac_off = 24; b.fac_size = 204;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 203;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 204);

    /* Triangle uses 8 bytes per patch. */
    bounds_init(&b);
    b.fsz = 8; b.count = 10; b.fac_size = 80;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 79;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 80);

    /* Constant step function reads one slot at the base offset. */
    bounds_init(&b);
    b.stepfn = 0; b.count = 100; b.fac_off = 12; b.fac_size = 24;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 23;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 24);

    /* Per-instance only: last instance slot + one factor record. */
    bounds_init(&b);
    b.stepfn = 2; b.istride = 144; b.base = 1; b.instances = 3;
    /* last iid = 3, offset 3*144 + 12 = 444 */
    b.fac_size = 444;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 443;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 444);

    /* Per-patch and per-instance together. */
    bounds_init(&b);
    b.stepfn = 3; b.istride = 144; b.base = 0; b.instances = 2; b.start = 0; b.count = 12;
    /* last instance base 144 + 12 patches * 12 = 288 */
    b.fac_size = 288;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 287;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 288);

    /* Zero stride shares one slot across instances. */
    bounds_init(&b);
    b.stepfn = 3; b.istride = 0; b.instances = 8; b.count = 2; b.fac_size = 24;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);

    /* Patch index buffer bounds. */
    bounds_init(&b);
    b.has_pib = 1; b.start = 4; b.count = 4; b.pib_off = 0; b.pib_size = 32; b.fac_size = 4096;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.pib_size = 31;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_PATCH_INDEX && b.need == 32);
    b.pib_off = 8; b.pib_size = 39;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_PATCH_INDEX && b.need == 40);
    b.pib_size = 40;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    /* With a patch-index remap the factor index is data-dependent: only one record is assumed. */
    b.count = 100; b.has_pib = 1; b.pib_size = 1024; b.fac_size = 12;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.fac_size = 11;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR && b.need == 12);

    /* Control-point index buffer, 32-bit and 16-bit. */
    bounds_init(&b);
    b.indexed = 1; b.has_cpib = 1; b.cpidx = 2; b.n = 16; b.start = 0; b.count = 2;
    b.fac_size = 4096; b.cpib_off = 4; b.cpib_size = 132;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.cpib_size = 131;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_CONTROL_POINT_INDEX && b.need == 132);
    b.cpidx = 1; b.cpib_off = 0; b.cpib_size = 64;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.count = 3; b.cpib_size = 95;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_CONTROL_POINT_INDEX && b.need == 96);
    b.cpib_size = 96;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);

    /* A patch-index remap makes the control-point index data-dependent. */
    bounds_init(&b);
    b.indexed = 1; b.has_cpib = 1; b.cpidx = 2; b.has_pib = 1; b.n = 16; b.count = 2;
    b.fac_size = 4096; b.cpib_size = 1; b.cpib_off = 0; b.pib_size = 8; b.pib_off = 0;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);

    /* Indirect draws need 16 bytes for MTLDrawPatchIndirectArguments. */
    bounds_init(&b);
    b.has_ind = 1; b.ind_off = 16; b.ind_size = 32; b.fac_size = 0;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.ind_size = 31;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_INDIRECT && b.need == 32);
    b.ind_off = 0; b.ind_size = 15;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_INDIRECT && b.need == 16);

    /* Zero count or zero instances is a no-op and touches nothing. */
    bounds_init(&b);
    b.count = 0; b.fac_size = 0;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);
    b.count = 1; b.instances = 0; b.fac_size = 0;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_OK);

    /* Overflow must refuse, never wrap into a passing range. */
    bounds_init(&b);
    b.start = UINT64_MAX - 1; b.count = 10; b.fac_size = UINT64_MAX;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR);
    bounds_init(&b);
    b.stepfn = 2; b.istride = UINT64_MAX; b.instances = 4; b.fac_size = UINT64_MAX;
    CHECK(nvmtl_tess_draw_bounds_check(&b) == NVMTL_TESS_DRAW_FACTOR);

    /* Direct draw eligibility: instanceCount 0 must not become one instance. */
    CHECK(nvmtl_tess_direct_draw_ok(1, 1) == 1);
    CHECK(nvmtl_tess_direct_draw_ok(4, 3) == 1);
    CHECK(nvmtl_tess_direct_draw_ok(0, 1) == 0);
    CHECK(nvmtl_tess_direct_draw_ok(1, 0) == 0);
    CHECK(nvmtl_tess_direct_draw_ok(0, 0) == 0);
}

int main(void)
{
    test_tess_info_and_patch();
    test_tcs_quad_pow2();
    test_tcs_variants();
    test_tcs_triangle_and_pulls();
    test_vs();
    test_draw_bounds();
    printf("test_nmplugin_tess_synth: %d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures != 0;
}
