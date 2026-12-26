#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Standalone offline CPU runner for Item 317: isolated standalone AIR
# cold/warm byte-to-text gateway ABI, distinct cache namespace and tests.
# No GPU/Metal/live work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec python3 -B tests/test_item317_air_cache_gateway.py "$@"
