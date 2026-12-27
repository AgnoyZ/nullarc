#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
# Item 331 native 3D runtime core: repeatable build, test and dependency audit.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec nice -n 15 python3 -B "$ROOT/tests/test_item331_native_runtime.py" "$@"
