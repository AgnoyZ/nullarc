/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_item282_nullcb_guard.c - Item 282 offline regression for the synthetic
 * error command-buffer guard (src/nmplugin/nvmtl_cmd_cb_guard.h).
 *
 * What is proved (CPU only, ASan + UBSan, no GPU/Vulkan/Metal/IOKit calls):
 *   - the synthetic error CB state (nvk_cmdbuf.cb == NULL) is not ready for recording;
 *   - a guarded RADV setter is never invoked with a NULL command buffer;
 *   - a healthy command buffer with a real VkCommandBuffer still invokes the setter once;
 *   - the existing first-fault error propagation is preserved: a later encoding refusal
 *     cannot overwrite the original device-lost/backend-disabled cause and completion
 *     still reports ERROR / DeviceRemoved.
 *
 * The production nvmtl_vk.c recording entry points are compiled from the real source by
 * tests/test_item282_nullcb_guard.py; this binary covers the pure policy and error path.
 *
 * Build: clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *        -fno-sanitize-recover=all -Isrc/nmplugin tests/test_item282_nullcb_guard.c \
 *        -o build/tests/test_item282_nullcb_guard
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_cmd_cb_guard.h"
#include "nvmtl_completion.h"

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

typedef struct { void *cb; } fake_cmdbuf;

static char g_real_cmd_buffer;
static int g_radv_calls;
static int g_radv_null_calls;
static void *g_radv_last_cb;
static float g_radv_last_rgba[4];

static void fake_radv_set_blend_constants(void *cb, const float rgba[4])
{
    g_radv_calls++;
    if (!cb) g_radv_null_calls++;
    g_radv_last_cb = cb;
    memcpy(g_radv_last_rgba, rgba, sizeof g_radv_last_rgba);
}

/* Mirrors the driver's guarded setter shape: the pvkCmd* call is reachable only
 * through NVMTL_CMD_CB_READY, exactly as every nvmtl_vk.c recording entry point is. */
static void guarded_set_blend(fake_cmdbuf *c, const float rgba[4])
{
    if (!NVMTL_CMD_CB_READY(c)) return;
    fake_radv_set_blend_constants(c->cb, rgba);
}

static void test_guard_predicate(void)
{
    fake_cmdbuf synthetic = { 0 };
    fake_cmdbuf healthy = { .cb = &g_real_cmd_buffer };

    CHECK(nvmtl_cmd_cb_valid(NULL) == 0);
    CHECK(nvmtl_cmd_cb_valid(&g_real_cmd_buffer) == 1);
    CHECK(nvmtl_cmd_cb_ready(NULL, NULL) == 0);
    CHECK(nvmtl_cmd_cb_ready(NULL, &g_real_cmd_buffer) == 0);
    CHECK(nvmtl_cmd_cb_ready(&healthy, NULL) == 0);
    CHECK(nvmtl_cmd_cb_ready(&healthy, &g_real_cmd_buffer) == 1);

    CHECK(NVMTL_CMD_CB_READY((fake_cmdbuf *)NULL) == 0);
    CHECK(NVMTL_CMD_CB_READY(&synthetic) == 0);
    CHECK(NVMTL_CMD_CB_READY(&healthy) == 1);
}

static void test_null_cb_never_reaches_radv(void)
{
    const float rgba[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    fake_cmdbuf synthetic = { 0 };
    g_radv_calls = 0;
    g_radv_null_calls = 0;
    g_radv_last_cb = NULL;

    /* The exact synthetic error CB shape: begin failed, nvk_cmdbuf.cb is NULL. */
    guarded_set_blend(&synthetic, rgba);
    CHECK(g_radv_calls == 0);
    CHECK(g_radv_null_calls == 0);
    CHECK(g_radv_last_cb == NULL);

    /* NULL context itself is also refused without touching RADV. */
    guarded_set_blend(NULL, rgba);
    CHECK(g_radv_calls == 0);

    /* Healthy command buffer: ordinary recording behavior is unchanged. */
    fake_cmdbuf healthy = { .cb = &g_real_cmd_buffer };
    guarded_set_blend(&healthy, rgba);
    CHECK(g_radv_calls == 1);
    CHECK(g_radv_null_calls == 0);
    CHECK(g_radv_last_cb == &g_real_cmd_buffer);
    CHECK(g_radv_last_rgba[0] == rgba[0] && g_radv_last_rgba[1] == rgba[1] &&
          g_radv_last_rgba[2] == rgba[2] && g_radv_last_rgba[3] == rgba[3]);
}

static void test_error_propagation_preserved(void)
{
    nvmtl_cb_state fault;
    nvmtl_cb_state_init(&fault);

    /* Queue synthetic branch records the device-lost fault first. */
    CHECK(nvmtl_cb_note_fault(&fault, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST,
                              "backend disabled before command buffer") == 1);

    /* Refusing the encoder path must not replace that first cause. */
    fake_cmdbuf synthetic = { 0 };
    CHECK(NVMTL_CMD_CB_READY(&synthetic) == 0);
    CHECK(nvmtl_cb_note_fault(&fault, NVMTL_CB_FAULT_ENCODING, 0,
                              "synthetic error command buffer refused") == 0);
    CHECK(nvmtl_cb_metal_code(&fault) == NVMTL_CB_METAL_DEVICE_REMOVED);
    CHECK(strstr(nvmtl_cb_fault_name(NVMTL_CB_FAULT_LOST), "lost") != NULL);
    CHECK(nvmtl_cb_finalize(&fault, NVMTL_CB_OUTCOME_COMPLETED) == NVMTL_CB_FINALIZE_ERROR);
    CHECK(nvmtl_cb_note_fault(&fault, NVMTL_CB_FAULT_SUBMIT, 0, "late") == 0);
}

int main(void)
{
    test_guard_predicate();
    test_null_cb_never_reaches_radv();
    test_error_propagation_preserved();
    if (g_failures) {
        fprintf(stderr, "test_item282_nullcb_guard: FAILED %d/%d\n", g_failures, g_checks);
        return 1;
    }
    printf("test_item282_nullcb_guard: PASS (%d checks, null_radv_calls=0)\n", g_checks);
    return 0;
}
