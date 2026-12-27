/*
 * NullArc - 3F native unified immutable command plan.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * 3F converts validated native compute dispatch and render draw encoding
 * records (2I / 2L offline captures) into an immutable, verifiable command
 * plan. A plan contains only immutable values:
 *   - ordered passes (compute or render) and ordered operations within each
 *     pass, preserving the original command sequence;
 *   - opaque generated resource handles plus binding/extent metadata, never
 *     raw pointers, backing addresses or capture tokens;
 *   - pipeline identity digests and encoding (PM4) summaries/digests taken
 *     from the source records, never rewritten PM4 or AIR bytes;
 *   - explicit budgets and fail-closed bounds/order/generation validation.
 *
 * Adjacent layers are reached only through typed callbacks declared in
 * nvmtl_native_plan_abi.h: 3D queue submission, 3E resource queries and 3G
 * completion notification. No plan memory carries a callback or layer pointer.
 *
 * Pure C11 over the C ABI. No external runtime, shader compiler, device or
 * driver dependency.
 */
#ifndef NVMTL_NATIVE_PLAN_H
#define NVMTL_NATIVE_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_plan_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Hard structural capacity caps -------------------------------------- */
#define NVMTL_NATIVE_PLAN_MAX_PASSES            16u
#define NVMTL_NATIVE_PLAN_MAX_OPS               64u
#define NVMTL_NATIVE_PLAN_MAX_OPS_PER_PASS      16u
#define NVMTL_NATIVE_PLAN_MAX_RESOURCES         32u
#define NVMTL_NATIVE_PLAN_MAX_BINDINGS          16u
#define NVMTL_NATIVE_PLAN_MAX_SCALARS           8u
#define NVMTL_NATIVE_PLAN_MAX_BINDING_INDEX     32u
#define NVMTL_NATIVE_PLAN_MAX_ENTRY             63u
/* Default and hard upper bounds for the per-plan encoding (PM4) dword budget.
 * The default matches the worst-case 16-op render capture envelope (16 * 4096)
 * while still letting callers set a tighter budget through the limits table. */
#define NVMTL_NATIVE_PLAN_DEFAULT_ENCODING_BUDGET 65536u
#define NVMTL_NATIVE_PLAN_HARD_ENCODING_BUDGET \
    (NVMTL_NATIVE_PLAN_MAX_OPS * 4096u)

/* ---- Compatible numeric values -------------------------------------------
 * These mirror the existing pure-C capture contracts (2I compute capture and
 * 2L render capture / NVSC v2) so plans can be compared field-for-field with
 * the source command records without reinterpretation. */
#define NVMTL_NATIVE_PLAN_PASS_COMPUTE        1u
#define NVMTL_NATIVE_PLAN_PASS_RENDER         2u
#define NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH 1u
#define NVMTL_NATIVE_PLAN_OP_RENDER_DRAW      2u

#define NVMTL_NATIVE_PLAN_STAGE_COMPUTE       1u
#define NVMTL_NATIVE_PLAN_STAGE_VERTEX        2u
#define NVMTL_NATIVE_PLAN_STAGE_FRAGMENT      3u

#define NVMTL_NATIVE_PLAN_NATIVE_COMPUTE      1u
#define NVMTL_NATIVE_PLAN_NATIVE_GRAPHICS     2u

#define NVMTL_NATIVE_PLAN_ACCESS_NONE          0u
#define NVMTL_NATIVE_PLAN_ACCESS_READ          1u
#define NVMTL_NATIVE_PLAN_ACCESS_WRITE         2u
#define NVMTL_NATIVE_PLAN_ACCESS_READ_WRITE    3u

#define NVMTL_NATIVE_PLAN_BUFFER_FLAG_ACCESSED       1u
#define NVMTL_NATIVE_PLAN_BUFFER_FLAG_THREAD_EXTENT  2u

#define NVMTL_NATIVE_PLAN_FMT_BGRA8_UNORM      80u
#define NVMTL_NATIVE_PLAN_FMT_BGRA8_SRGB       81u
#define NVMTL_NATIVE_PLAN_FMT_RGBA8_UNORM      70u
#define NVMTL_NATIVE_PLAN_FMT_RGBA8_SRGB       71u

#define NVMTL_NATIVE_PLAN_LOAD_DONT_CARE       0u
#define NVMTL_NATIVE_PLAN_LOAD_LOAD            1u
#define NVMTL_NATIVE_PLAN_LOAD_CLEAR           2u
#define NVMTL_NATIVE_PLAN_STORE_DONT_CARE      0u
#define NVMTL_NATIVE_PLAN_STORE_STORE          1u
#define NVMTL_NATIVE_PLAN_PRIM_TRIANGLE        3u

/* Resource reference roles. */
#define NVMTL_NATIVE_PLAN_ROLE_TARGET           1u
#define NVMTL_NATIVE_PLAN_ROLE_VERTEX_BUFFER    2u
#define NVMTL_NATIVE_PLAN_ROLE_FRAGMENT_BUFFER  3u
#define NVMTL_NATIVE_PLAN_ROLE_COMPUTE_BUFFER   4u

/* ---- Status / rejection codes ------------------------------------------- */
typedef enum {
    NVMTL_NATIVE_PLAN_OK = 0,
    NVMTL_NATIVE_PLAN_ERR_ARG = -1,                 /* null/invalid argument */
    NVMTL_NATIVE_PLAN_ERR_NOMEM = -2,               /* allocation failure */
    NVMTL_NATIVE_PLAN_ERR_ABI = -3,                 /* ABI version/size mismatch */
    NVMTL_NATIVE_PLAN_ERR_OPS = -4,                 /* malformed callback table */
    NVMTL_NATIVE_PLAN_ERR_HANDLE_GENERATION = -5,   /* zero/invalid handle encoding */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_DUPLICATE = -6,  /* conflicting handle declaration */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN = -7,    /* reference to undeclared handle */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNUSED = -8,     /* declared handle never referenced */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_EXTENT = -9,     /* declared extent disagrees with 3E/ref */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_LIFETIME = -10,  /* 3E reports stale/dead/error */
    NVMTL_NATIVE_PLAN_ERR_RESOURCE_MISMATCH = -11,  /* 3E kind/handle mismatch */
    NVMTL_NATIVE_PLAN_ERR_BOUNDS = -12,             /* offset+required exceeds length */
    NVMTL_NATIVE_PLAN_ERR_PASS_STATE = -13,         /* pass begin/end/order state error */
    NVMTL_NATIVE_PLAN_ERR_PASS_KIND = -14,          /* unknown pass kind */
    NVMTL_NATIVE_PLAN_ERR_OP_KIND = -15,            /* op does not belong to pass kind */
    NVMTL_NATIVE_PLAN_ERR_ORDER = -16,              /* source/pass order invariant error */
    NVMTL_NATIVE_PLAN_ERR_OP_INVALID = -17,         /* malformed field in an operation */
    NVMTL_NATIVE_PLAN_ERR_PIPELINE = -18,           /* invalid pipeline identity */
    NVMTL_NATIVE_PLAN_ERR_ENCODING = -19,           /* missing/invalid encoding summary */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES = -30,      /* pass budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS = -31,         /* total op budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_OPS_PER_PASS = -32,/* per-pass op budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_RESOURCES = -33,   /* resource budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING = -34,    /* encoding dword budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUDGET_BINDINGS = -35,    /* per-op binding budget exceeded */
    NVMTL_NATIVE_PLAN_ERR_BUILDER_STATE = -40,      /* invalid builder transaction state */
    NVMTL_NATIVE_PLAN_ERR_PLAN_EMPTY = -41,         /* no passes/ops to finalize */
    NVMTL_NATIVE_PLAN_ERR_PLAN_INVALID = -42,       /* immutable plan self-check failed */
    NVMTL_NATIVE_PLAN_ERR_SOURCE = -50,             /* source 2I/2L capture invalid */
    NVMTL_NATIVE_PLAN_ERR_SOURCE_MISMATCH = -51,    /* capture/map/record inconsistency */
    NVMTL_NATIVE_PLAN_ERR_VERIFY = -52,             /* plan differs from source sequence */
    NVMTL_NATIVE_PLAN_ERR_QUEUE = -60,              /* 3D queue query/callback failed */
    NVMTL_NATIVE_PLAN_ERR_SEQUENCE = -61,           /* non-zero/increasing sequence violated */
    NVMTL_NATIVE_PLAN_ERR_SUBMIT = -62              /* 3D submit callback rejected plan */
} nvmtl_native_plan_status_t;

/* ---- Budgets ------------------------------------------------------------- */
typedef struct {
    uint32_t max_passes;
    uint32_t max_ops;
    uint32_t max_ops_per_pass;
    uint32_t max_resources;
    uint32_t max_total_encoding_dwords;
    uint32_t max_bindings_per_op;
} nvmtl_native_plan_limits_t;

/* Fill the default limits (all hard caps except the documented encoding
 * budget). Returns OK or ERR_ARG for null. */
int nvmtl_native_plan_limits_default(nvmtl_native_plan_limits_t *out);

/* Validate explicit limits: every field must be non-zero, within the hard
 * structural caps, and max_ops_per_pass <= max_ops. */
int nvmtl_native_plan_limits_validate(const nvmtl_native_plan_limits_t *limits,
                                      char *err, size_t err_len);

/* ---- Plan value types (no raw pointers) --------------------------------- */
typedef struct {
    uint32_t stage;
    uint32_t native_kind;
    char     entry_name[NVMTL_NATIVE_PLAN_MAX_ENTRY + 1u];
    uint32_t isa_bytes;
    uint32_t instructions;
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t rsrc4;
    uint32_t wave_size;
    uint32_t exec_size;
    uint32_t user_sgprs;
    uint32_t arg_abi;
    uint64_t isa_fnv1a64;
} nvmtl_native_plan_stage_id_t;

typedef struct {
    uint32_t has_vertex_buffer;
    uint32_t vertex_buffer_binding;
    uint32_t has_fragment_buffer;
    uint32_t fragment_buffer_binding;
    uint32_t color_write_mask;
    uint32_t reserved;
} nvmtl_native_plan_render_pipeline_id_t;

/* Reference to an existing capture encoding record: the plan records only the
 * summary and FNV-1a 64 digest over the source PM4 dwords. PM4 and AIR bytes
 * are never copied or rewritten into the plan. */
typedef struct {
    uint32_t dwords;
    uint32_t first;
    uint32_t last;
    uint32_t reserved;
    uint64_t fnv1a64;
} nvmtl_native_plan_encoding_ref_t;

typedef struct {
    nvmtl_native_resource_handle_t handle; /* non-zero generated handle */
    uint32_t role;                         /* NVMTL_NATIVE_PLAN_ROLE_* */
    uint32_t stage;                        /* render stage or 0 */
    uint32_t binding;                      /* Metal binding index */
    uint32_t access;                       /* NVMTL_NATIVE_PLAN_ACCESS_* */
    uint32_t flags;                        /* buffer flags (compute) */
    uint32_t reserved;                     /* zero */
    uint64_t offset;
    uint64_t length;                       /* captured resource extent */
    uint64_t required;                     /* required bytes from offset */
} nvmtl_native_plan_resource_ref_t;

typedef struct {
    uint32_t binding;
    uint32_t value;
} nvmtl_native_plan_scalar_t;

typedef struct {
    uint32_t source_index; /* index in the source 2I capture pass */
    uint32_t grid[3];
    uint32_t tg[3];
    uint64_t x_threads;
    uint64_t total_threads;
    nvmtl_native_plan_stage_id_t pipeline;
    nvmtl_native_plan_encoding_ref_t encoding;
    uint32_t n_user_data;
    uint32_t buffer_count;
    nvmtl_native_plan_resource_ref_t buffers[NVMTL_NATIVE_PLAN_MAX_BINDINGS];
    uint32_t scalar_count;
    nvmtl_native_plan_scalar_t scalars[NVMTL_NATIVE_PLAN_MAX_SCALARS];
} nvmtl_native_plan_compute_dispatch_t;

typedef struct {
    uint32_t source_index; /* index in the source 2L capture pass */
    uint32_t primitive_type;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    uint32_t has_viewport;
    float    viewport[6];
    uint32_t has_scissor;
    uint32_t scissor[4];
    nvmtl_native_plan_resource_ref_t target;
    uint32_t vertex_buffer_count;
    nvmtl_native_plan_resource_ref_t vertex_buffer;
    uint32_t fragment_buffer_count;
    nvmtl_native_plan_resource_ref_t fragment_buffers[NVMTL_NATIVE_PLAN_MAX_BINDINGS];
    nvmtl_native_plan_stage_id_t vs;
    nvmtl_native_plan_stage_id_t ps;
    nvmtl_native_plan_render_pipeline_id_t pipeline;
    nvmtl_native_plan_encoding_ref_t encoding;
    uint32_t g1_draws_emitted;
    uint32_t g1_emitted_attr_ring;
    uint32_t g1_emitted_clear_quad;
    uint32_t g1_barrier_count;
    uint32_t g1_fallback_mask; /* must be zero */
} nvmtl_native_plan_render_draw_t;

typedef struct {
    uint32_t kind;       /* NVMTL_NATIVE_PLAN_PASS_COMPUTE / _RENDER */
    uint32_t op_count;
    uint32_t first_op;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
    uint32_t load_action;
    uint32_t store_action;
    float    clear_color[4];
    nvmtl_native_plan_resource_ref_t target; /* RENDER only */
} nvmtl_native_plan_pass_info_t;

typedef struct {
    uint32_t kind; /* NVMTL_NATIVE_PLAN_OP_COMPUTE_DISPATCH / _RENDER_DRAW */
    uint32_t pass_index;
    uint32_t op_index;
    uint32_t reserved;
    union {
        nvmtl_native_plan_compute_dispatch_t compute;
        nvmtl_native_plan_render_draw_t render;
    } u;
} nvmtl_native_plan_op_t;

typedef struct {
    nvmtl_native_resource_handle_t handle;
    uint32_t kind;
    uint32_t ref_count;
    uint64_t length;
    uint64_t max_end; /* max(offset + required) across references */
} nvmtl_native_plan_resource_info_t;

/* Opaque immutable plan. The object contains value data only; it holds no
 * resource pointer, callback pointer or external layer context. */
struct nvmtl_native_plan;

/* ---- Typed callback table checks ---------------------------------------- */
int nvmtl_native_plan_resource_ops_check(const nvmtl_native_resource_ops_t *ops,
                                         char *err, size_t err_len);
int nvmtl_native_plan_queue_ops_check(const nvmtl_native_queue_ops_t *ops,
                                      char *err, size_t err_len);
int nvmtl_native_plan_completion_ops_check(
    const nvmtl_native_completion_ops_t *ops, char *err, size_t err_len);

/* ---- Mutable builder (temporary staging; never shared) ------------------ */
typedef struct nvmtl_native_plan_builder nvmtl_native_plan_builder_t;

typedef struct {
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t resource_count;
    uint32_t pass_open; /* 0 at snapshot time */
    uint32_t reserved;
    uint64_t total_encoding_dwords;
} nvmtl_native_plan_builder_mark_t;

/* Create a builder. limits == NULL selects defaults. resource_ops is optional
 * (NULL skips 3E liveness queries at finalize); when supplied it must be a
 * valid table and is checked at finalize. */
int nvmtl_native_plan_builder_create(const nvmtl_native_plan_limits_t *limits,
                                     const nvmtl_native_resource_ops_t *resource_ops,
                                     nvmtl_native_plan_builder_t **out,
                                     char *err, size_t err_len);
void nvmtl_native_plan_builder_destroy(nvmtl_native_plan_builder_t *b);

/* Transaction helpers: mark/capture counters (no open pass allowed), then
 * rollback to discard committed passes/ops/resources and any open staged pass. */
int nvmtl_native_plan_builder_mark(const nvmtl_native_plan_builder_t *b,
                                   nvmtl_native_plan_builder_mark_t *out_mark);
int nvmtl_native_plan_builder_rollback(nvmtl_native_plan_builder_t *b,
                                       const nvmtl_native_plan_builder_mark_t *mark);

/* Declare a resource (must be valid non-zero generated handle, known kind,
 * non-zero length). Re-declaring the identical handle/kind/length is
 * idempotent; conflicting declarations fail closed. */
int nvmtl_native_plan_builder_add_resource(nvmtl_native_plan_builder_t *b,
                                           nvmtl_native_resource_handle_t handle,
                                           uint32_t kind, uint64_t length,
                                           char *err, size_t err_len);

/* Begin a pass. For RENDER, render_info supplies pass geometry, format and
 * target reference (op_count/first_op/kind are set by the builder). For
 * COMPUTE, render_info must be NULL. */
int nvmtl_native_plan_builder_begin_pass(
    nvmtl_native_plan_builder_t *b, uint32_t kind,
    const nvmtl_native_plan_pass_info_t *render_info, char *err, size_t err_len);

/* Append an operation to the currently open pass. The operation kind must
 * match the pass kind and source_index must equal the pass-local op index.
 * Every failure leaves the builder exactly as it was before the call. */
int nvmtl_native_plan_builder_add_compute(
    nvmtl_native_plan_builder_t *b, const nvmtl_native_plan_compute_dispatch_t *op,
    char *err, size_t err_len);
int nvmtl_native_plan_builder_add_render(
    nvmtl_native_plan_builder_t *b, const nvmtl_native_plan_render_draw_t *op,
    char *err, size_t err_len);

/* Commit the open pass. A pass must contain at least one operation. */
int nvmtl_native_plan_builder_end_pass(nvmtl_native_plan_builder_t *b,
                                       char *err, size_t err_len);
uint32_t nvmtl_native_plan_builder_pass_count(const nvmtl_native_plan_builder_t *b);

/* Freeze staged data into an immutable plan. On success the builder is reset
 * and *out_plan receives the new object. On any validation/budget/3E-query
 * failure *out_plan is NULL and no partial plan exists. */
int nvmtl_native_plan_builder_finalize(nvmtl_native_plan_builder_t *b,
                                       nvmtl_native_plan_t **out_plan,
                                       char *err, size_t err_len);

/* ---- Immutable plan accessors (value copy-out) -------------------------- */
void nvmtl_native_plan_destroy(nvmtl_native_plan_t *plan);

uint32_t nvmtl_native_plan_pass_count(const nvmtl_native_plan_t *plan);
uint32_t nvmtl_native_plan_op_count(const nvmtl_native_plan_t *plan);
uint32_t nvmtl_native_plan_resource_count(const nvmtl_native_plan_t *plan);

int nvmtl_native_plan_get_pass(const nvmtl_native_plan_t *plan, uint32_t pass_index,
                               nvmtl_native_plan_pass_info_t *out);
int nvmtl_native_plan_get_op(const nvmtl_native_plan_t *plan, uint32_t pass_index,
                             uint32_t op_index, nvmtl_native_plan_op_t *out);
int nvmtl_native_plan_get_resource(const nvmtl_native_plan_t *plan,
                                   uint32_t resource_index,
                                   nvmtl_native_plan_resource_info_t *out);
int nvmtl_native_plan_find_resource(const nvmtl_native_plan_t *plan,
                                    nvmtl_native_resource_handle_t handle,
                                    nvmtl_native_plan_resource_info_t *out);

/* Canonical FNV-1a 64 digest over all plan values (0 if plan is NULL). */
uint64_t nvmtl_native_plan_digest(const nvmtl_native_plan_t *plan);

/* Re-run every structural, budget, bounds, order and digest invariant. */
int nvmtl_native_plan_validate(const nvmtl_native_plan_t *plan,
                               char *err, size_t err_len);

/* ---- Submission boundary (3F orchestrates 3D + 3E + 3G contracts) ------- */
typedef struct {
    uint64_t queue_id; /* non-zero 3D queue identifier */
    const nvmtl_native_queue_ops_t *queue_ops;           /* required (3D) */
    const nvmtl_native_resource_ops_t *resource_ops;     /* optional (3E) */
    const nvmtl_native_completion_ops_t *completion_ops; /* required (3G) */
} nvmtl_native_plan_submit_request_t;

/* Validate the immutable plan, all callback tables and (when supplied) every
 * resource handle through 3E before touching 3D. Only after all checks pass is
 * the complete plan handed once to queue_ops->submit. On any rejection or
 * submit failure no completion is reported and *out_submission stays zero. */
int nvmtl_native_plan_submit(const nvmtl_native_plan_t *plan,
                             const nvmtl_native_plan_submit_request_t *req,
                             nvmtl_native_submission_t *out_submission,
                             char *err, size_t err_len);

/* Fill a 3G completion record for a submission of plan (used by 3G/3D and
 * tests). Requires non-null plan, non-zero submission id and valid status
 * domain; reserved bytes are zeroed. */
int nvmtl_native_plan_completion_init(const nvmtl_native_plan_t *plan,
                                      const nvmtl_native_submission_t *submission,
                                      int32_t status,
                                      nvmtl_native_completion_t *out);

/* Never NULL. */
const char *nvmtl_native_plan_status_str(int status);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_PLAN_H */
