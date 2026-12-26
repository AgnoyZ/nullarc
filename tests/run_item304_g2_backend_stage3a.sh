#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Standalone offline CPU runner for Item 304 stage 3A:
# nvmtl_g2_pipeline_shape / nvmtl_g2_backend_ops contracts + checked builder.
# Builds the C parity/rejection suite with ASan/UBSan, runs it, and audits
# sources/symbols/dependencies. No Makefile/CI wiring, no GPU/Metal/live work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec python3 -B tests/test_item304_g2_backend_stage3a.py "$@"
