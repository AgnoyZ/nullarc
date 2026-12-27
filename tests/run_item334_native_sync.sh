#!/bin/sh
# Copyright (c) 2026 NullArc Contributors
# SPDX-License-Identifier: MIT
#
# Standalone offline CPU runner for Item 334: 3G native sync completion,
# fence and resource retirement notifications + G2 adapter tests.
# All events are injected; no GPU/Metal/Vulkan/IOKit/ioctl work.
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_ROOT"
exec nice -n 15 python3 -B tests/test_item334_native_sync.py "$@"
