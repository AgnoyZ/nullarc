#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Standalone offline CPU runner for Item 315 stage 3C: wired production G2
# runtime shape commit + draw/pass construction + contextual rejection mapping.
# No GPU/Metal/live work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec python3 -B tests/test_item315_g2_stage3c.py "$@"
