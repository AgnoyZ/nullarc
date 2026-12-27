#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
# Item 338 offline CPU-only strict ObjC frontend -> 3H integration runner.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
exec nice -n 15 python3 -B tests/test_item338_native_frontend.py "$@"
