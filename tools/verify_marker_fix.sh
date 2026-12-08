#!/bin/sh
# CPU-only verification of the e791 SUBMIT marker fix.  No GPU, kext, gate, NVRAM, install, sleep or reboot.
#
#   tools/verify_marker_fix.sh
#
# Builds the three offline tools, runs the adjudicator suite (includes the real e791 failure trace, the
# marker-only-moved control, dropped/wrong/failed-generation counterexamples and the cross-epoch export
# counterexample), runs the probe self-check plus the source call-order guard, replays the REAL archived
# producer.log if present, and confirms the frozen e791 package is byte-identical.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

make -s build/phx_surface_accept build/phx_evidence_test build/phx_publish_verdict
./build/phx_evidence_test
python3 -B tests/test_phx_surface_accept.py
python3 -B tests/test_phx_marker_replay.py
( cd build/final-integration/package && shasum -a 256 -c FROZEN.sha256 >/dev/null && echo "frozen e791 package: OK (unchanged)" )
echo "marker fix verification: OK"
