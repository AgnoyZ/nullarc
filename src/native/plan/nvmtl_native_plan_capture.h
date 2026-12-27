/*
 * NullArc - 3F native unified command plan: 2I / 2L capture adapters and
 * source-sequence verification.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Converts already-validated pure-C 2I compute capture records and 2L render
 * capture records into a unified immutable 3F plan. The adapters consume the
 * existing public capture validation/record interfaces (they do not duplicate
 * pipeline-shape, ISA, ABI or PM4 packet-walk validation) and map each
 * capture-local resource id to a 3E opaque generated handle supplied by the
 * caller. Raw capture base addresses/tokens are never copied into a plan; only
 * encoding summaries and digests are retained, so PM4 and AIR are never
 * rewritten.
 */
#ifndef NVMTL_NATIVE_PLAN_CAPTURE_H
#define NVMTL_NATIVE_PLAN_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_compute_capture.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_native_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maps a capture-local resource id (2I/2L record id, non-zero) to the 3E
 * opaque generated handle used by the unified plan. */
typedef struct {
    uint64_t capture_resource_id;
    nvmtl_native_resource_handle_t handle;
} nvmtl_native_plan_resource_map_t;

/* One ordered source pass in a multi-pass command sequence. */
typedef struct {
    uint32_t kind; /* NVMTL_NATIVE_PLAN_PASS_COMPUTE or _RENDER */
    const nvmtl_air_compute_capture_t *compute_capture; /* if COMPUTE */
    const nvmtl_air_render_capture_t *render_capture;   /* if RENDER */
    const nvmtl_native_plan_resource_map_t *resource_map;
    size_t resource_map_count;
} nvmtl_native_plan_source_t;

/* FNV-1a 64 digest over count PM4 dwords hashed as little-endian bytes
 * (dword byte 0..3). Returns 0 for null/zero-count inputs. */
uint64_t nvmtl_native_plan_encoding_digest(const uint32_t *dwords, uint32_t count);

/* Append one source capture as one ordered pass to a builder. On failure the
 * builder is rolled back to its exact pre-call state (transactional) and the
 * specific status is returned: capture validation failure -> ERR_SOURCE;
 * mapping/binding inconsistency -> ERR_SOURCE_MISMATCH; budget/bounds/order
 * failures propagate from the core builder. */
int nvmtl_native_plan_adapter_add_compute_capture(
    nvmtl_native_plan_builder_t *builder,
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len);

int nvmtl_native_plan_adapter_add_render_capture(
    nvmtl_native_plan_builder_t *builder,
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len);

/* Multi-pass convenience entry points. sources are added strictly in array
 * order; the resulting plan preserves that pass and operation order. On any
 * failure *out_plan is NULL (no partial plan). */
int nvmtl_native_plan_build_from_sources(
    const nvmtl_native_plan_source_t *sources, size_t source_count,
    const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len);

int nvmtl_native_plan_build_from_compute_capture(
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len);

int nvmtl_native_plan_build_from_render_capture(
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, const nvmtl_native_plan_limits_t *limits,
    const nvmtl_native_resource_ops_t *resource_ops,
    nvmtl_native_plan_t **out_plan, char *err, size_t err_len);

/* Verify a plan against the original ordered capture sequence field-for-field:
 * pass order/kind/geometry, operation count/order/source_index, resource
 * handle mapping, offsets/lengths/required/access/flags, dispatch grid/tg,
 * scalar bytes, pipeline identities, encoding summaries/digests and G1
 * summaries. Each source capture is re-validated first. Returns OK only when
 * every field matches; mismatch -> ERR_VERIFY. */
int nvmtl_native_plan_verify_sources(
    const nvmtl_native_plan_t *plan,
    const nvmtl_native_plan_source_t *sources, size_t source_count,
    char *err, size_t err_len);

int nvmtl_native_plan_verify_compute_pass(
    const nvmtl_native_plan_t *plan, uint32_t pass_index,
    const nvmtl_air_compute_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len);

int nvmtl_native_plan_verify_render_pass(
    const nvmtl_native_plan_t *plan, uint32_t pass_index,
    const nvmtl_air_render_capture_t *capture,
    const nvmtl_native_plan_resource_map_t *resource_map,
    size_t resource_map_count, char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_PLAN_CAPTURE_H */
