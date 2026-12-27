#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
# Item 337 reproducible build / link / dependency audit (offline, CPU only).
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
exec nice -n 15 python3 -B tests/test_item337_native_integration.py --mode audit "$@"
