/*
 * NullArc - Item 338 independent hand-authored AIR fixture wrappers.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#ifndef ITEM338_FIXTURE_H
#define ITEM338_FIXTURE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t data[65536];
    size_t size;
} item338_fixture_t;

int item338_fixture_compute_add_one(item338_fixture_t *out);
int item338_fixture_render_vbo_vs(item338_fixture_t *out);
int item338_fixture_render_ps_const(item338_fixture_t *out);

#endif
