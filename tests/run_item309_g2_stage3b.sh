#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Standalone offline CPU runner for Item 309 stage 3B: production G2 runtime
# adapter -> pipeline-shape/backend-ops boundary, differential parity and
# source/symbol/dependency audit. No GPU/Metal/live work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec python3 -B tests/test_item309_g2_stage3b.py "$@"
