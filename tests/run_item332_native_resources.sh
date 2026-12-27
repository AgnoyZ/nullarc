#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Standalone offline CPU runner for Item 332 (3E): native independent resource
# management (Buffer/Texture/Heap ownership, leases, submission retirement,
# IOSurface import boundary) with real-module link and dependency audit.
# No GPU/Metal/IOKit/live work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec python3 -B tests/test_item332_native_resources.py "$@"
